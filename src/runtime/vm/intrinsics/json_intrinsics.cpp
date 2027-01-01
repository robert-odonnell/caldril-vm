#include "json_intrinsics.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>

#include "parse_float.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/source_number_format.h"
#include "runtime/vm/slot_storage.h"
#include "runtime/vm/utf8_text.h"
#include "runtime/vm/vm_unwind.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm::intrinsics {
namespace {

// INTRINSIC-010: JSON data and errors are independent of host services.
enum class Error : int32_t { Program = 1, Syntax = 2, UnrepresentableString = 3, LimitExceeded = 4, Cycle = 5 };
constexpr std::size_t kBytes = 16 * 1024 * 1024;
constexpr unsigned kDepth = 128;
// INTRINSIC-004(5), HOST-STEP-002(2). The dispatch boundary publishes
// work once. Poll its outstanding charge and external cancellation during
// long scans, including a single long token. No partial result is visible.
struct Cancelled {};
struct Progress {
  ValueContext& v;
  ControlContext& c;
  metering::Meter* meter = metering::Meter::current();
  uint64_t start = meter ? meter->used() : 0;
  uint32_t left = 256;

  void poll() {
    if (meter && !meter->coversSince(start))
      throw TrapException(c.instPc, TrapCode::BudgetExhausted, "instruction budget exhausted during JSON traversal");
    if (!c.fiber.isolateCancelPending && v.isolate.isCancelRequested()) throw Cancelled{};
  }

  void visit() {
    PreparationWork::debit(1);
    metering::visitGraphNode();
    if (!--left) {
      left = 256;
      poll();
    }
  }
};

struct Scan {
  Progress& work;
  size_t pending = 0;
  ~Scan() { metering::copyBytes(pending); }
  void examine(std::size_t count = 1) {
    PreparationWork::debit(count);
    pending += count;
    if (pending >= 1024) {
      metering::copyBytes(pending & ~size_t{15});
      pending &= 15;
      work.poll();
    }
  }
};

// INTRINSIC-010: scratch capacity is portable, and growth holds both charges
// until the old storage is freed. T is a byte or a record of 32-bit cells.
template <typename T, uint32_t LogicalWidth>
class Scratch {
public:
  explicit Scratch(AllocationBudget& budget) : budget_(budget) {}
  ~Scratch() {
    data_.reset();
    if (capacity_) budget_.release(static_cast<uint64_t>(capacity_) * LogicalWidth);
  }

  void reserve(std::size_t needed) {
    if (needed <= capacity_) return;
    const auto next = std::max(needed, std::max<std::size_t>(16, capacity_ * 2));
    const auto bytes = static_cast<uint64_t>(next) * LogicalWidth;
    budget_.charge(bytes);
    try {
      auto storage = std::make_unique_for_overwrite<T[]>(next);
      PreparationWork::debit(static_cast<uint64_t>(size_) * LogicalWidth);
      if (size_) std::copy_n(data_.get(), size_, storage.get());
      metering::copyBytes(static_cast<uint64_t>(size_) * LogicalWidth);
      data_ = std::move(storage);
    } catch (...) {
      budget_.release(bytes);
      throw;
    }
    if (capacity_) budget_.release(static_cast<uint64_t>(capacity_) * LogicalWidth);
    capacity_ = next;
  }

  void resizeForOverwrite(std::size_t size) {
    reserve(size);
    size_ = size;
  }

  void push(T item) {
    reserve(size_ + 1);
    data_[size_++] = item;
  }

  void append(std::string_view value) requires std::is_same_v<T, char> {
    if (value.empty()) return;
    reserve(size_ + value.size());
    std::memcpy(data_.get() + size_, value.data(), value.size());
    size_ += value.size();
  }

  std::string_view view() const requires std::is_same_v<T, char> {
    return size_ ? std::string_view(data_.get(), size_) : std::string_view{};
  }

  void truncate(std::size_t size) { size_ = size; }
  std::size_t size() const { return size_; }
  T& operator[](std::size_t index) { return data_[index]; }
  const T& operator[](std::size_t index) const { return data_[index]; }

private:
  AllocationBudget& budget_;
  std::unique_ptr<T[]> data_;
  std::size_t size_ = 0;
  std::size_t capacity_ = 0;
};

using Buffer = Scratch<char, 1>;

bool validUtf8(std::string_view text, Progress& work) {
  // Keep each validation chunk on scalar boundaries. A valid continuation
  // run can move the boundary by at most three bytes.
  Scan scanned{work};
  while (!text.empty()) {
    auto n = std::min<size_t>(text.size(), 4096);
    if (n < text.size()) {
      while (n > 4092 && (text[n] & 0xc0) == 0x80) --n;
      if (n == 4092) return false;
    }
    scanned.examine(n);
    if (!utf8::isUtf8(utf8::classify(text.substr(0, n)).shape)) return false;
    text.remove_prefix(n);
  }
  return true;
}

// A compressed binary trie branches only at differing bits. Each byte is
// lifted to 1..256 so that 0 marks the end even for a key containing NUL.
// Lookup examines at most nine branches per key byte (plus the terminator).
class Keys {
public:
  Keys(Progress& work, AllocationBudget& budget) : work(work), keys_(budget), branches_(budget) {}

  std::pair<uint32_t, bool> insert(std::string_view source, uint32_t offset, uint32_t length) {
    const auto index = static_cast<uint32_t>(keys_.size());
    const auto leaf = ~static_cast<int32_t>(index);
    if (index == 0) {
      keys_.push({offset, length});
      root_ = leaf;
      return {0, true};
    }

    const auto key = source.substr(offset, length);
    auto node = root_;
    while (node >= 0) {
      work.visit();
      const auto& branch = branches_[node];
      // An arbitrary leaf below this branch is enough when the new key
      // has already ended. It differs before or at its terminating byte.
      if (branch.bit / 9 > key.size()) {
        node = branch.sample;
        break;
      }
      node = branch.child[direction(key, branch.bit)];
    }
    const auto match = keys_[~node];
    const auto other = source.substr(match.offset, match.length);
    Scan compared{work};
    uint32_t at = 0;
    const auto common = std::min(length, match.length);
    for (; at < common; ++at) {
      compared.examine();
      if (key[at] != other[at]) break;
    }
    if (at == length && at == match.length)
      return {static_cast<uint32_t>(~node), false};

    const auto difference = symbol(key, at) ^ symbol(other, at);
    const auto bit = at * 9u + 9u - std::bit_width(difference);
    auto* link = &root_;
    while (*link >= 0 && branches_[*link].bit < bit) {
      work.visit();
      auto& branch = branches_[*link];
      link = &branch.child[direction(key, branch.bit)];
    }
    Branch branch{bit, {*link, *link}, leaf};
    branch.child[direction(key, bit)] = leaf;
    // Set the link before growing the branch table, which may move it.
    const auto parent = static_cast<uint32_t>(branches_.size());
    *link = static_cast<int32_t>(parent);
    branches_.push(branch);
    keys_.push({offset, length});
    return {index, true};
  }

private:
  struct Key { uint32_t offset, length; };
  struct Branch { uint32_t bit; int32_t child[2]; int32_t sample; };

  static uint32_t symbol(std::string_view key, uint32_t at) {
    return at < key.size() ? static_cast<uint8_t>(key[at]) + 1u : 0u;
  }

  static uint32_t direction(std::string_view key, uint32_t bit) {
    return (symbol(key, bit / 9u) >> (8u - bit % 9u)) & 1u;
  }

  Progress& work;
  Scratch<Key, 8> keys_;
  Scratch<Branch, 16> branches_;
  int32_t root_ = -1;
};

bool digit(char ch) { return ch >= '0' && ch <= '9'; }

void appendUtf8(Buffer& out, uint32_t code, Scan& copied) {
  const auto push = [&](uint32_t byte) {
    out.push(static_cast<char>(byte));
    copied.examine();
  };
  if (code < 0x80) {
    push(code);
    return;
  }
  if (code >= 0x10000) {
    push(0xf0 | (code >> 18));
    push(0x80 | ((code >> 12) & 0x3f));
  } else if (code >= 0x800) {
    push(0xe0 | (code >> 12));
  } else {
    push(0xc0 | (code >> 6));
  }
  if (code >= 0x800)
    push(0x80 | ((code >> 6) & 0x3f));
  push(0x80 | (code & 0x3f));
}

// The standard converter reports both extremes with the same error. The
// position of the first significant digit distinguishes overflow from underflow.
double decimal(std::string_view text, AllocationBudget& budget, Progress& work) {
  double value = 0;
  const auto end = text.data() + text.size();
  // Match OPCODE-006(2)'s whole-token charge. Reserve the portable
  // NUL-terminated staging space also on targets with from_chars.
  MemoryCharge scratch(budget.shared_from_this(), text.size() + 1);
  PreparationWork::debit(text.size());
  metering::copyBytes(text.size());
  const auto read = parseFloat(text.data(), end, value);
  if (read.ptr != end || (read.ec != std::errc{} && read.ec != std::errc::result_out_of_range))
    throw Error::Syntax;
  if (read.ec == std::errc{}) return value;
  const bool negative = text.front() == '-';
  if (negative) text.remove_prefix(1);
  // The overflow/underflow fallback makes at most four passes.
  Scan fallback{work};
  fallback.examine(text.size());
  const auto marker = text.find_first_of("eE");
  const auto mantissa = text.substr(0, marker);
  fallback.examine(mantissa.size());
  const auto first = mantissa.find_first_not_of("0.");
  int64_t exponent = 0;
  if (marker != std::string_view::npos) {
    auto digits = text.substr(marker + 1);
    const bool minus = digits.front() == '-';
    if (minus || digits.front() == '+') digits.remove_prefix(1);
    fallback.examine(digits.size());
    for (char ch : digits)
      exponent = std::min<int64_t>(2 * kBytes, exponent * 10 + ch - '0');
    if (minus) exponent = -exponent;
  }
  fallback.examine(mantissa.size());
  const auto point = mantissa.find('.');
  const auto before = point == std::string_view::npos ? mantissa.size() : point;
  const auto magnitude = exponent + static_cast<int64_t>(before) - static_cast<int64_t>(first == std::string_view::npos ? 0 : first);
  const double absolute = first != std::string_view::npos && magnitude > 0 ? std::numeric_limits<double>::infinity() : 0;
  return negative ? -absolute : absolute;
}

// The TypeScript Map role uses TableEntry<K,V>, five columns, three
// counts and the dictionary bit. Use verified storage and ordinals only.
// CONTRACT-NATIVES-004(6), VM-GC-011(2)
struct Dictionary {
  uint32_t type = 0, entry = 0, value = 0;
  uint16_t slots = 0, entrySlots = 0;
  std::array<uint16_t, 9> field{};
  uint16_t keySlot = 0, valueSlot = 0;
  bool reference = false;

  bool load(const LoadedProgram& p, uint32_t id) {
    if (!id || id >= p.runtimeTypes.size() || id >= p.runtimeClasses.size() ||
        id >= p.classLayouts.size()) return false;
    const auto definition = p.runtimeTypes[id].classTemplateTypeId;
    if (!definition || definition >= p.runtimeTypes.size() ||
        p.runtimeTypes[definition].role != RmodIntrinsicTypeRole::Map) return false;
    const auto& fields = p.runtimeClasses[id].fields;
    const auto& layout = p.classLayouts[id];
    if (fields.size() != field.size() || !layout.isValid) return false;
    type = id;
    slots = layout.totalSlots();
    for (unsigned i = 0; i < fields.size(); ++i) {
      const auto& f = fields[i];
      if (f.typeId >= p.runtimeTypes.size() || f.isReference != (i < 5) ||
          f.slot > UINT16_MAX) return false;
      const auto index = layout.payloadSlot(static_cast<uint16_t>(f.slot));
      if (index + (i >= 5 && i < 8) >= slots) return false;
      field[i] = static_cast<uint16_t>(index);
      if (i < 5) {
        const auto& a = p.runtimeTypes[f.typeId];
        if (a.kind != RuntimeTypeKind::Array) return false;
        if (!i) entry = a.elementTypeId;
        else if (a.elementTypeId != (i == 3 ? p.boolTypeId : p.f64TypeId)) return false;
      } else if (f.typeId != (i == 8 ? p.boolTypeId : p.f64TypeId)) return false;
    }
    if (!entry || entry >= p.runtimeClasses.size() || entry >= p.classLayouts.size()) return false;
    const auto& members = p.runtimeClasses[entry].fields;
    const auto& record = p.classLayouts[entry];
    if (!record.isValid || members.size() != 2 || members[0].typeId != p.stringTypeId ||
        !members[0].isReference || members[0].slot > UINT16_MAX ||
        members[1].slot > UINT16_MAX) return false;
    entrySlots = record.totalSlots();
    value = members[1].typeId;
    // VM-VAL-009. The template declares a Handle even when this
    // instantiation stores a scalar in the two generic payload slots.
    const auto storage = fieldStorage(p, entry, static_cast<uint16_t>(members[1].slot));
    reference = storage == SlotStorage::Reference;
    if (!reference && storage != SlotStorage::Scalar) return false;
    if (!reference && value != p.boolTypeId && value != p.f64TypeId) return false;
    keySlot = static_cast<uint16_t>(record.payloadSlot(static_cast<uint16_t>(members[0].slot)));
    valueSlot = static_cast<uint16_t>(record.payloadSlot(static_cast<uint16_t>(members[1].slot)));
    return keySlot < entrySlots && valueSlot + (value == p.f64TypeId) < entrySlots;
  }
};

std::vector<int32_t>& storage(ValueContext& v, int32_t handle) {
  IMemoryManager::ObjectViewMut view{};
  if (!v.memory.tryGetObjectMut(static_cast<uint32_t>(handle) >> 2, view) || !view.fields)
    throw TrapException(v.args.instPc, TrapCode::InvalidHandle, "missing JSON value storage");
  return *view.fields;
}

int32_t boxed(ValueContext& v, uint32_t type, VmCell bits) {
  const auto& layout = v.program.boxLayout;
  if (!layout.isValid)
    throw TrapException(v.args.instPc, TrapCode::InvalidIntrinsic, "missing scalar box layout");
  const auto handle = v.memory.allocObject(kBoxTypeId, layout.totalSlots());
  auto& fields = storage(v, handle);
  fields[layout.payloadSlot(BoxLayout::TypeIdSlot)] = type;
  fields[layout.payloadSlot(BoxLayout::PayloadSlot)] = cellI32(bits);
  fields[layout.payloadSlot(BoxLayout::PayloadHighSlot)] = static_cast<uint64_t>(bits) >> 32;
  return handle;
}

int32_t numberBox(ValueContext& v, double number) {
  return boxed(v, v.program.f64TypeId, std::bit_cast<VmCell>(number));
}

// INTRINSIC-010(3,4). Only unfinished siblings need staging. A closed
// container is already the program's mutable array or ordered dictionary.
class TextReader {
public:
  TextReader(Progress& progress, const Dictionary& map, int mode)
      : work(progress), v(work.v), budget(*v.memory.allocationBudget()), map(map), mode(mode),
        input(budget), decoded(budget) {}

  int32_t read(std::string_view source) {
    if (!mode && source.size() > kBytes) throw Error::LimitExceeded;
    if (!validUtf8(source, work)) throw Error::UnrepresentableString;
    // The input may be a short string in a relocatable heap slot.
    input.reserve(source.size());
    while (!source.empty()) {
      const auto n = std::min<size_t>(source.size(), 4096);
      copied.examine(n);
      input.append(source.substr(0, n));
      source.remove_prefix(n);
    }
    text = input.view();
    const auto node = parse();
    space();
    if (at != text.size()) throw Error::Syntax;
    if (!node.valid) throw Error::UnrepresentableString;
    if (!mode && node.size > kBytes) throw Error::LimitExceeded;
    return pair(node.value, node.source);
  }

private:
  char peek() {
    if (at == text.size()) return '\0';
    scanned.examine();
    return text[at];
  }

  char next() {
    scanned.examine();
    return text[at++];
  }

  bool take(char ch) {
    if (at == text.size() || peek() != ch) return false;
    ++at;
    return true;
  }

  void expect(char ch) {
    if (!take(ch)) throw Error::Syntax;
  }

  void space() {
    for (char ch = peek(); ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r'; ch = peek())
      ++at;
  }

  void word(std::string_view spelling) {
    scanned.examine(std::min(spelling.size(), text.size() - at));
    if (text.substr(at, spelling.size()) != spelling) throw Error::Syntax;
    at += spelling.size();
  }

  void digits() {
    if (!digit(peek())) throw Error::Syntax;
    do { ++at; } while (digit(peek()));
  }

  uint32_t hex() {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
      if (at == text.size()) throw Error::Syntax;
      const char ch = next();
      value <<= 4;
      if (digit(ch)) value |= ch - '0';
      else if (ch >= 'a' && ch <= 'f') value |= ch - 'a' + 10;
      else if (ch >= 'A' && ch <= 'F') value |= ch - 'A' + 10;
      else throw Error::Syntax;
    }
    return value;
  }

  std::string_view string() {
    expect('"');
    decoded.truncate(0);
    const auto push = [&](char byte) {
      decoded.push(byte);
      copied.examine();
    };
    while (at < text.size()) {
      const auto ch = static_cast<unsigned char>(next());
      if (ch == '"') return decoded.view();
      if (ch < 0x20) throw Error::Syntax;
      if (ch != '\\') {
        push(static_cast<char>(ch));
        continue;
      }
      if (at == text.size()) throw Error::Syntax;
      switch (next()) {
        case '"': push('"'); break;
        case '\\': push('\\'); break;
        case '/': push('/'); break;
        case 'b': push('\b'); break;
        case 'f': push('\f'); break;
        case 'n': push('\n'); break;
        case 'r': push('\r'); break;
        case 't': push('\t'); break;
        case 'u': {
          uint32_t code = hex();
          if (code >= 0xd800 && code <= 0xdbff && peek() == '\\' &&
              text.size() - at >= 2 && text[at + 1] == 'u') {
            scanned.examine();
            at += 2;
            const auto trail = hex();
            if (trail >= 0xdc00 && trail <= 0xdfff)
              code = 0x10000 + ((code - 0xd800) << 10) + trail - 0xdc00;
            else
              at -= 6;
          }
          // Keep isolated surrogate spellings until duplicate keys have been
          // resolved. Only a surviving string makes the value unrepresentable.
          appendUtf8(decoded, code, copied);
          break;
        }
        default: throw Error::Syntax;
      }
    }
    throw Error::Syntax;
  }

  struct Node {
    int32_t key = 0, value = 0, source = 0;
    uint64_t size = 0;
    bool valid = true;
  };

  struct Frame {
    Frame(Progress& work, AllocationBudget& budget, bool object)
        : children(budget), elements(budget), names(budget), keys(work, budget), object(object) {}
    Scratch<Node, 24> children;
    Scratch<int32_t, 4> elements;
    uint64_t extent = 5;
    bool valid = true;
    VmCell lastBits = 0;
    int32_t lastNumber = 0;
    Buffer names;
    Keys keys;
    bool object;
    uint32_t offset = 0, length = 0;
  };

  int32_t pair(int32_t value, int32_t source) {
    ArrayStorage items(4, 2);
    const int32_t pair[] = {value, source};
    std::memcpy(items.data(), pair, sizeof(pair));
    return v.memory.allocArray(v.program.objectTypeId, true, std::move(items));
  }

  // VM-GC-005(1). Collect at sibling boundaries, when all live temporaries
  // are in the pending frames. Duplicate replacement drops the old roots.
  void collect() {
    if (!v.memory.collectionDue()) return;
    v.memory.maybeCollect([&] {
      auto roots = v.buildRoots();
      for (unsigned i = 0; i < depth; ++i) {
        const auto& elements = stack[i]->elements;
        for (size_t j = 0; j < elements.size(); ++j)
          roots.retainedReferences.push_back(elements[j]);
        const auto& children = stack[i]->children;
        for (size_t j = 0; j < children.size(); ++j) {
          const auto& n = children[j];
          roots.retainedReferences.push_back(n.key);
          roots.retainedReferences.push_back(n.value);
          roots.retainedReferences.push_back(n.source);
        }
      }
      return roots;
    });
  }

  void beginMember(Frame& f) {
    space();
    const auto start = at;
    const auto key = string();
    if (mode && (at - start > kBytes || key.size() > kBytes - 5)) throw Error::LimitExceeded;
    if (mode == 2 && !validUtf8(key, work)) throw Error::UnrepresentableString;
    space();
    expect(':');
    f.offset = static_cast<uint32_t>(f.names.size());
    f.length = static_cast<uint32_t>(key.size());
    f.names.append(key);
    copied.examine(key.size());
  }

  void add(Frame& f, Node node) {
    if (!f.object) {
      f.extent += node.size;
      f.valid &= node.valid;
      if (mode == 2) {
        node.key = v.memory.allocString(std::to_string(f.children.size()));
        f.children.push(node);
      } else f.elements.push(node.value);
      return;
    }
    const auto [index, fresh] = f.keys.insert(f.names.view(), f.offset, f.length);
    const auto key = f.names.view().substr(f.offset, f.length);
    node.valid &= validUtf8(key, work);
    node.size += 4 + key.size();
    if (fresh) {
      if (node.valid) node.key = v.memory.allocString(key);
      f.children.push(node);
    } else {
      node.key = f.children[index].key;
      if (node.valid && !node.key) node.key = v.memory.allocString(key);
      f.children[index] = node;
      f.names.truncate(f.offset);
    }
  }

  int32_t dictionary(const Frame& f, bool sources) {
    const auto count = f.children.size();
    ArrayStorage entries(4, count), hashes(8, count), order(8, count), live(4, count);
    for (size_t i = 0; i < count; ++i) {
      work.visit();
      const auto& child = f.children[i];
      const auto entry = v.memory.allocObject(map.entry, map.entrySlots);
      auto& fields = storage(v, entry);
      fields[map.keySlot] = child.key;
      fields[map.valueSlot] = sources ? child.source : child.value;
      entries.set(i, entry);
      order.set64(i, std::bit_cast<VmCell>(static_cast<double>(i)));
      live.set(i, 1);
    }
    // CONTRACT-NATIVES-004(6). As for a host-built map, first lookup
    // builds the index. Enumeration can use the dense columns immediately.
    const auto& p = v.program;
    const int32_t columns[] = {
      v.memory.allocArray(map.entry, true, std::move(entries)),
      v.memory.allocArray(p.f64TypeId, false, std::move(hashes)),
      v.memory.allocArray(p.f64TypeId, false, std::move(order)),
      v.memory.allocArray(p.boolTypeId, false, std::move(live)),
      v.memory.allocArray(p.f64TypeId, false, ArrayStorage(8, 0))
    };
    const auto result = v.memory.allocObject(map.type, map.slots);
    auto& fields = storage(v, result);
    for (unsigned i = 0; i < 5; ++i) fields[map.field[i]] = columns[i];
    const auto bits = std::bit_cast<uint64_t>(static_cast<double>(count));
    for (unsigned i = 5; i < 8; ++i) {
      fields[map.field[i]] = static_cast<int32_t>(bits);
      fields[map.field[i] + 1] = static_cast<int32_t>(bits >> 32);
    }
    fields[map.field[8]] = 1;
    return result;
  }

  Node close(const Frame& f) {
    Node result;
    result.size = f.extent;
    result.valid = f.valid;
    for (size_t i = 0; i < f.children.size(); ++i) {
      work.visit();
      result.valid &= f.children[i].valid;
      if (f.object) result.size += f.children[i].size;
    }
    if (!result.valid) return result;
    if (f.object) result.value = dictionary(f, false);
    else {
      const auto count = mode == 2 ? f.children.size() : f.elements.size();
      ArrayStorage items(4, count);
      for (size_t i = 0; i < count; ++i) {
        work.visit();
        items.set(i, mode == 2 ? f.children[i].value : f.elements[i]);
      }
      result.value = v.memory.allocArray(v.program.objectTypeId, true, std::move(items));
    }
    if (mode == 2) result.source = pair(result.value, dictionary(f, true));
    return result;
  }

  Node parse() {
    for (;;) {
      space();
      const auto first = peek();
      work.visit();
      Node node;
      if (first == '[' || first == '{') {
        if (depth == kDepth) throw Error::LimitExceeded;
        ++at;
        auto& frame = stack[depth++].emplace(work, budget, first == '{');
        space();
        if (!take(frame.object ? '}' : ']')) {
          if (frame.object) beginMember(frame);
          continue;
        }
        node = close(frame);
        stack[--depth].reset();
      } else {
        const auto start = at;
        node = scalar(first);
        if (mode && (at - start > kBytes || node.size > kBytes)) throw Error::LimitExceeded;
        if (mode == 2 && !node.valid) throw Error::UnrepresentableString;
        if (mode == 2)
          node.source = pair(node.value, v.memory.allocString(text.substr(start, at - start)));
      }
      while (depth) {
        auto& frame = *stack[depth - 1];
        add(frame, node);
        collect();
        space();
        if (take(',')) {
          if (frame.object) beginMember(frame);
          break;
        }
        expect(frame.object ? '}' : ']');
        node = close(frame);
        stack[--depth].reset();
      }
      if (!depth) return node;
    }
  }

  Node scalar(char first) {
    switch (first) {
      case 'n': word("null"); return {0, kNullHandle, 0, 1};
      case 'f': word("false"); return {0, boxed(v, v.program.boolTypeId, 0), 0, 1};
      case 't': word("true"); return {0, boxed(v, v.program.boolTypeId, 1), 0, 1};
      case '"': {
        const auto value = string();
        const bool valid = validUtf8(value, work);
        return {0, valid ? v.memory.allocString(value) : 0, 0, 5 + value.size(), valid};
      }
    }
    const auto start = at;
    take('-');
    if (!take('0')) digits();
    if (take('.')) digits();
    if (take('e') || take('E')) {
      if (!take('+')) take('-');
      digits();
    }
    const auto number = decimal(text.substr(start, at - start), budget, work);
    // Equal array elements may share their immutable scalar box. Compare
    // bits so a run of zeroes cannot erase the sign of negative zero.
    if (depth && !stack[depth - 1]->object) {
      auto& f = *stack[depth - 1];
      const auto bits = std::bit_cast<VmCell>(number);
      if (!f.lastNumber || f.lastBits != bits) {
        f.lastNumber = numberBox(v, number);
        f.lastBits = bits;
      }
      return {0, f.lastNumber, 0, 9};
    }
    return {0, numberBox(v, number), 0, 9};
  }

  Progress& work;
  ValueContext& v;
  AllocationBudget& budget;
  const Dictionary& map;
  int mode;
  Buffer input, decoded;
  Scan scanned{work}, copied{work};
  std::string_view text;
  std::size_t at = 0;
  unsigned depth = 0;
  std::array<std::optional<Frame>, kDepth> stack;
};

// INTRINSIC-010. The walk has no program calls and no heap allocation
// until publication. A failed probe can therefore leave conversion entirely
// to ordinary frames, even when the first unsupported value is deeply nested.
class TextWriter {
  struct Value {
    int32_t handle = 0;
    uint32_t scalar = 0;
    VmCell bits = 0;
    bool missing() const { return !scalar && handle == kUndefinedHandle; }
  };

  struct Frame {
    int32_t handle = 0;
    size_t next = 0, end = 0;
    bool array = false, written = false;
    const ClassFieldTable* table = nullptr;
    int32_t order = 0;
    Dictionary map;
    int32_t entries = 0, live = 0;
    size_t ordered = 0;
    bool indexed = false;
  };

public:
  TextWriter(Progress& progress, int style, double level, std::string_view gap)
      : work(progress), v(work.v), p(v.program), budget(*v.memory.allocationBudget()), text(budget),
        names(budget), positions(budget), gap(gap), level(level), display(style == 2), open(style == 1) {}

  std::string_view write(int32_t handle, int32_t list) {
    if (!isAbsentHandle(list)) {
      const auto array = elements(list);
      if (!array.elemIsRef || array.elemTypeId != p.stringTypeId) throw Error::Program;
      filtered = true;
      Keys keys(work, budget);
      Buffer bytes(budget);
      for (size_t i = 0; i < array.items->size(); ++i) {
        work.visit();
        const auto name = array.items->get(i);
        const auto key = stringOf(name);
        const auto start = bytes.size();
        if (key.size() > UINT32_MAX - start) throw Error::Program;
        bytes.append(key);
        copied.examine(key.size());
        if (keys.insert(bytes.view(), static_cast<uint32_t>(start),
                        static_cast<uint32_t>(key.size())).second) names.push(name);
        else bytes.truncate(start);
      }
    }
    Value value{handle};
    if (!display && value.missing()) throw Error::Program;
    for (;;) {
      work.visit();
      emit(value);
      for (;;) {
        if (!depth) {
          if (unpaired) throw Error::UnrepresentableString;
          return text.view();
        }
        auto& f = stack[depth - 1];
        if (next(f, value)) break;
        if (f.written) {
          if (display && !f.array) append(" ");
          else line(depth - 1);
        }
        append(f.array ? "]" : "}");
        positions.truncate(f.ordered);
        --depth;
      }
    }
  }

  // TS-JSON-002(4). Only for program conversions: the dictionary view
  // snapshots all values before the first nested toJSON. Names used after
  // allocation always come from immutable module metadata.
  int32_t snapshot(int32_t handle, bool printing) {
    if ((handle & kRefTagMask) != static_cast<int>(RefTag::Obj)) return kUndefinedHandle;
    const auto view = object(handle);
    if (view.typeId >= p.classFields.size()) return kUndefinedHandle;
    const auto& table = p.classFields[view.typeId];
    if (printing ? !table.displayPrefix : !table.jsonData) return kUndefinedHandle;
    Frame frame;
    frame.handle = handle;
    size_t start = 0;
    if (printing) {
      const auto keys = elements(v.arg(1));
      if (!keys.elemIsRef || keys.elemTypeId != p.stringTypeId || !(level < keys.items->size()))
        throw Error::Program;
      frame.table = &table;
      frame.order = v.arg(1);
      frame.end = keys.items->size();
      start = static_cast<size_t>(level);
    } else describe(frame, table, *view.fields);
    Scratch<int32_t, 4> parts(budget);
    if (!printing) parts.push(v.memory.allocString("Dictionary"));
    for (size_t i = start; i < frame.end; ++i) {
      work.visit();
      std::string_view key;
      Value value;
      if (!field(frame, i, key, value)) {
        if (printing) throw Error::Program;
        continue;
      }
      parts.push(v.memory.allocString(key));
      parts.push(value.scalar ? boxed(v, value.scalar, value.bits) : value.handle);
      if (printing && !value.scalar && !isAbsentHandle(value.handle) &&
          (value.handle & kRefTagMask) != static_cast<int>(RefTag::Str)) break;
    }
    ArrayStorage result(4, parts.size());
    for (size_t i = 0; i < parts.size(); ++i) result.set(i, parts[i]);
    return v.memory.allocArray(p.objectTypeId, true, std::move(result));
  }

private:
  void describe(Frame& frame, const ClassFieldTable& table, const std::vector<int32_t>& fields) {
    frame.table = &table;
    frame.end = table.outputMembers.size();
    if (!filtered && table.orderSlot != UINT32_MAX) {
      if (table.orderSlot >= fields.size()) throw Error::Program;
      const auto order = fields[table.orderSlot];
      if (!isAbsentHandle(order)) {
        const auto array = elements(order);
        if (!array.elemIsRef || array.elemTypeId != p.stringTypeId || array.items->size() != frame.end)
          throw Error::Program;
        frame.order = order;
      }
    }
  }

  IMemoryManager::ObjectView object(int32_t handle) {
    uint32_t index = 0;
    HandleError error{};
    IMemoryManager::ObjectView view{};
    if (!parseObjectHandle(handle, index, error) || !v.memory.tryGetObject(index, view) || !view.fields)
      throw TrapException(v.args.instPc, TrapCode::InvalidHandle, "invalid output object");
    return view;
  }

  std::string_view stringOf(int32_t handle) {
    HandleError error{};
    std::string_view result;
    if (!getStringView(&v.memory, handle, result, error))
      throw TrapException(v.args.instPc, error.code, error.reason);
    return result;
  }

  IMemoryManager::ArrayView elements(int32_t handle) {
    HandleError error{};
    IMemoryManager::ArrayView result{};
    if (!getArrayView(&v.memory, handle, result, error) || !result.items)
      throw TrapException(v.args.instPc, TrapCode::InvalidHandle, "invalid output array");
    return result;
  }

  static VmCell bits(const std::vector<int32_t>& fields, size_t index) {
    if (index + 1 >= fields.size()) throw Error::Program;
    return static_cast<VmCell>(static_cast<uint32_t>(fields[index]) |
        (static_cast<uint64_t>(static_cast<uint32_t>(fields[index + 1])) << 32));
  }

  void charge(size_t size) {
    if (display) return;
    if (size > kBytes - extent) throw Error::LimitExceeded;
    extent += size;
  }

  void append(std::string_view part) {
    if (part.size() > (display ? 0x7fffffffu : kBytes) - text.size())
      throw Error::LimitExceeded;
    text.append(part);
    copied.examine(part.size());
  }

  void line(unsigned count) {
    if (gap.empty()) return;
    append("\n");
    while (count--) append(gap);
  }

  void scalar(uint32_t type, VmCell value) {
    if (type == p.boolTypeId) {
      charge(1);
      append(value ? "true" : "false");
    } else if (type == p.f64TypeId) {
      charge(9);
      const auto number = std::bit_cast<double>(value);
      // TS-LIBRARY-011(26). Only console display preserves the sign of zero.
      if (display && number == 0 && std::signbit(number)) append("-0");
      else if (!display && !std::isfinite(number)) append("null");
      else {
        metering::work(2);
        MemoryCharge scratch(budget.shared_from_this(), 128);
        append(formatSourceNumber(number));
      }
    } else throw Error::Program;
  }

  void emit(Value value) {
    if (value.scalar) return scalar(value.scalar, value.bits);
    const auto handle = value.handle;
    if (isAbsentHandle(handle)) {
      charge(1);
      append(display && !handle ? "undefined" : "null");
      return;
    }
    const auto tag = static_cast<RefTag>(handle & kRefTagMask);
    if (tag == RefTag::Str) {
      const auto s = stringOf(handle);
      charge(5 + s.size());
      string(s);
      return;
    }
    Frame frame;
    frame.handle = handle;
    frame.array = tag == RefTag::Arr;
    if (frame.array) {
      frame.end = elements(handle).items->size();
    } else {
      const auto view = object(handle);
      const auto& fields = *view.fields;
      if (view.typeId == kBoxTypeId) {
        const auto& layout = p.boxLayout;
        if (!layout.isValid || fields.size() < layout.totalSlots()) throw Error::Program;
        return scalar(fields[layout.payloadSlot(BoxLayout::TypeIdSlot)],
                      bits(fields, layout.payloadSlot(BoxLayout::PayloadSlot)));
      }
      if (frame.map.load(p, view.typeId)) {
        const auto& map = frame.map;
        if (fields.size() < map.slots || !fields[map.field[8]]) throw Error::Program;
        frame.entries = fields[map.field[0]];
        frame.live = fields[map.field[3]];
        const auto used = std::bit_cast<double>(bits(fields, map.field[5]));
        const auto entries = elements(frame.entries), live = elements(frame.live);
        if (!entries.elemIsRef || entries.elemTypeId != map.entry || live.elemTypeId != p.boolTypeId ||
            !(used >= 0 && used <= entries.items->size() && used <= live.items->size()))
          throw Error::Program;
        frame.end = static_cast<size_t>(used);
      } else {
        if (view.typeId >= p.classFields.size()) throw Error::Program;
        const auto& table = p.classFields[view.typeId];
        if (display ? !table.displayPrefix : !table.jsonData) throw Error::Program;
        // Open name lists can select prototype properties and getters.
        if (open && filtered) throw Error::Program;
        if (display) append(*table.displayPrefix);
        describe(frame, table, fields);
      }
    }
    if (display && level + depth >= 4) {
      append(frame.array ? "[...]" : "{...}");
      return;
    }
    if (!display) {
      for (unsigned i = 0; i < depth; ++i) {
        work.visit();
        if (stack[i].handle == handle) throw Error::Cycle;
      }
    }
    if (depth == kDepth) throw Error::LimitExceeded;
    charge(5);
    append(frame.array ? "[" : "{");
    frame.ordered = positions.size();
    if (display && frame.entries && !filtered) orderMembers(frame);
    stack[depth++] = frame;
  }

  int compare(std::string_view a, std::string_view b) {
    scanned.examine(1 + std::min(a.size(), b.size()));
    return a.compare(b);
  }

  bool field(const Frame& f, size_t i, std::string_view& key, Value& value) {
    const auto& table = *f.table;
    size_t index;
    if (filtered || f.order) {
      key = stringOf(filtered ? names[i] : elements(f.order).items->get(i));
      size_t lo = 0, hi = table.outputMembers.size();
      while (lo < hi) {
        work.visit();
        const auto mid = lo + (hi - lo) / 2;
        if (compare(table.outputMembers[mid].first, key) < 0) lo = mid + 1;
        else hi = mid;
      }
      if (lo == table.outputMembers.size() || compare(table.outputMembers[lo].first, key)) return false;
      index = lo;
      key = table.outputMembers[index].first;
    } else {
      index = table.declarationOrder[i];
      key = table.outputMembers[index].first;
    }
    const auto& slot = table.fields[table.outputMembers[index].second];
    const auto& fields = *object(f.handle).fields;
    if (slot.slot >= fields.size() || slot.presenceSlot >= fields.size()) throw Error::Program;
    const auto low = fields[slot.slot];
    if (slot.presenceMask && !low && !(fields[slot.presenceSlot] & slot.presenceMask)) return false;
    value = slot.isReference ? Value{low} : Value{0, slot.typeId, slot.byteSize == 8 ? bits(fields, slot.slot) : low};
    return true;
  }

  // TS-LIBRARY-011(26). A dictionary's entry is labelled as a declared
  // member is: only a name that is no plain one has quotes.
  bool plainName(std::string_view key) {
    if (key.empty() || digit(key.front())) return false;
    escaped.examine(key.size());
    return std::all_of(key.begin(), key.end(), [](char ch) {
      return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || digit(ch) || ch == '_' || ch == '$';
    });
  }

  // TS-LIBRARY-011(26). Array indices precede other string keys.
  // Sort by index, breaking ties (including non-indices) by insertion
  // position. Only allocate a permutation on finding an inversion.
  static uint32_t indexOf(std::string_view key) {
    if (key.empty() || key.size() > 10 || (key.size() > 1 && key.front() == '0')) return UINT32_MAX;
    uint64_t index = 0;
    for (char ch : key) {
      if (!digit(ch)) return UINT32_MAX;
      index = index * 10 + (ch - '0');
    }
    return index < UINT32_MAX ? static_cast<uint32_t>(index) : UINT32_MAX;
  }

  void orderMembers(Frame& f) {
    const auto entries = elements(f.entries), live = elements(f.live);
    uint32_t previous = 0;
    for (size_t next = 0; next < f.end;) {
      work.visit();
      const auto i = next++;
      if (!live.items->get(i)) continue;
      const auto entry = object(entries.items->get(i));
      if (entry.typeId != f.map.entry || entry.fields->size() < f.map.entrySlots) throw Error::Program;
      const auto index = indexOf(stringOf((*entry.fields)[f.map.keySlot]));
      if (f.indexed) positions.push((uint64_t(index) << 32) | i);
      else if (index < previous) {
        f.indexed = true;
        next = 0; // Restart and collect positions, skipping deleted entries.
      }
      previous = index;
    }
    if (!f.indexed) return;
    f.end = positions.size() - f.ordered;
    metering::work(f.end * std::bit_width(f.end));
    auto first = &positions[f.ordered];
    std::sort(first, first + f.end);
  }

  bool member(const Frame& f, size_t i, std::string_view& key, Value& value) {
    if (f.indexed) i = static_cast<uint32_t>(positions[f.ordered + i]);
    const auto& map = f.map;
    const auto entries = elements(f.entries), live = elements(f.live);
    for (size_t at = filtered ? 0 : i; at < (filtered ? f.end : i + 1); ++at) {
      work.visit();
      if (!live.items->get(at)) continue;
      const auto entry = object(entries.items->get(at));
      if (entry.typeId != map.entry || entry.fields->size() < map.entrySlots) throw Error::Program;
      const auto& fields = *entry.fields;
      key = stringOf(fields[map.keySlot]);
      if (filtered && compare(key, stringOf(names[i]))) continue;
      // HIL's open-object reader lists integer keys first. Keep that
      // ordering in program code when an index could move.
      if (open && !filtered && !key.empty() && digit(key.front())) throw Error::Program;
      value = map.reference ? Value{fields[map.valueSlot]} :
          Value{0, map.value, map.value == p.f64TypeId ? bits(fields, map.valueSlot) : fields[map.valueSlot]};
      return true;
    }
    return false;
  }

  bool next(Frame& f, Value& value) {
    const auto end = filtered && !f.array ? names.size() : f.end;
    while (f.next < end) {
      work.visit();
      const auto i = f.next++;
      std::string_view key;
      if (f.array) {
        const auto array = elements(f.handle);
        const auto item = array.items->get64(i);
        value = array.elemIsRef ? Value{cellI32(item)} : Value{0, array.elemTypeId, item};
      } else {
        if (!(f.table ? field(f, i, key, value) : member(f, i, key, value))) continue;
        if (!display && value.missing()) continue;
      }
      if (f.written) append(display ? ", " : ",");
      else if (display && !f.array) append(" ");
      line(depth);
      if (!f.array) {
        charge(4 + key.size());
        if (display && (f.table || plainName(key))) append(key);
        else string(key);
        append(display || !gap.empty() ? ": " : ":");
      }
      f.written = true;
      return true;
    }
    return false;
  }

  Progress& work;
  ValueContext& v;
  const LoadedProgram& p;
  AllocationBudget& budget;
  Buffer text;
  Scratch<int32_t, 4> names;
  Scratch<uint64_t, 8> positions;
  std::string_view gap;
  double level;
  bool display, open, filtered = false, unpaired = false;
  Scan scanned{work}, copied{work}, escaped{work};
  size_t extent = 0;
  unsigned depth = 0;
  std::array<Frame, kDepth> stack;
  void string(std::string_view value) {
    append("\"");
    size_t plain = 0;
    for (size_t i = 0; i < value.size(); ++i) {
      escaped.examine();
      const auto ch = static_cast<unsigned char>(value[i]);
      // INTRINSIC-010(4). Unit slicing can produce a WTF-8 surrogate.
      // Delay refusal until the whole walk succeeds without callbacks.
      if (ch == 0xed && i + 1 < value.size() && static_cast<unsigned char>(value[i + 1]) >= 0xa0)
        unpaired = true;
      if (ch >= 0x20 && ch != '"' && ch != '\\') continue;
      append(value.substr(plain, i - plain));
      plain = i + 1;
      switch (ch) {
        case '"': append("\\\""); break;
        case '\\': append("\\\\"); break;
        case '\b': append("\\b"); break;
        case '\f': append("\\f"); break;
        case '\n': append("\\n"); break;
        case '\r': append("\\r"); break;
        case '\t': append("\\t"); break;
        default:
          constexpr std::string_view hex = "0123456789abcdef";
          const char escapeSequence[] = {'\\', 'u', '0', '0', hex[ch >> 4], hex[ch & 15]};
          append(std::string_view(escapeSequence, sizeof(escapeSequence)));
      }
    }
    append(value.substr(plain));
    append("\"");
  }

};

} // namespace

// spec: INTRINSIC-010
Step ReadJsonHandler::execute() {
  HandleError error{};
  std::string_view text;
  uint32_t index = 0;
  if (!getStringView(&v.memory, v.arg(0), text, error) ||
      !parseObjectHandle(v.arg(1), index, error))
    trap(error.code, error.reason);
  IMemoryManager::ObjectView witness{};
  Dictionary map;
  if (!v.memory.tryGetObject(index, witness) || !map.load(v.program, witness.typeId) ||
      !map.reference || map.value != v.program.objectTypeId || v.arg(2) < 0 || v.arg(2) > 2)
    trap(TrapCode::TypeMismatch, "invalid JSON dictionary or mode");

  int32_t result;
  try {
    Progress work{v, c};
    TextReader reader(work, map, v.arg(2));
    result = reader.read(text);
  } catch (Cancelled) {
    c.frame.pc = c.instPc;
    c.fiber.isolateCancelPending = true;
    return Step::Continue;
  } catch (Error code) {
    result = numberBox(v, static_cast<int>(code));
  }
  if (!v.setResult(result)) trap(TrapCode::InvalidReg, "invalid reg r0");
  v.memory.maybeCollect(v.buildRoots);
  return Step::Continue;
}

Step RenderValueHandler::execute() {
  HandleError error{};
  std::string_view gap;
  if (!getStringView(&v.memory, v.arg(2), gap, error))
    trap(error.code, error.reason);
  const auto style = v.arg(3);
  const auto level = std::bit_cast<double>(v.arg64(4));
  if (style < 0 || style > 4 || !(level >= 0) || gap.size() > 40 || (style == 2 && !gap.empty()))
    trap(TrapCode::TypeMismatch, "invalid output style");
  int32_t result;
  try {
    Progress work{v, c};
    TextWriter writer(work, style, level, gap);
    result = style >= 3 ? writer.snapshot(v.arg(0), style == 4) : v.memory.allocString(writer.write(v.arg(0), v.arg(1)));
  } catch (Cancelled) {
    c.frame.pc = c.instPc;
    c.fiber.isolateCancelPending = true;
    return Step::Continue;
  } catch (Error code) {
    if (code == Error::UnrepresentableString) {
      // VM-TRAP-012(2). Preserve the coded exception of the previous
      // writer, including finally blocks and foreign task propagation.
      c.fiber.discardPendingThrow();
      VmException ex{};
      ex.code = runtimeCodeOf(TrapCode::InvalidArray);
      ex.throwPc = c.instPc;
      ex.throwModule = c.frame.moduleIndex;
      ex.throwFuncId = c.frame.funcId;
      ex.throwFrameId = c.fiber.ensureFrameId(c.frame.frameId);
      if (const auto* span = lookupSpan(v.fn, c.instPc)) ex.throwSpan = *span;
      c.fiber.pending = ex;
      CallFrame::UnwindState unwind{};
      if (auto fault = unwindFrom(c.fiber.stack.size() - 1, c.instPc, unwind, c.unwind))
        return c.fault(*fault);
      return Step::Continue;
    }
    result = code == Error::Program ? kUndefinedHandle : numberBox(v, static_cast<int>(code));
  }
  if (!v.setResult(result)) trap(TrapCode::InvalidReg, "invalid reg r0");
  v.memory.maybeCollect(v.buildRoots);
  return Step::Continue;
}

} // namespace caldril::vm::intrinsics
