#include <bit>
#include <limits>

#include <doctest.h>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/intrinsics/byte_view_intrinsics.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_unwind.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {
using namespace caldril::vm;
using byte_views::Kind;

struct NumberVector { Kind kind; uint64_t input; const char* bytes; };
struct BigIntVector { Kind kind; const char* input; const char* bytes; };
#include "fixtures/byte-view-vectors.inc"

VmCell number(double value) { return std::bit_cast<VmCell>(value); }

uint32_t objectIndex(int32_t handle) {
  uint32_t index = 0;
  HandleError error{};
  REQUIRE(parseObjectHandle(handle, index, error));
  return index;
}

struct ByteFixture {
  GcMemoryManager memory;
  LoadedProgram program;
  ModuleImage image;
  VmFunction function;
  VmHost host{};
  Isolate isolate{kRootIsolateId};
  Fiber fiber;
  CallFrame frame;
  std::vector<CallFrame> frames;
  std::optional<VmException> pending;
  UnwindContext unwind{program, image, function, frames, pending, 0, nullptr};
  FiberTable fibers;
  std::vector<CancelSlot> cancelSlots;
  ReadyQueue runQueue;

  explicit ByteFixture(VmConfig config = {}) : memory(config) {
    auto& types = program.byteViewTypeIds;
    program.classLayouts.resize(types.size() + 2);
    program.runtimeTypes.resize(types.size() + 2);
    program.runtimeTypeKinds.resize(types.size() + 2);
    for (uint32_t i = 0; i < types.size(); ++i) {
      types[i] = i + 1;
      program.classLayouts[i + 1].isValid = true;
      program.runtimeTypes[i + 1].kind = RuntimeTypeKind::Class;
      program.runtimeTypeKinds[i + 1] = RuntimeTypeKind::Class;
    }
  }

  VmCell call(IntrinsicId intrinsic, std::initializer_list<VmCell> args) {
    std::vector<VmCell> cells{0};
    cells.insert(cells.end(), args.begin(), args.end());
    IntrinsicArgs window{static_cast<uint16_t>(intrinsic), static_cast<uint16_t>(args.size()), 0,
        cells.data(), cells.size()};
    ValueContext values{window, program, image, function, memory, host, isolate, {},
        [&] {
          RootSetView roots;
          if (cells[0] > 0 && cells[0] <= INT32_MAX)
            roots.retainedReferences.push_back(static_cast<int32_t>(cells[0]));
          return roots;
        }, cells.data(), cells.size()};
    FiberRunResult result;
    ControlContext control{result, fiber, frame, image, function, 0, {}, {}, unwind, fibers, cancelSlots, runQueue};
    const auto step = intrinsics::ByteViewsHandler(values, control).execute();
    REQUIRE(step == Step::Continue);
    return cells[0];
  }

  std::span<uint8_t> bytes(int32_t view) {
    return *memory.mutableBufferBytes(objectIndex(descriptor(view).buffer));
  }

  byte_views::View descriptor(int32_t view) {
    const auto* value = memory.bytePayload(objectIndex(view));
    REQUIRE(value != nullptr);
    return std::get<byte_views::View>(*value);
  }
};

std::string hex(std::span<const uint8_t> bytes) {
  std::string result;
  for (auto byte : bytes) {
    result.push_back("0123456789abcdef"[byte >> 4]);
    result.push_back("0123456789abcdef"[byte & 15]);
  }
  return result;
}
}

// spec: INTRINSIC-013(3)
TEST_CASE("byte view stores match recorded conversion vectors") {
  VmConfig config;
  config.gcAllocThreshold = UINT32_MAX;
  ByteFixture f(config);
  for (const auto& vector : numberVectors) {
    const auto kind = static_cast<int32_t>(vector.kind);
    const auto view = f.call(IntrinsicId::ByteStorageNew, {number(1), kind});
    f.call(IntrinsicId::ByteStorageWriteNumber, {view, number(0), std::bit_cast<VmCell>(vector.input), 0, 0});
    CAPTURE(kind);
    CAPTURE(vector.input);
    CHECK(hex(f.bytes(static_cast<int32_t>(view))) == vector.bytes);
  }
  bigint::Scratch scratch(*f.memory.allocationBudget());
  for (const auto& vector : bigintVectors) {
    const auto kind = static_cast<int32_t>(vector.kind);
    const auto view = f.call(IntrinsicId::ByteStorageNew, {number(1), kind});
    const auto value = f.memory.allocBigInt(bigint::parse(vector.input, 10, &scratch));
    f.call(IntrinsicId::ByteStorageWriteBigInt, {view, number(0), value, 0, 0});
    CAPTURE(kind);
    CAPTURE(vector.input);
    CHECK(hex(f.bytes(static_cast<int32_t>(view))) == vector.bytes);
    const auto roundTrip = f.call(IntrinsicId::ByteStorageReadBigInt, {view, number(0), 0, 0});
    bigint::View returned;
    REQUIRE(f.memory.tryGetBigInt(objectIndex(static_cast<int32_t>(roundTrip)), returned));
    const auto expected = bigint::narrow(64, bigint::parse(vector.input, 10, &scratch),
        vector.kind == Kind::BigInt64, &scratch);
    CHECK(bigint::compare(returned, expected) == 0);
  }
}

// spec: INTRINSIC-013(1)
// spec: INTRINSIC-013(2)
TEST_CASE("opaque byte descriptors reject stale handles and allocate atomically") {
  VmConfig config;
  config.rootBudget.maxHeapBytes = 100;
  ByteFixture f(config);
  CHECK_THROWS_AS(f.call(IntrinsicId::ByteStorageNew, {number(24), int(Kind::Uint8)}), TrapException);
  CHECK(f.memory.allocationBudget()->used == 0);
  CHECK(f.memory.stats().liveObjects == 0);
  const auto handle = static_cast<int32_t>(f.call(IntrinsicId::ByteStorageNew, {number(16), int(Kind::Uint8)}));
  const auto view = f.descriptor(handle);
  CHECK(f.memory.allocationBudget()->used == 96);
  CHECK_THROWS_AS(f.memory.allocByteView(2, {view.buffer, UINT32_MAX, 2, Kind::Uint8}), TrapException);
  CHECK_THROWS_AS(f.memory.allocByteView(2, {view.buffer, 1, 2, Kind::Uint16}), TrapException);
  CHECK_THROWS_AS(f.memory.allocByteView(2, {view.buffer, 0, 1, Kind(99)}), TrapException);
  IMemoryManager::ArrayView arr;
  CHECK_FALSE(f.memory.tryGetArray(objectIndex(handle), arr));
  f.memory.collect(RootSetView{});
  CHECK(f.memory.allocationBudget()->used == 0);
  const auto replacement = f.call(IntrinsicId::ByteStorageNew, {number(16), int(Kind::Uint8)});
  CHECK(replacement != handle);
  CHECK_THROWS_AS(f.call(IntrinsicId::ByteStorageReadNumber, {handle, number(0), 0, 0}), TrapException);
  CHECK_THROWS_AS(f.call(IntrinsicId::ByteStorageReadNumber, {3, number(0), 0, 0}), TrapException);
}

// spec: INTRINSIC-013(1), VM-GC-006(2)
TEST_CASE("byte views trace a shared buffer and keep it alive") {
  ByteFixture f;
  const auto first = static_cast<int32_t>(f.call(IntrinsicId::ByteStorageNew, {number(4), int(Kind::Uint8)}));
  const auto original = f.descriptor(first).buffer;
  const auto second = static_cast<int32_t>(f.call(IntrinsicId::ByteStorageView,
      {original, number(1), number(2), 0, int(Kind::Uint8)}));
  const auto arrayType = static_cast<uint32_t>(f.program.runtimeTypes.size() - 1);
  const auto elementType = f.program.byteViewTypeIds[static_cast<int>(Kind::Uint8)];
  f.program.runtimeTypes[arrayType].kind = RuntimeTypeKind::Array;
  f.program.runtimeTypes[arrayType].elementTypeId = elementType;
  f.program.runtimeTypeKinds[arrayType] = RuntimeTypeKind::Array;
  const auto pair = f.memory.allocArray(elementType, true,
      ArrayStorage(std::vector<int32_t>{first, second}));
  RootSetView roots;
  roots.program = &f.program;
  roots.retainedReferences = {first, second, pair};
  f.memory.collect(roots);
  CHECK(f.descriptor(first).buffer == f.descriptor(second).buffer);
  f.bytes(second)[1] = 13;
  CHECK(f.bytes(first)[1] == 13);

  // One view alone keeps the buffer.
  roots.retainedReferences = {second};
  f.memory.collect(roots);
  CHECK_FALSE(f.memory.isLiveReference(first));
  CHECK(f.memory.isLiveReference(static_cast<int32_t>(original)));
  CHECK(f.bytes(second)[1] == 13);
}

// spec: INTRINSIC-013(4)
// spec: INTRINSIC-013(5)
TEST_CASE("byte view fill and copy debit bytes and refused bounds leave bytes alone") {
  ByteFixture f;
  const auto view = static_cast<int32_t>(f.call(IntrinsicId::ByteStorageNew, {number(64), int(Kind::Uint8)}));
  metering::Meter meter;
  const metering::Meter::Scope scope(&meter);
  f.call(IntrinsicId::ByteStorageFillNumber, {view, number(8), number(0), number(64)});
  CHECK(meter.used() == 4);
  f.call(IntrinsicId::ByteStorageCopyWithin, {view, number(16), number(0), number(16)});
  CHECK(meter.used() == 5);
  for (double index : {-1., 0.5, 64., std::numeric_limits<double>::quiet_NaN()}) {
    try {
      f.call(IntrinsicId::ByteStorageWriteNumber, {view, number(index), number(99), 0, 0});
      FAIL("invalid write succeeded");
    } catch (const TrapException& trap) {
      CHECK(trap.code == TrapCode::InvalidArray);
    }
  }
  CHECK(std::all_of(f.bytes(view).begin(), f.bytes(view).end(), [](uint8_t b) { return b == 8; }));
  CHECK(meter.used() == 5);
}

// spec: VM-VER-009(3)
TEST_CASE("the byte storage call window types every argument and result") {
  BytecodeBuilder code;
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ByteStorageView), 5);
  code.emitRet(0);
  auto function = test::buildFunction("window", 6, 0, code);
  function.regTypes = {VmValueType::Object, VmValueType::Object, VmValueType::F64, VmValueType::F64,
                       VmValueType::Bool, VmValueType::I32};
  auto module = test::buildModule({function}, 0);
  std::string error;
  REQUIRE_MESSAGE(verify(module, &error), error);
  for (std::size_t i = 0; i < function.regTypes.size(); ++i) {
    auto& kind = module.functions.front().regTypes[i];
    kind = VmValueType::Cap;
    CHECK_FALSE(verify(module, &error));
    kind = function.regTypes[i];
  }
}
