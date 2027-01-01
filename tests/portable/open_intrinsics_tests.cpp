// An intrinsic's safety is its own, so any module may call it. Each program here is
// built from bytecode in a module named "app", which no rule knows.

#include <bit>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest.h>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/bigint.h"
#include "runtime/vm/memory/byte_views.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/regex.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {
using namespace caldril::vm;

constexpr uint16_t firstOpened = 197, lastOpened = 240;
constexpr uint32_t byteTypes = 13, stringType = 20, bytesType = 21, u8Type = 22, f64Type = 23;

VmValueType kindOf(char letter) {
  switch (letter) {
    case 'a': return VmValueType::Array;
    case 's': return VmValueType::String;
    case 'c': return VmValueType::Cap;
    case 't': return VmValueType::TypeId;
    case 'i': return VmValueType::I32;
    case 'u': return VmValueType::U8;
    case 'f': return VmValueType::F32;
    case 'h': case '*': return VmValueType::Handle;
    case 'l': return VmValueType::I64;
    case 'b': return VmValueType::Bool;
    case 'd': return VmValueType::F64;
    default: return VmValueType::Object;
  }
}

ModuleImage app(VmFunction function) {
  auto module = test::buildModule({std::move(function)}, 0);
  module.stringPool = {"app", "text", "é"};
  return module;
}

// Loads an ordinary module as the only one, with the runtime types the calls name.
// The program refers to `images`, which must outlive it.
void loadApp(std::vector<ModuleImage>& images, LoadedProgram& program) {
  std::string error;
  REQUIRE_MESSAGE(loadProgram(images, program, &error), error);
  program.classLayouts.resize(f64Type + 1);
  program.runtimeTypes.resize(f64Type + 1);
  program.runtimeTypeKinds.resize(f64Type + 1);
  program.typeIsRef.resize(f64Type + 1);
  for (uint32_t kind = 0; kind < byteTypes; ++kind) {
    program.byteViewTypeIds[kind] = kind + 1;
    program.classLayouts[kind + 1].isValid = true;
    program.runtimeTypes[kind + 1].kind = RuntimeTypeKind::Class;
    program.runtimeTypeKinds[kind + 1] = RuntimeTypeKind::Class;
    program.typeIsRef[kind + 1] = 1;
  }
  program.runtimeTypes[bytesType].kind = RuntimeTypeKind::Array;
  program.runtimeTypes[bytesType].elementTypeId = u8Type;
  program.typeIsRef[stringType] = program.typeIsRef[bytesType] = 1;
  program.stringTypeId = stringType;
  program.u8TypeId = u8Type;
  program.f64TypeId = f64Type;
  program.bigIntTypeId = kBigIntTypeId;
  program.resultLayout.isValid = true;
}

VmExecResult runApp(VmFunction function) {
  std::vector<ModuleImage> images{app(std::move(function))};
  LoadedProgram program;
  loadApp(images, program);
  return exec(program, FuncRef{0, 0});
}

// The value a program returns and the units it is charged, collecting at every
// `threshold` allocations. Registers 0, 4 and 5 hold the references it keeps.
std::pair<int32_t, uint64_t> chargeApp(VmFunction function, uint32_t threshold) {
  function.regTypes.assign(function.regCount, VmValueType::I32);
  for (const auto reference : {0, 4, 5}) function.regTypes[reference] = VmValueType::Object;
  std::vector<ModuleImage> images{app(std::move(function))};
  LoadedProgram program;
  loadApp(images, program);
  VmConfig config;
  config.gcAllocThreshold = threshold;
  config.contexts = makeMachineDrivenExecutionContexts();
  auto session = VmSession::create(program, FuncRef{0, 0}, config);
  uint64_t units = 0;
  VmDriveReport report;
  do {
    report = session.drive(1'000'000);
    units += report.stepsUsed;
  } while (report.state != VmDriveState::Exited);
  REQUIRE_MESSAGE(!session.driveResult()->trapped, session.driveResult()->trapMsg);
  return {session.driveResult()->value, units};
}

void f64(BytecodeBuilder& code, uint16_t reg, double value) {
  code.emitF64ConstBits(reg, std::bit_cast<uint64_t>(value));
}

void call(BytecodeBuilder& code, IntrinsicId id) {
  code.emitIntrinsic(static_cast<uint16_t>(id), *intrinsicArgumentCountFromId(static_cast<uint16_t>(id)));
}
} // namespace

// spec: INTRINSIC-002(6), VM-VER-009(3), VM-CONF-005(2)
TEST_CASE("an ordinary module may call each intrinsic and every declared register is checked") {
  int checked = 0;
  for (uint16_t id = 1; id <= kLastIntrinsicId; ++id) {
    const char* kinds = intrinsicRegisterSignature(id);
    if (!kinds) {
      // Only a retired, internal or opcode-only identity, or @promote, states no kinds here.
      CHECK((id < firstOpened || id > lastOpened || isRetiredIntrinsicId(id)));
      continue;
    }
    ++checked;
    CAPTURE(intrinsicName(id));
    const std::string_view signature = kinds;
    const auto arity = *intrinsicArgumentCountFromId(id);
    REQUIRE(signature.size() == std::size_t{arity} + 1);
    if (id >= firstOpened && id <= lastOpened) CHECK_FALSE(intrinsicFixedGrant(id));
    BytecodeBuilder code;
    code.emitIntrinsic(id, arity);
    code.emitRet(arity + 1);
    auto function = test::buildFunction("caller", arity + 2, 0, code);
    for (const auto letter : signature)
      function.regTypes.push_back(kindOf(letter));
    function.regTypes.push_back(VmValueType::I32);
    function.regRoles.assign(function.regTypes.size(), RmodValueSlotRole::Ordinary);
    auto module = app(function);
    std::string error;
    REQUIRE_MESSAGE(verify(module, &error), error);

    auto& frame = module.functions.front();
    for (std::size_t reg = 0; reg < signature.size(); ++reg) {
      if (signature[reg] == '-' || signature[reg] == '*') continue;
      CAPTURE(reg);
      const auto kind = frame.regTypes[reg];
      frame.regTypes[reg] = kind == VmValueType::Cap ? VmValueType::TypeId : VmValueType::Cap;
      CHECK_FALSE(verify(module, &error));
      CHECK_MESSAGE(error.find(intrinsicName(id)) != std::string::npos, error);
      // A scalar register is never a reference, nor a reference register a scalar.
      frame.regTypes[reg] = isRefValueType(kind) ? VmValueType::I32 : VmValueType::Handle;
      CHECK_FALSE(verify(module, &error));
      if (isRefValueType(kind)) {
        frame.regTypes[reg] = VmValueType::Handle;
        CHECK_MESSAGE(verify(module, &error), error);
      }
      frame.regTypes[reg] = VmValueType::Handle;
      frame.regRoles[reg] = RmodValueSlotRole::Transport;
      CHECK_MESSAGE(verify(module, &error), error);
      frame.regRoles[reg] = RmodValueSlotRole::GenericAbi;
      CHECK_FALSE(verify(module, &error));
      frame.regTypes[reg] = kind;
      frame.regRoles[reg] = RmodValueSlotRole::Ordinary;
    }
  }
  CHECK(checked > lastOpened - firstOpened + 1);
}

// spec: INTRINSIC-009(1)
TEST_CASE("the retired request intrinsics are refused by name") {
  for (const auto& [id, arity, name] : {std::tuple{199, 0, "RequestsInbox"},
                                        std::tuple{200, 1, "RequestsRequireReply"}}) {
    BytecodeBuilder code;
    code.emitIntrinsic(static_cast<uint16_t>(id), static_cast<uint16_t>(arity));
    code.emitRet(0);
    auto function = test::buildFunction("caller", 2, 0, code);
    function.regTypes = {VmValueType::Cap, VmValueType::Cap};
    std::string error;
    CHECK_FALSE(verify(app(function), &error));
    CHECK_MESSAGE(error.find(std::string("retired intrinsic ") + name) != std::string::npos, error);
  }
}

// spec: INTRINSIC-008(1), VM-VER-021(2)
TEST_CASE("an ordinary module may contain PROVIDER_CREATE but not call its intrinsic identity") {
  BytecodeBuilder code;
  code.emitRet(2);
  auto function = test::buildFunction("caller", 3, 0, code);
  function.code.insert(function.code.begin(), {static_cast<uint8_t>(Op::PROVIDER_CREATE), 0, 0, 1, 0, 2, 0});
  function.regTypes = {VmValueType::Object, VmValueType::Array, VmValueType::I32};
  auto module = app(function);
  std::string error;
  REQUIRE_MESSAGE(verify(module, &error), error);
  for (auto& kind : module.functions.front().regTypes) {
    const auto valid = kind;
    kind = VmValueType::F64;
    CHECK_FALSE(verify(module, &error));
    kind = valid;
  }

  BytecodeBuilder direct;
  direct.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ProviderCreate), 2);
  direct.emitRet(2);
  function = test::buildFunction("caller", 3, 0, direct);
  function.regTypes = {VmValueType::Object, VmValueType::Array, VmValueType::I32};
  CHECK_FALSE(verify(app(function), &error));
  CHECK_MESSAGE(error.find("must use PROVIDER_CREATE") != std::string::npos, error);
}

// spec: INTRINSIC-002(6)
TEST_CASE("each intrinsic refuses forged and wrong-kind operands when it runs") {
  // A handle to no slot, a string where another kind is needed, and null.
  enum class Wrong { Forged, Kind, Null };
  for (uint16_t id = firstOpened; id <= lastOpened; ++id) {
    if (isRetiredIntrinsicId(id)) continue;
    CAPTURE(intrinsicName(id));
    const std::string_view signature = intrinsicRegisterSignature(id);
    if (signature.substr(1).find_first_of("oasct") == std::string_view::npos) continue;
    for (const auto wrong : {Wrong::Forged, Wrong::Kind, Wrong::Null}) {
      CAPTURE(static_cast<int>(wrong));
      BytecodeBuilder code;
      for (uint16_t reg = 1; reg < signature.size(); ++reg) {
        switch (signature[reg]) {
          case 'i': case 'b': code.emitI32Const(reg, 1); break;
          case 'd': f64(code, reg, 1); break;
          case 's':
            if (wrong == Wrong::Kind) {
              code.emitI32Const(reg, 5);  // the object tag
              break;
            }
            [[fallthrough]];
          default:
            if (wrong == Wrong::Kind) code.emitStringConst(reg, 1);
            else code.emitI32Const(reg, wrong == Wrong::Null ? 0 : 0x3fffffe0 + (signature[reg] == 'o' ? 1 : signature[reg] == 's' ? 2 : 3));
        }
      }
      code.emitIntrinsic(id, static_cast<uint16_t>(signature.size() - 1));
      code.emitRet(0);
      const auto result = runApp(test::buildFunction("forger", static_cast<uint16_t>(signature.size()), 0, code));
      CHECK(result.trapped);
      const bool refused = result.code == TrapCode::InvalidHandle || result.code == TrapCode::NullDeref ||
          result.code == TrapCode::TypeMismatch || result.code == TrapCode::InvalidArray ||
          result.code == TrapCode::InvalidString || result.code == TrapCode::InvalidCapability;
      CHECK_MESSAGE(refused, result.trapMsg);
    }
  }
}

// spec: INTRINSIC-012(4)
TEST_CASE("regex_match checks the start and the mode an ordinary module gives it") {
  const auto match = [](uint32_t text, int32_t start, int32_t mode) {
    BytecodeBuilder code;
    code.emitStringConst(1, 1);  // the pattern "text"
    code.emitStringConst(2, 3);
    code.emitStringConst(3, text);
    code.emitI32Const(4, start);
    code.emitI32Const(5, mode);
    call(code, IntrinsicId::RegexMatch);
    code.emitI32Const(1, 0);
    code.emitI32Ne(0, 0, 1);
    code.emitRet(0);
    auto function = test::buildFunction("matcher", 6, 0, code);
    std::vector<ModuleImage> images{app(std::move(function))};
    images[0].stringPool.emplace_back("");
    LoadedProgram program;
    REQUIRE(loadProgram(images, program, nullptr));
    program.f64TypeId = 1;
    program.typeIsRef.resize(2);
    return exec(program, FuncRef{0, 0});
  };
  CHECK(match(1, 0, 0).value == 1);
  CHECK(match(1, 4, 0).value == 0);
  for (const auto start : {-1, 5, INT32_MIN, INT32_MAX}) {
    CAPTURE(start);
    CHECK(match(1, start, 0).code == TrapCode::InvalidString);
  }
  CHECK(match(2, 1, 0).code == TrapCode::InvalidString);  // inside é
  for (const auto mode : {-1, 5}) {
    CAPTURE(mode);
    CHECK(match(1, 0, mode).code == TrapCode::TypeMismatch);
  }
}

// spec: INTRINSIC-012(4), INTRINSIC-004(5)
TEST_CASE("regex_match charges the text before its start") {
  const std::string text(4096, 'a');
  const auto compiled = regex::compile("b", "");
  REQUIRE(compiled.program);
  metering::Meter meter;
  const metering::Meter::Scope scope(&meter);
  regex::match(*compiled.program, text, static_cast<int32_t>(text.size()), regex::Mode::First,
               std::make_shared<AllocationBudget>(BudgetLimits{}));
  CHECK(meter.used() >= text.size());
}

// spec: INTRINSIC-013(1), INTRINSIC-013(4)
TEST_CASE("an ordinary module makes, writes and reads a byte view") {
  const auto readAt = [](double index) {
    BytecodeBuilder code;
    f64(code, 1, 4);
    code.emitI32Const(2, static_cast<int32_t>(byte_views::Kind::Uint8));
    call(code, IntrinsicId::ByteStorageNew);
    code.emitMov(6, 0);
    code.emitMov(1, 6);
    f64(code, 2, 3);
    f64(code, 3, 42);
    code.emitI32Const(4, 0);
    code.emitI32Const(5, 0);
    call(code, IntrinsicId::ByteStorageWriteNumber);
    code.emitMov(1, 6);
    f64(code, 2, index);
    code.emitI32Const(3, 0);
    call(code, IntrinsicId::ByteStorageReadNumber);
    f64(code, 1, 42);
    code.emitTernary(Op::F64_EQ, 0, 0, 1);
    code.emitRet(0);
    auto function = test::buildFunction("bytes", 7, 0, code);
    return runApp(std::move(function));
  };
  const auto inside = readAt(3);
  REQUIRE_MESSAGE(!inside.trapped, inside.trapMsg);
  CHECK(inside.value == 1);
  CHECK(readAt(4).code == TrapCode::InvalidArray);
}

// spec: INTRINSIC-008(5)
TEST_CASE("weak references validate both their target and their receiver") {
  for (const auto op : {IntrinsicId::WeakRefNew, IntrinsicId::WeakRefDeref}) {
    BytecodeBuilder code;
    call(code, IntrinsicId::WeakTableNew);
    code.emitMov(1, 0);
    call(code, op);
    code.emitRet(0);
    CHECK(runApp(test::buildFunction("weak", 3, 0, code)).code == TrapCode::InvalidHandle);
  }
  BytecodeBuilder code;
  f64(code, 1, 1);
  code.emitI32Const(2, 0);
  call(code, IntrinsicId::ByteStorageNew);
  code.emitMov(3, 0);
  code.emitMov(1, 0);
  call(code, IntrinsicId::WeakRefNew);
  code.emitMov(1, 0);
  call(code, IntrinsicId::WeakRefDeref);
  code.emitTernary(Op::I32_EQ, 0, 0, 3);
  code.emitRet(0);
  const auto result = runApp(test::buildFunction("weak", 4, 0, code));
  REQUIRE_MESSAGE(!result.trapped, result.trapMsg);
  CHECK(result.value == 1);
}

// spec: INTRINSIC-008(4)
TEST_CASE("an ordinary module stores and finds a weak table entry") {
  BytecodeBuilder code;
  call(code, IntrinsicId::WeakTableNew);
  code.emitMov(4, 0);
  f64(code, 1, 1);
  code.emitI32Const(2, 0);
  call(code, IntrinsicId::ByteStorageNew);
  code.emitMov(5, 0);
  code.emitMov(1, 4);
  code.emitMov(2, 5);
  code.emitStringConst(3, 1);
  call(code, IntrinsicId::WeakTableSet);
  code.emitMov(1, 4);
  code.emitMov(2, 5);
  call(code, IntrinsicId::WeakTableHas);
  code.emitRet(0);
  const auto result = runApp(test::buildFunction("weak", 6, 0, code));
  REQUIRE_MESSAGE(!result.trapped, result.trapMsg);
  CHECK(result.value == 1);
}

// A hashed collection probes by its keys' hashes, so a hash that named a heap
// slot would make a program's work depend on when the heap collects.
// spec: OPCODE-006(1), INTRINSIC-CORE-009(4)
TEST_CASE("hashing by identity charges the same units and gives the same hash at every allocation threshold") {
  const auto run = [](uint32_t threshold) {
    BytecodeBuilder code;
    f64(code, 1, 1);
    code.emitI32Const(2, 0);
    for (int i = 0; i < 40; ++i) call(code, IntrinsicId::ByteStorageNew); // Each drops the one before.
    code.emitMov(5, 0);
    code.emitI32Const(1, 1); // The first byte view type, which compares by identity.
    code.emitMov(2, 5);
    call(code, IntrinsicId::HashBuiltin);
    // Work that depends on the hash, as a probe sequence does.
    code.emitMov(6, 0);
    code.emitI32Const(7, 63);
    code.emitI32And(6, 6, 7);
    code.emitI32Const(7, -1);
    const auto again = code.newLabel(), done = code.newLabel();
    code.bind(again);
    code.emitBrFalse(6, done);
    code.emitI32Add(6, 6, 7);
    code.emitBr(again);
    code.bind(done);
    code.emitRet(0);
    code.patchLabels();
    return chargeApp(test::buildFunction("hash", 8, 0, code), threshold);
  };
  const auto expected = run(4096);
  CHECK((expected.first & 63) != 0);
  for (const auto threshold : {1u, 3u, 17u}) {
    CAPTURE(threshold);
    CHECK(run(threshold) == expected);
  }
}

// spec: OPCODE-006(1), INTRINSIC-007(4)
TEST_CASE("a weak table lookup charges the same units whether or not dead keys were collected") {
  const auto run = [](uint32_t threshold) {
    BytecodeBuilder code;
    call(code, IntrinsicId::WeakTableNew);
    code.emitMov(4, 0);
    for (int i = 0; i < 40; ++i) {
      f64(code, 1, 1);
      code.emitI32Const(2, 0);
      call(code, IntrinsicId::ByteStorageNew);
      code.emitMov(5, 0);
      code.emitMov(1, 4);
      code.emitMov(2, 5);
      code.emitI32Const(3, 0);
      call(code, IntrinsicId::WeakTableSet);
    }
    code.emitMov(1, 4);
    code.emitMov(2, 5);
    call(code, IntrinsicId::WeakTableDelete);
    call(code, IntrinsicId::WeakTableHas);
    code.emitRet(0);
    return chargeApp(test::buildFunction("weak", 6, 0, code), threshold);
  };
  const auto expected = run(4096);
  CHECK(expected.first == 0);
  for (const auto threshold : {1u, 3u, 17u}) {
    CAPTURE(threshold);
    CHECK(run(threshold) == expected);
  }
}

// spec: INTRINSIC-011(1), INTRINSIC-011(2)
TEST_CASE("an ordinary module multiplies bigints and is refused an unknown operation") {
  const auto product = [](int32_t operation) {
    BytecodeBuilder code;
    f64(code, 1, 6);
    call(code, IntrinsicId::BigIntFromF64);
    code.emitMov(1, 0);
    code.emitMov(2, 0);
    code.emitI32Const(3, operation);
    call(code, IntrinsicId::BigIntBinary);
    code.emitMov(1, 0);
    f64(code, 2, 36);
    call(code, IntrinsicId::BigIntCompareNumber);
    code.emitRet(0);
    return runApp(test::buildFunction("bigint", 4, 0, code));
  };
  const auto result = product(static_cast<int32_t>(bigint::Binary::Multiply));
  REQUIRE_MESSAGE(!result.trapped, result.trapMsg);
  CHECK(result.value == 0);
  CHECK(product(-1).code == TrapCode::InvalidCallArgs);
  CHECK(product(99).code == TrapCode::InvalidCallArgs);
}
