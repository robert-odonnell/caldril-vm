#include "runtime/vm/provider_collection.h"
#include "runtime/vm/isolate/bootstrap_transfer.h"
#include "runtime/vm/natives/natives.h"

#include "runtime/vm/isolate/authority_table.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/byte_arrays.h"
#include <cstring>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace caldril::vm {
namespace {

constexpr uint32_t kBootstrapMagic = 0x31425349u;  // ISB1
constexpr uint16_t kBootstrapVersion = 3;

enum class NodeKind : uint8_t {
  String = 1,
  Array = 2,
  Object = 3,
  Providers = 4,
  BigInt = 5,
  ByteBuffer = 6,
  ByteView = 7,
};

enum class SlotKind : uint8_t {
  Scalar = 0,
  Reference = 1,
  Capability = 2,
};

struct EncodedSlot {
  SlotKind kind = SlotKind::Scalar;
  int32_t scalar = 0;
  uint32_t reference = 0;
  CapabilityEntry capability;

  bool isReference() const { return kind == SlotKind::Reference; }
};

// Rights a spawned child may hold for a delegated binding: receive and close
// act on the owner's endpoint and never leave the owning isolate.
constexpr uint32_t kDelegableRights =
    ~(cap_rights::kReceive | cap_rights::kClose);

// Wire tags of a capability slot's target. They are the CapabilityKind values;
// a new kind adds a tag and every old tag keeps its meaning, so the envelope
// version is unchanged.
constexpr uint8_t kMailboxTag = static_cast<uint8_t>(CapabilityKind::Mailbox);
constexpr uint8_t kServiceTag = static_cast<uint8_t>(CapabilityKind::Service);
constexpr uint8_t kIsolateTag = static_cast<uint8_t>(CapabilityKind::Isolate);

bool isCapabilityType(const LoadedProgram& program, uint32_t typeId) {
  return typeId != 0 && typeId < program.typeIsCapability.size() &&
         program.typeIsCapability[typeId] != 0;
}

// Whether an object slot (header included) holds a capability binding, per the
// loader's class layout. Box, interface-box, and result objects never do.
bool isCapabilitySlot(
    const LoadedProgram& program, uint32_t typeId, std::size_t slot) {
  if (typeId >= program.classLayouts.size() ||
      !program.classLayouts[typeId].isValid)
    return false;
  const auto& layout = program.classLayouts[typeId];
  if (slot < layout.headerSlots)
    return false;
  const auto field = slot - layout.headerSlots;
  return field <= std::numeric_limits<uint16_t>::max() &&
         layout.isCapabilityField(static_cast<uint16_t>(field));
}

struct TransferNode {
  NodeKind kind{NodeKind::String};
  uint32_t typeId = 0;
  bool elementIsReference = false;
  std::string text;
  std::vector<EncodedSlot> slots;
  // A scalar array is not staged: its chunks are written straight from the
  // live heap array when the message is built.
  int32_t scalarSource = 0;
  std::size_t scalarChunks = 0;
  byte_views::View byteView{};
  uint32_t bufferReference = 0;
};

// Logical staging charges, independent of host layout: one table entry per
// graph node, and one entry per staged slot.
constexpr uint64_t kStagingNodeBytes = 64;
constexpr uint64_t kStagingSlotBytes = 32;
// The smallest encodings of a node header (kind, type, flag, count) and of a
// slot (kind and a 32-bit value); a count can never exceed what remains of
// the message divided by these.
constexpr std::size_t kMinEncodedNodeBytes = 10;
constexpr std::size_t kMinEncodedSlotBytes = 5;
// A reference slot names a node from 1, or one of the two absent references:
// undefined is 0 and null is this, which no graph has a node for.
constexpr uint32_t kNullReference = std::numeric_limits<uint32_t>::max();

// Scratch storage reserved against a heap budget before it is built, and
// returned when the encoder or decoder that owns it is done.
class StagingCharge {
public:
  explicit StagingCharge(std::shared_ptr<AllocationBudget> owner) : budget(std::move(owner)) {}
  StagingCharge(const StagingCharge&) = delete;
  StagingCharge& operator=(const StagingCharge&) = delete;
  ~StagingCharge() {
    if (budget && charged) budget->release(charged);
  }
  void add(uint64_t bytes) {
    if (!budget || bytes == 0) return;
    budget->charge(bytes);
    charged += bytes;
  }

private:
  std::shared_ptr<AllocationBudget> budget;
  uint64_t charged = 0;
};

bool hasValueLayout(const LoadedProgram& program, uint32_t typeId) {
  return typeId < program.valueLayouts.size() &&
         program.valueLayouts[typeId].isValid;
}

uint32_t exactClassFieldType(
    const LoadedProgram& program,
    uint32_t typeId,
    std::size_t slot) {
  if (typeId >= program.runtimeClasses.size() ||
      !program.runtimeClasses[typeId].isValid ||
      slot > std::numeric_limits<uint32_t>::max() / sizeof(int32_t)) {
    return 0;
  }
  const auto offset = static_cast<uint32_t>(slot * sizeof(int32_t));
  for (const auto& field : program.runtimeClasses[typeId].fields) {
    metering::visitGraphNode();
    if (field.offset == offset)
      return field.typeId;
  }
  return 0;
}

bool objectReferenceMask(
    const LoadedProgram& program,
    uint32_t typeId,
    const std::vector<int32_t>& fields,
    std::vector<uint8_t>& mask,
    BootstrapTransferError& error) {
  metering::fillCells(mask, fields.size(), 0, 1);
  auto fail = [&error](std::string reason) {
    error = {TrapCode::InvalidTransfer, std::move(reason)};
    return false;
  };

  if (typeId == kHostObjectTypeId)
    return fail("a host object cannot cross to another isolate");
  // VM-ISO-001: a weak table and its identity belong to this isolate.
  if (typeId == kWeakTableTypeId)
    return fail("a weak table cannot cross to another isolate");
  if (typeId == kBoxTypeId) {
    if (!program.boxLayout.isValid ||
        fields.size() < program.boxLayout.totalSlots()) {
      return fail("bootstrap scalar box layout is invalid");
    }
    return true;
  }
  if (typeId == kIfaceBoxTypeId) {
    if (!program.ifaceBoxLayout.isValid ||
        fields.size() < program.ifaceBoxLayout.totalSlots()) {
      return fail("bootstrap interface box layout is invalid");
    }
    mask[program.ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)] = 1;
    return true;
  }
  if (typeId == kResultTypeId) {
    const auto& layout = program.resultLayout;
    if (!layout.isValid || fields.size() < layout.totalSlots())
      return fail("bootstrap result layout is invalid");
    const auto flags = layout.payloadSlot(ResultLayout::FlagsSlot);
    const auto payload = layout.payloadSlot(ResultLayout::PayloadSlot);
    if ((fields[flags] & ResultLayout::PayloadRefMask) != 0)
      mask[payload] = 1;
    return true;
  }
  if (hasValueLayout(program, typeId)) {
    const auto& layout = program.valueLayouts[typeId];
    constexpr auto slotSize = static_cast<uint32_t>(sizeof(int32_t));
    if (layout.size == 0 || layout.size % slotSize != 0 ||
        fields.size() != layout.size / slotSize) {
      return fail("bootstrap value layout is invalid");
    }
    for (const auto offset : layout.referenceOffsets) {
      metering::visitGraphNode();
      if (offset % slotSize != 0 || offset > layout.size - slotSize)
        return fail("bootstrap value reference offset is invalid");
      mask[offset / slotSize] = 1;
    }
    return true;
  }
  if (typeId >= program.classLayouts.size() ||
      !program.classLayouts[typeId].isValid) {
    return fail("bootstrap object has no runtime class layout");
  }
  const auto& layout = program.classLayouts[typeId];
  if (fields.size() < layout.totalSlots() ||
      layout.fieldIsRef.size() < layout.fieldCount) {
    return fail(
        "bootstrap class object layout is invalid for type " +
        std::to_string(typeId) + " (slots=" +
        std::to_string(fields.size()) + ", required=" +
        std::to_string(layout.totalSlots()) + ", gc-map=" +
        std::to_string(layout.fieldIsRef.size()) + ")");
  }
  for (uint16_t field = 0; field < layout.fieldCount; ++field) {
    metering::visitGraphNode();
    if (!layout.fieldIsRef[field])
      continue;
    const auto slot = layout.payloadSlot(field);
    const auto exactType = exactClassFieldType(program, typeId, slot);
    if (exactType != 0 &&
        runtimeTypeKind(program, exactType) == RuntimeTypeKind::Value &&
        !hasValueLayout(program, exactType)) {
      continue;
    }
    mask[slot] = 1;
  }
  return true;
}

class Writer {
public:
  explicit Writer(std::shared_ptr<AllocationBudget> budget) : budget(std::move(budget)) {}
  void u8(uint8_t value) {
    payload.reserve(budget, payload.size() + 1);
    payload.bytes.push_back(value);
    written.examine();
  }

  void u16(uint16_t value) {
    u8(static_cast<uint8_t>(value));
    u8(static_cast<uint8_t>(value >> 8));
  }

  void u32(uint32_t value) {
    for (unsigned shift = 0; shift != 32; shift += 8)
      u8(static_cast<uint8_t>(value >> shift));
  }

  void i32(int32_t value) { u32(static_cast<uint32_t>(value)); }

  void raw(const uint8_t* data, std::size_t size, bool meterCopyFirst = false) {
    payload.reserve(budget, payload.size() + size);
    if (meterCopyFirst) {
      PreparationWork::debit(size);
      metering::copyBytes(size);
    }
    payload.bytes.insert(payload.bytes.end(), data, data + size);
    if (!meterCopyFirst)
      written.examine(size);
  }

  ByteVec finish() { return std::move(payload); }

private:
  std::shared_ptr<AllocationBudget> budget;
  ByteVec payload;
  metering::ScanTally written;
};

class Reader {
public:
  explicit Reader(const ByteVec& source) : bytes(source.bytes) {}

  bool u8(uint8_t& value) {
    if (position >= bytes.size())
      return false;
    value = bytes[position++];
    read.examine();
    return true;
  }

  bool u16(uint16_t& value) {
    uint8_t lo = 0;
    uint8_t hi = 0;
    if (!u8(lo) || !u8(hi))
      return false;
    value = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
    return true;
  }

  bool u32(uint32_t& value) {
    value = 0;
    for (unsigned shift = 0; shift != 32; shift += 8) {
      uint8_t part = 0;
      if (!u8(part))
        return false;
      value |= static_cast<uint32_t>(part) << shift;
    }
    return true;
  }

  bool i32(int32_t& value) {
    uint32_t raw = 0;
    if (!u32(raw))
      return false;
    value = static_cast<int32_t>(raw);
    return true;
  }

  bool raw(std::size_t size, std::string& value) {
    if (size > bytes.size() - position)
      return false;
    value.assign(
        reinterpret_cast<const char*>(bytes.data() + position), size);
    position += size;
    read.examine(size);
    return true;
  }

  bool finished() const { return position == bytes.size(); }
  std::size_t remaining() const { return bytes.size() - position; }
  std::size_t offset() const { return position; }
  void seek(std::size_t at) { position = at; }
  bool skip(std::size_t size) {
    if (size > remaining())
      return false;
    position += size;
    return true;
  }

private:
  const std::vector<uint8_t>& bytes;
  std::size_t position = 0;
  metering::ScanTally read;
};

class GraphEncoder {
public:
  GraphEncoder(
      IMemoryManager& memoryManager,
      const LoadedProgram& loadedProgram,
      const AuthorityTable& spawnerAuthority,
      BootstrapTransferError& transferError)
      : memory(memoryManager), program(loadedProgram),
        authority(spawnerAuthority), error(transferError),
        staging(memoryManager.allocationBudget()) {}

  bool encode(
      int32_t closureHandle,
      int32_t argumentsHandle,
      ByteVec& encoded) {
    uint32_t closureIndex = 0;
    IMemoryManager::ObjectView closure{};
    HandleError handleError{};
    if (!parseObjectHandle(closureHandle, closureIndex, handleError) ||
        !memory.tryGetObject(closureIndex, closure) || !closure.fields) {
      return fail("isolate entry is not a live closure object");
    }
    if (closure.typeId >= program.closureFuncs.size() ||
        closure.typeId >= program.closureExposedTypeIds.size() ||
        program.closureExposedTypeIds[closure.typeId] == 0) {
      return fail("isolate entry object is not a callable closure");
    }
    const auto target = program.closureFuncs[closure.typeId];
    if (target.moduleIndex >= program.modules.size() ||
        !program.modules[target.moduleIndex].image ||
        target.funcIndex >=
            program.modules[target.moduleIndex].image->functions.size()) {
      return fail("isolate closure target is invalid");
    }
    const auto& function =
        program.modules[target.moduleIndex].image->functions[target.funcIndex];
    if (function.argCount != 2) {
      return fail("isolate closure must accept its environment and one byte array");
    }

    ByteVec arguments;
    if (!readArguments(argumentsHandle, arguments))
      return false;

    uint32_t root = 0;
    if (!internReference(closureHandle, root))
      return false;
    for (std::size_t cursor = 0; cursor < pending.size(); ++cursor) {
      metering::visitGraphNode();
      if (!readNode(pending[cursor]))
        return false;
    }

    Writer writer(memory.allocationBudget());
    writer.u32(kBootstrapMagic);
    writer.u16(kBootstrapVersion);
    writer.u16(0);
    writer.u32(root);
    writer.u32(static_cast<uint32_t>(arguments.size()));
    if (!arguments.empty())
      writer.raw(arguments.data(), arguments.size());
    writer.u32(static_cast<uint32_t>(nodes.size()));
    for (const auto& node : nodes) {
      metering::visitGraphNode();
      if (!writeNode(writer, node))
        return false;
    }
    encoded = writer.finish();
    return true;
  }

private:
  IMemoryManager& memory;
  const LoadedProgram& program;
  const AuthorityTable& authority;
  BootstrapTransferError& error;
  // Everything below is staging: reserved before it grows.
  StagingCharge staging;
  std::unordered_map<int32_t, uint32_t> references;
  std::vector<int32_t> pending;
  std::vector<TransferNode> nodes;

  // spec: VM-ISO-005(1)
  bool fail(std::string reason, TrapCode code = TrapCode::InvalidTransfer) {
    error = {code, std::move(reason)};
    return false;
  }

  // An unset capability field holds zero and transfers as zero. Anything else
  // must resolve here and be delegable.
  bool encodeCapability(int32_t value, EncodedSlot& slot) {
    if (value == 0) {
      slot.kind = SlotKind::Scalar;
      slot.scalar = 0;
      return true;
    }
    const CapabilityEntry* entry = authority.resolve(value);
    if (!entry)
      return fail("captured capability is not held by the spawning isolate",
                  TrapCode::InvalidCapability);
    if ((entry->rights & cap_rights::kDelegate) == 0)
      return fail("captured capability does not carry the delegate right",
                  TrapCode::CapabilityWidening);
    slot.kind = SlotKind::Capability;
    slot.capability = *entry;
    slot.capability.rights &= kDelegableRights;
    return true;
  }

  bool readArguments(int32_t value, ByteVec& arguments) {
    uint32_t index = 0;
    HandleError handleError{};
    IMemoryManager::ArrayView array{};
    if (!parseArrayHandle(value, index, handleError) ||
        !memory.tryGetArray(index, array) || !array.items ||
        array.elemIsRef || array.elemTypeId != program.u8TypeId) {
      return fail("isolate arguments are not an array<u8>");
    }
    arguments.reserve(memory.allocationBudget(), array.items->size());
    if (!readByteArray(array, program, arguments.bytes))
      return fail("isolate arguments are not an array<u8>");
    return true;
  }

  bool internReference(int32_t value, uint32_t& reference) {
    if (isAbsentHandle(value)) {
      reference = value == kNullHandle ? kNullReference : 0;
      return true;
    }
    if (value < 0)
      return fail("captured reference handle is invalid");
    if (const auto found = references.find(value); found != references.end()) {
      reference = found->second;
      return true;
    }
    if (nodes.size() >= kNullReference - 1)
      return fail("captured graph contains too many objects");
    staging.add(kStagingNodeBytes);
    reference = static_cast<uint32_t>(nodes.size() + 1);
    references.emplace(value, reference);
    pending.push_back(value);
    nodes.emplace_back();
    return true;
  }

  bool readNode(int32_t handle) {
    const auto nodeIndex = references.at(handle) - 1;
    TransferNode node;
    const auto tag = static_cast<uint32_t>(handle) &
                     static_cast<uint32_t>(kRefTagMask);
    HandleError handleError{};
    if (tag == static_cast<uint32_t>(RefTag::Str)) {
      uint32_t index = 0;
      std::string_view text;
      if (!parseStringHandle(handle, index, handleError) ||
          !memory.tryGetString(index, text)) {
        return fail("captured string handle is invalid");
      }
      node.kind = NodeKind::String;
      staging.add(text.size());
      node.text.assign(text);
      metering::copyBytes(text.size());
      nodes[nodeIndex] = std::move(node);
      return true;
    }
    if (tag == static_cast<uint32_t>(RefTag::Arr)) {
      uint32_t index = 0;
      IMemoryManager::ArrayView array{};
      if (!parseArrayHandle(handle, index, handleError) ||
          !memory.tryGetArray(index, array) || !array.items || !array.items) {
        return fail("captured array handle is invalid");
      }
      if (array.provisionToken) {
        node.kind = NodeKind::Providers;
        node.typeId = *array.provisionToken;
        nodes[nodeIndex] = std::move(node);
        return true;
      }
      node.kind = NodeKind::Array;
      node.typeId = array.elemTypeId;
      node.elementIsReference = array.elemIsRef;
      const auto elementKind = runtimeTypeKind(program, array.elemTypeId);
      if (elementKind == RuntimeTypeKind::Unknown)
        return fail("captured array has an unknown element type");
      const bool referencesElements =
          array.elemIsRef &&
          (elementKind != RuntimeTypeKind::Value ||
           hasValueLayout(program, array.elemTypeId));
      const bool capabilityElements = isCapabilityType(program, array.elemTypeId);
      if (!referencesElements && !capabilityElements) {
        node.scalarSource = handle;
        node.scalarChunks = array.items->chunkCount();
        nodes[nodeIndex] = std::move(node);
        return true;
      }
      staging.add(static_cast<uint64_t>(array.items->chunkCount()) * kStagingSlotBytes);
      node.slots.reserve(array.items->chunkCount());
      for (std::size_t chunk = 0; chunk < array.items->chunkCount(); ++chunk) {
        metering::visitGraphNode();
        const auto value = array.items->chunk(chunk);
        EncodedSlot slot;
        if (referencesElements) {
          slot.kind = SlotKind::Reference;
          if (!internReference(value, slot.reference))
            return false;
        } else if (capabilityElements) {
          if (!encodeCapability(value, slot))
            return false;
        } else {
          slot.scalar = value;
        }
        node.slots.push_back(slot);
      }
      nodes[nodeIndex] = std::move(node);
      return true;
    }
    if (tag == static_cast<uint32_t>(RefTag::Obj)) {
      uint32_t index = 0;
      IMemoryManager::ObjectView object{};
      if (!parseObjectHandle(handle, index, handleError) ||
          !memory.tryGetObject(index, object) || !object.fields) {
        return fail("captured object handle is invalid");
      }
      if (object.taskBound)
        return fail("a task belongs to its creating isolate");
      // VM-ISO-001: the destination gets the immutable content, with no edges.
      if (object.typeId == kBigIntTypeId) {
        node.kind = NodeKind::BigInt;
        node.scalarSource = handle;
        nodes[nodeIndex] = std::move(node);
        return true;
      }
      // VM-ISO-002(3), INTRINSIC-013(1): one copied buffer per identity,
      // even when several captured views reach it.
      if (const auto* bytes = memory.bytePayload(index)) {
        node.typeId = object.typeId;
        if (const auto* view = std::get_if<byte_views::View>(bytes)) {
          node.kind = NodeKind::ByteView;
          node.byteView = *view;
          if (!internReference(view->buffer, node.bufferReference))
            return false;
        } else {
          node.kind = NodeKind::ByteBuffer;
          node.scalarSource = handle;
        }
        nodes[nodeIndex] = std::move(node);
        return true;
      }
      // A shared binding's cell would become a second location for one
      // binding (VM-RELOC-008(2)).
      if (object.typeId < program.classLayouts.size() &&
          program.classLayouts[object.typeId].isCell)
        return fail("a shared binding's cell cannot cross an isolate");
      node.kind = NodeKind::Object;
      node.typeId = object.typeId;
      staging.add(static_cast<uint64_t>(object.fields->size()) * (kStagingSlotBytes + 1));
      std::vector<uint8_t> mask;
      if (!objectReferenceMask(program, object.typeId, *object.fields, mask, error))
        return false;
      node.slots.reserve(object.fields->size());
      for (std::size_t field = 0; field < object.fields->size(); ++field) {
        metering::visitGraphNode();
        EncodedSlot slot;
        const auto value = (*object.fields)[field];
        if (mask[field] != 0) {
          slot.kind = SlotKind::Reference;
          if (!internReference(value, slot.reference))
            return false;
        } else if (isCapabilitySlot(program, object.typeId, field)) {
          if (!encodeCapability(value, slot))
            return false;
        } else {
          slot.scalar = value;
        }
        node.slots.push_back(slot);
      }
      nodes[nodeIndex] = std::move(node);
      return true;
    }
    return fail("captured value has an invalid reference tag");
  }

  bool writeNode(Writer& writer, const TransferNode& node) {
    writer.u8(static_cast<uint8_t>(node.kind));
    writer.u32(node.typeId);
    writer.u8(node.elementIsReference ? 1 : 0);
    if (node.kind == NodeKind::ByteBuffer) {
      const auto* payload = memory.bytePayload(static_cast<uint32_t>(node.scalarSource) >> 2);
      const auto* bytes = payload ? std::get_if<byte_views::Buffer>(payload) : nullptr;
      if (!bytes)
        return fail("captured byte buffer is invalid");
      writer.u32(static_cast<uint32_t>(bytes->size()));
      if (!bytes->empty())
        writer.raw(bytes->data(), bytes->size(), true);
      return true;
    }
    if (node.kind == NodeKind::ByteView) {
      writer.u32(node.byteView.length);
      writer.u32(node.bufferReference);
      writer.u32(node.byteView.offset);
      writer.u8(static_cast<uint8_t>(node.byteView.kind));
      return true;
    }
    if (node.kind == NodeKind::Array && node.scalarSource != 0) {
      // Nothing runs between reading and writing the graph, so the array is
      // still the one read; check rather than assume.
      uint32_t index = 0;
      HandleError handleError{};
      IMemoryManager::ArrayView array{};
      if (!parseArrayHandle(node.scalarSource, index, handleError) ||
          !memory.tryGetArray(index, array) || !array.items ||
          array.items->chunkCount() != node.scalarChunks)
        return fail("captured array changed while it was encoded");
      writer.u32(static_cast<uint32_t>(node.scalarChunks));
      for (std::size_t chunk = 0; chunk < node.scalarChunks; ++chunk) {
        writer.u8(static_cast<uint8_t>(SlotKind::Scalar));
        writer.i32(array.items->chunk(chunk));
      }
      return true;
    }
    if (node.kind == NodeKind::BigInt) {
      HandleError invalid{};
      uint32_t index = 0;
      bigint::View value;
      if (!parseObjectHandle(node.scalarSource, index, invalid) || !memory.tryGetBigInt(index, value))
        return fail("captured bigint is invalid");
      writer.u32(static_cast<uint32_t>(value.limbs.size()));
      writer.u8(value.negative ? 1 : 0);
      for (const auto limb : value.limbs)
        writer.u32(limb);
      return true;
    }
    if (node.kind == NodeKind::String) {
      writer.u32(static_cast<uint32_t>(node.text.size()));
      if (!node.text.empty()) {
        writer.raw(
            reinterpret_cast<const uint8_t*>(node.text.data()),
            node.text.size());
      }
      return true;
    }
    writer.u32(static_cast<uint32_t>(node.slots.size()));
    for (const auto& slot : node.slots) {
      writer.u8(static_cast<uint8_t>(slot.kind));
      switch (slot.kind) {
        case SlotKind::Reference:
          writer.u32(slot.reference);
          break;
        case SlotKind::Capability:
          // A mailbox binding carries its route, a service binding its
          // service kind and an isolate handle the isolate it supervises
          // (VM-ISO-002(8)).
          writer.u8(static_cast<uint8_t>(slot.capability.target.kind));
          if (slot.capability.target.kind == CapabilityKind::Service) {
            writer.u8(static_cast<uint8_t>(slot.capability.target.service));
          } else if (slot.capability.target.kind == CapabilityKind::Isolate) {
            writer.u32(slot.capability.target.isolate);
          } else {
            writer.u32(static_cast<uint32_t>(slot.capability.target.route));
            writer.u32(static_cast<uint32_t>(slot.capability.target.route >> 32));
          }
          writer.u32(slot.capability.rights);
          break;
        case SlotKind::Scalar:
          writer.i32(slot.scalar);
          break;
      }
    }
    return true;
  }
};

class GraphDecoder {
public:
  GraphDecoder(
      IMemoryManager& memoryManager,
      const LoadedProgram& loadedProgram,
      AuthorityTable& childAuthority,
      BootstrapTransferError& transferError)
      : memory(memoryManager), program(loadedProgram),
        authority(childAuthority), error(transferError),
        staging(memoryManager.allocationBudget()) {}

  // Two passes over the message. The first validates every node and slot and
  // records only where each node's contents start; the second allocates and
  // fills each object from the message itself. Staging is the node table,
  // reserved before it is sized, and one node's values at a time.
  bool decode(const ByteVec& encoded, DecodedIsolateBootstrap& decoded) {
    Reader reader(encoded);
    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t flags = 0;
    uint32_t root = 0;
    uint32_t argumentCount = 0;
    if (!reader.u32(magic) || !reader.u16(version) || !reader.u16(flags) ||
        !reader.u32(root) || !reader.u32(argumentCount) ||
        magic != kBootstrapMagic || version != kBootstrapVersion || flags != 0) {
      return fail("isolate bootstrap header is invalid");
    }
    const auto argumentsOffset = reader.offset();
    if (!reader.skip(argumentCount))
      return fail("isolate bootstrap arguments are truncated");

    uint32_t nodeCount = 0;
    if (!reader.u32(nodeCount) || root == 0 || root > nodeCount)
      return fail("isolate bootstrap graph root is invalid");
    if (nodeCount > reader.remaining() / kMinEncodedNodeBytes)
      return fail("isolate bootstrap node count exceeds its message");
    staging.add(static_cast<uint64_t>(nodeCount) * kStagingNodeBytes);
    nodes.resize(nodeCount);
    bool hasByteView = false;
    for (auto& node : nodes) {
      metering::visitGraphNode();
      if (!readNode(reader, node, nodeCount))
        return false;
      hasByteView = hasByteView || node.kind == NodeKind::ByteView;
    }
    if (!reader.finished())
      return fail("isolate bootstrap message has trailing data");

    if (hasByteView) {
      for (const auto& node : nodes) {
        metering::visitGraphNode();
        if (node.kind != NodeKind::ByteView)
          continue;
        const auto& buffer = nodes[node.bufferReference - 1];
        const byte_views::View descriptor{0, node.viewOffset, node.count, node.viewKind};
        if (buffer.kind != NodeKind::ByteBuffer || !descriptor.fits(buffer.count))
          return fail("isolate bootstrap byte view has an invalid backing span");
      }
    }

    metering::fillCells(handles, nodes.size() + 1, 0, 4);
    for (std::size_t index = 0; index < nodes.size(); ++index) {
      metering::visitGraphNode();
      const auto& node = nodes[index];
      int32_t handle = 0;
      if (node.kind == NodeKind::ByteView)
        continue; // Its buffer may be a forward reference.
      if (node.kind == NodeKind::String) {
        handle = memory.allocString(
            std::string_view(
                reinterpret_cast<const char*>(encoded.data() + node.offset), node.count));
      } else if (node.kind == NodeKind::BigInt) {
        Reader payload(encoded);
        payload.seek(node.offset);
        uint8_t sign = 0;
        if (!payload.u8(sign) || sign > 1)
          return fail("isolate bootstrap bigint sign is invalid");
        bigint::Scratch scratch(*memory.allocationBudget());
        bigint::Value value(&scratch);
        value.negative = sign != 0;
        bigint::work(node.count);
        value.limbs.resize(node.count);
        for (auto& limb : value.limbs) {
          if (!payload.u32(limb))
            return fail("isolate bootstrap bigint payload is truncated");
        }
        if (value.limbs.empty() ? value.negative : value.limbs.back() == 0)
          return fail("isolate bootstrap bigint is not canonical");
        handle = memory.allocBigInt(value);
      } else if (node.kind == NodeKind::Providers) {
        handle = allocateProviderCollection(memory, program, node.typeId);
      } else if (node.kind == NodeKind::ByteBuffer) {
        handle = memory.allocByteBuffer(node.typeId, node.count,
            std::span<const uint8_t>(encoded.data() + node.offset, node.count));
      } else if (node.kind == NodeKind::Array) {
        handle = memory.allocArray(
            node.typeId,
            node.elementIsReference,
            ArrayStorage(
                arrayElementWidth(program, node.typeId, node.elementIsReference),
                ArrayStorage::elementsForChunks(
                    arrayElementWidth(program, node.typeId, node.elementIsReference),
                    node.count)));
      } else {
        if (node.count > std::numeric_limits<uint16_t>::max())
          return fail("isolate bootstrap object has too many fields");
        handle = memory.allocObject(
            node.typeId,
            static_cast<uint16_t>(node.count));
      }
      if (handle == 0)
        return fail("isolate bootstrap allocation failed");
      handles[index + 1] = handle;
    }

    for (std::size_t index = 0; hasByteView && index < nodes.size(); ++index) {
      metering::visitGraphNode();
      const auto& node = nodes[index];
      if (node.kind != NodeKind::ByteView)
        continue;
      const byte_views::View view{
          handles[node.bufferReference], node.viewOffset, node.count, node.viewKind};
      handles[index + 1] = memory.allocByteView(node.typeId, view);
      if (!handles[index + 1])
        return fail("isolate bootstrap byte view allocation failed");
    }

    for (std::size_t index = 0; index < nodes.size(); ++index) {
      metering::visitGraphNode();
      if (!populate(index, encoded))
        return false;
    }

    const auto closureHandle = handles[root];
    uint32_t closureIndex = 0;
    HandleError handleError{};
    IMemoryManager::ObjectView closure{};
    if (!parseObjectHandle(closureHandle, closureIndex, handleError) ||
        !memory.tryGetObject(closureIndex, closure) || !closure.fields ||
        closure.typeId >= program.closureFuncs.size() ||
        closure.typeId >= program.closureExposedTypeIds.size() ||
        program.closureExposedTypeIds[closure.typeId] == 0) {
      return fail("isolate bootstrap root is not a closure");
    }
    const auto target = program.closureFuncs[closure.typeId];
    if (target.moduleIndex >= program.modules.size() ||
        !program.modules[target.moduleIndex].image ||
        target.funcIndex >=
            program.modules[target.moduleIndex].image->functions.size()) {
      return fail("isolate bootstrap closure target is invalid");
    }
    const auto& function =
        program.modules[target.moduleIndex].image->functions[target.funcIndex];
    if (function.argCount != 2)
      return fail("isolate bootstrap closure has an invalid entry signature");

    const auto argumentsHandle = allocByteArray(
        memory,
        program,
        encoded.data() + argumentsOffset,
        argumentCount);
    if (argumentsHandle == 0)
      return fail("isolate bootstrap argument allocation failed");

    decoded.closureHandle = closureHandle;
    decoded.argumentsHandle = argumentsHandle;
    decoded.closureTypeId = closure.typeId;
    decoded.entryModuleIndex = target.moduleIndex;
    decoded.entryFunctionIndex = target.funcIndex;
    return true;
  }

private:
  // Where a validated node's contents are in the message.
  struct DecodeNode {
    NodeKind kind{NodeKind::String};
    uint32_t typeId = 0;
    bool elementIsReference = false;
    uint32_t count = 0;        // string bytes, or slots
    std::size_t offset = 0;    // first string byte, or first slot
    uint32_t bufferReference = 0;
    uint32_t viewOffset = 0;
    byte_views::Kind viewKind{};
  };

  IMemoryManager& memory;
  const LoadedProgram& program;
  AuthorityTable& authority;
  BootstrapTransferError& error;
  StagingCharge staging;
  std::vector<DecodeNode> nodes;
  std::vector<int32_t> handles;

  bool fail(std::string reason) {
    error = {TrapCode::InvalidTransfer, std::move(reason)};
    return false;
  }

  bool readNode(Reader& reader, DecodeNode& node, uint32_t nodeCount) {
    uint8_t rawKind = 0;
    uint8_t elementIsReference = 0;
    if (!reader.u8(rawKind) || !reader.u32(node.typeId) ||
        !reader.u8(elementIsReference) || rawKind < 1 || rawKind > static_cast<uint8_t>(NodeKind::ByteView) ||
        elementIsReference > 1) {
      return fail("isolate bootstrap node header is invalid");
    }
    node.kind = static_cast<NodeKind>(rawKind);
    node.elementIsReference = elementIsReference != 0;
    if (!reader.u32(node.count))
      return fail("isolate bootstrap node is truncated");
    node.offset = reader.offset();
    if (node.kind == NodeKind::String) {
      if (node.typeId != 0 || node.elementIsReference || !reader.skip(node.count))
        return fail("isolate bootstrap string node is invalid");
      return true;
    }
    if (node.kind == NodeKind::BigInt)
      return (node.typeId == 0 && !node.elementIsReference && node.count <= bigint::maxLimbs &&
              reader.skip(1 + uint64_t{node.count} * 4)) ||
          fail("isolate bootstrap bigint node is invalid");
    if (node.kind == NodeKind::Providers)
      return (node.count == 0 && !node.elementIsReference && isProvisionToken(program, node.typeId)) ||
          fail("isolate bootstrap provider collection is invalid");
    if (node.kind == NodeKind::ByteBuffer)
      return (node.typeId != 0 && node.typeId == program.byteViewTypeIds[0] &&
              !node.elementIsReference && node.count <= byte_views::maximumBytes &&
              reader.skip(node.count)) || fail("isolate bootstrap byte buffer is invalid");
    if (node.kind == NodeKind::ByteView) {
      uint8_t kind = 0;
      if (!reader.u32(node.bufferReference) || node.bufferReference == 0 ||
          node.bufferReference > nodeCount || !reader.u32(node.viewOffset) ||
          !reader.u8(kind) || kind == 0 || kind >= program.byteViewTypeIds.size() ||
          node.typeId == 0 || node.typeId != program.byteViewTypeIds[kind] || node.elementIsReference)
        return fail("isolate bootstrap byte view is invalid");
      node.viewKind = static_cast<byte_views::Kind>(kind);
      return true;
    }
    if (node.count > reader.remaining() / kMinEncodedSlotBytes)
      return fail("isolate bootstrap node slot count exceeds its message");
    EncodedSlot slot;
    for (uint32_t index = 0; index < node.count; ++index) {
      metering::visitGraphNode();
      if (!readSlot(reader, slot, nodeCount))
        return false;
    }
    return true;
  }

  bool readSlot(Reader& reader, EncodedSlot& slot, uint32_t nodeCount) {
    uint8_t rawSlotKind = 0;
    if (!reader.u8(rawSlotKind) ||
        rawSlotKind > static_cast<uint8_t>(SlotKind::Capability))
      return fail("isolate bootstrap slot is invalid");
    slot = EncodedSlot{};
    slot.kind = static_cast<SlotKind>(rawSlotKind);
    switch (slot.kind) {
      case SlotKind::Reference:
        if (!reader.u32(slot.reference) ||
            (slot.reference > nodeCount && slot.reference != kNullReference))
          return fail("isolate bootstrap reference is invalid");
        break;
      case SlotKind::Capability: {
        uint8_t capabilityKind = 0;
        if (!reader.u8(capabilityKind))
          return fail("isolate bootstrap capability is invalid");
        if (capabilityKind == kIsolateTag) {
          // spec: VM-ISO-010(4) — a delegated isolate handle names
          // its isolate and carries supervision rights only.
          uint32_t isolate = 0;
          if (!reader.u32(isolate) || isolate == kInvalidIsolateId ||
              !reader.u32(slot.capability.rights) ||
              (slot.capability.rights & ~cap_rights::kIsolateAll) != 0)
            return fail("isolate bootstrap isolate handle is invalid");
          slot.capability.target = CapabilityTarget::supervised(isolate);
          break;
        }
        if (capabilityKind == kServiceTag) {
          uint8_t rawService = 0;
          const auto service =
              reader.u8(rawService) ? serviceKindFromInt(rawService) : std::nullopt;
          // A host-defined service's rights domain is not reachable from
          // here, and a transferred capability is re-minted in the receiver
          // and admitted against the registration on use, so an unknown
          // kind is held to the service rights bits alone.
          const auto domain = service && isReservedServiceKind(*service)
              ? reservedServiceRightsDomain(*service)
              : kServiceRightsSpace;
          if (!service || !reader.u32(slot.capability.rights) ||
              (slot.capability.rights & ~domain) != 0)
            return fail("isolate bootstrap service capability is invalid");
          slot.capability.target.kind = CapabilityKind::Service;
          slot.capability.target.service = *service;
          break;
        }
        uint32_t routeLow = 0;
        uint32_t routeHigh = 0;
        if (capabilityKind != kMailboxTag ||
            !reader.u32(routeLow) || !reader.u32(routeHigh) ||
            !reader.u32(slot.capability.rights) ||
            (slot.capability.rights & ~kDelegableRights) != 0)
          return fail("isolate bootstrap capability is invalid");
        slot.capability.target.kind = CapabilityKind::Mailbox;
        slot.capability.target.route =
            (static_cast<PortId>(routeHigh) << 32) | routeLow;
        if (!isValidPortId(slot.capability.target.route))
          return fail("isolate bootstrap capability route is invalid");
        break;
      }
      case SlotKind::Scalar:
        if (!reader.i32(slot.scalar))
          return fail("isolate bootstrap scalar is truncated");
        break;
    }
    return true;
  }

  bool populate(std::size_t index, const ByteVec& encoded) {
    const auto& node = nodes[index];
    if (node.kind != NodeKind::Array && node.kind != NodeKind::Object)
      return true;
    // One node's values and slot kinds, reserved before they are built.
    StagingCharge scratch(memory.allocationBudget());
    scratch.add(static_cast<uint64_t>(node.count) * 5);
    std::vector<int32_t> values;
    std::vector<SlotKind> kinds;
    metering::fillCells(values, node.count, 0, 4);
    metering::fillCells(kinds, node.count, SlotKind::Scalar, 1);
    Reader reader(encoded);
    reader.seek(node.offset);
    const auto nodeCount = static_cast<uint32_t>(nodes.size());
    EncodedSlot encodedSlot;
    for (std::size_t slot = 0; slot < node.count; ++slot) {
      if (!readSlot(reader, encodedSlot, nodeCount))
        return false;
      kinds[slot] = encodedSlot.kind;
      switch (encodedSlot.kind) {
        case SlotKind::Reference:
          values[slot] = encodedSlot.reference == kNullReference
              ? kNullHandle : handles[encodedSlot.reference];
          break;
        case SlotKind::Capability: {
          const auto minted =
              authority.mint(encodedSlot.capability.target, encodedSlot.capability.rights);
          if (!minted) {
            error = {TrapCode::BudgetExhausted, "authority table is full"};
            return false;
          }
          values[slot] = *minted;
          break;
        }
        case SlotKind::Scalar:
          values[slot] = encodedSlot.scalar;
          break;
      }
    }
    if (node.kind == NodeKind::Array) {
      const auto elementKind = runtimeTypeKind(program, node.typeId);
      if (elementKind == RuntimeTypeKind::Unknown)
        return fail("isolate bootstrap array element type is invalid");
      const bool expectedReferences =
          node.elementIsReference &&
          (elementKind != RuntimeTypeKind::Value ||
           hasValueLayout(program, node.typeId));
      const bool expectedCapabilities = isCapabilityType(program, node.typeId);
      for (const auto kind : kinds) {
        metering::visitGraphNode();
        if ((kind == SlotKind::Reference) != expectedReferences ||
            (kind == SlotKind::Capability && !expectedCapabilities))
          return fail("isolate bootstrap array slot shape is invalid");
      }
      uint32_t handleIndex = 0;
      HandleError handleError{};
      IMemoryManager::ArrayViewMut target{};
      if (!parseArrayHandle(handles[index + 1], handleIndex, handleError) ||
          !memory.tryGetArrayMut(handleIndex, target) || !target.items) {
        return fail("isolate bootstrap array allocation is invalid");
      }
      if (target.items->chunkCount() != values.size())
        return fail("isolate bootstrap array has a partial element");
      target.items->assignChunks(values);
      return true;
    }

    std::vector<uint8_t> mask;
    if (!objectReferenceMask(program, node.typeId, values, mask, error))
      return false;
    for (std::size_t slot = 0; slot < kinds.size(); ++slot) {
      metering::visitGraphNode();
      if ((kinds[slot] == SlotKind::Reference) != (mask[slot] != 0) ||
          (kinds[slot] == SlotKind::Capability &&
           !isCapabilitySlot(program, node.typeId, slot)))
        return fail("isolate bootstrap object slot shape is invalid");
    }
    uint32_t handleIndex = 0;
    HandleError handleError{};
    IMemoryManager::ObjectViewMut target{};
    if (!parseObjectHandle(handles[index + 1], handleIndex, handleError) ||
        !memory.tryGetObjectMut(handleIndex, target) || !target.fields) {
      return fail("isolate bootstrap object allocation is invalid");
    }
    *target.fields = std::move(values);
    return true;
  }
};

}  // namespace

bool encodeIsolateBootstrap(
    IMemoryManager& memory,
    const LoadedProgram& program,
    const AuthorityTable& authority,
    int32_t closureHandle,
    int32_t argumentsHandle,
    ByteVec& encoded,
    BootstrapTransferError& error) {
  error = {};
  GraphEncoder encoder(memory, program, authority, error);
  return encoder.encode(closureHandle, argumentsHandle, encoded);
}

bool decodeIsolateBootstrap(
    IMemoryManager& memory,
    const LoadedProgram& program,
    AuthorityTable& authority,
    const ByteVec& encoded,
    DecodedIsolateBootstrap& decoded,
    BootstrapTransferError& error) {
  error = {};
  decoded = {};
  GraphDecoder decoder(memory, program, authority, error);
  return decoder.decode(encoded, decoded);
}

}  // namespace caldril::vm
