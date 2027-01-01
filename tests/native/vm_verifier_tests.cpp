#include <doctest.h>

#include <string>
#include <vector>
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {

// spec: VM-VER-015(1). Explaining a decision must never change it.
TEST_CASE("recording producer checks preserves the verdict and the refusal") {
  BytecodeBuilder code;
  code.emitI32Const(0, 42);
  code.emitRet(0);
  auto fn = test::buildFunction("observed", 1, 0, code);
  for (auto type : {VmValueType::I32, VmValueType::String}) {
    fn.regTypes = {type};
    const auto module = test::buildModule({fn}, 0);
    VerificationNotes notes;
    std::string normal;
    std::string observed;
    const bool result = verifyFunction(module, fn, &normal);
    CHECK(explainFunction(module, fn, &observed, notes) == result);
    CHECK(normal == observed);
    CHECK(result == (type == VmValueType::I32));
    CHECK(notes.accepted.size() == (result ? 2u : 0u));
  }
}

namespace {
ModuleImage capabilityTransportWitness(int producer) {
  BytecodeBuilder code;
  if (producer == 0) {
    code.emitI32Const(2, 4096);
    code.emitMov(3, 2);
  } else if (producer == 1) {
    code.emitI32Const(3, 4096);
  } else {
    // A declared capability argument supplies genuine provenance.
    code.emitLdLocal(2, 0);
    code.emitMov(3, 2);
  }
  code.emitMov(1, 3);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::MailboxClose), 1);
  code.emitRet(0);
  auto fn = test::buildFunction("capability_transport", 4, producer == 2 ? 1 : 0,
      code, producer == 2 ? 1 : 0);
  fn.regTypes = {VmValueType::I32, VmValueType::Cap,
      producer == 2 ? VmValueType::Cap : VmValueType::I32, VmValueType::Handle};
  fn.regRoles = {RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary,
      RmodValueSlotRole::Ordinary, RmodValueSlotRole::Transport};
  if (producer == 2) fn.localTypes = {VmValueType::Cap};
  return test::buildModule({fn}, 0);
}

void checkCapabilityWitness(int producer, bool expected) {
  std::vector<ModuleImage> images{capabilityTransportWitness(producer)};
  LoadedProgram program;
  std::string error;
  const bool loaded = loadProgram(images, program, &error);
  const bool verified = loaded && verify(images[0], &error);
  INFO("loaded=" << loaded << " verified=" << verified << " error=" << error);
  CHECK(verified == expected);
}
} // namespace

// Within one isolate admitted bytecode is trusted with the isolate's whole
// authority table; slot kinds are not a provenance proof.
// spec: VM-CAP-002(4), VM-VAL-006(3), VM-PORT-001(3)
TEST_CASE("scalar bits moved through Transport into a capability slot verify inside the isolate trust boundary") {
  checkCapabilityWitness(0, true);
}

// spec: VM-CAP-002(4), VM-VAL-006(3)
TEST_CASE("a scalar produced in a Transport slot and used as a capability verifies inside the isolate trust boundary") {
  checkCapabilityWitness(1, true);
}

// spec: VM-VAL-006(3)
TEST_CASE("a genuine Cap Transport Cap round trip is accepted") {
  checkCapabilityWitness(2, true);
}

// spec: VM-VER-008(1)
TEST_CASE("direct and imported calls reserve a return slot beyond the full argument window") {
  for (bool imported : {false, true}) {
    for (uint16_t registers : {uint16_t{2}, uint16_t{3}}) {
      BytecodeBuilder code;
      if (imported) code.emitCallImportWindow(0); else code.emitCall(1);
      code.emitRet(0);
      auto caller = test::buildFunction("caller", registers, 0, code);
      BytecodeBuilder targetCode;
      targetCode.emitRet(0);
      auto target = test::buildFunction("target", 1, 2, targetCode, 2);
      auto module = test::buildModule({caller, target}, 0);
      module.imports.resize(1);
      module.funcSigs.resize(1);
      module.funcSigs[0].argCount = 2;
      std::string error;
      CHECK(verifyFunction(module, caller, &error) == (registers == 3));
      if (!imported && registers == 3) {
        module.functions[1].localCount = 1;
        CHECK_FALSE(verifyFunction(module, caller, &error));
        CHECK(error.find("callee locals") != std::string::npos);
      }
    }
  }
}

// spec: VM-VER-001(1)
TEST_CASE("numeric conversions report the destination before the source") {
  BytecodeBuilder code;
  code.emitUnary(Op::F64_TO_I32, 0, 1);
  code.emitRet(0);
  auto function = test::buildFunction("conversion", 2, 0, code);
  function.regTypes = {VmValueType::Bool, VmValueType::Bool};
  ModuleImage module;
  std::string error;
  CHECK_FALSE(verifyFunction(module, function, &error));
  CHECK(error.find("reg r0") != std::string::npos);
  function.regTypes = {VmValueType::I32, VmValueType::F64};
  CHECK(verifyFunction(module, function, &error));
}

// spec: VM-VER-001(1), VM-VER-001(2), VM-VER-001(3), VM-VER-002(1)
TEST_CASE("verification stops at the first function and rejects partial metadata before decoding") {
  for (int table = 0; table != 4; ++table) {
    VmFunction first;
    first.name = "first_invalid";
    first.regCount = 2;
    first.localCount = 2;
    first.code = {255};
    if (table == 0) first.regTypes = {VmValueType::I32};
    if (table == 1) first.localTypes = {VmValueType::I32};
    if (table == 2) first.regRoles.resize(1);
    if (table == 3) first.localRoles.resize(1);
    auto second = first;
    second.name = "second_invalid";
    ModuleImage module;
    module.functions = {first, second};
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("first_invalid") != std::string::npos);
    CHECK(error.find("second_invalid") == std::string::npos);
    CHECK(error.find("0000") != std::string::npos);
    CHECK(error.find("table") != std::string::npos);
    CHECK(error.find("opcode") == std::string::npos);
  }
  for (const auto& bytes : {std::vector<uint8_t>{255},
                           std::vector<uint8_t>{static_cast<uint8_t>(Op::I32_CONST), 0}}) {
    VmFunction fn;
    fn.code = bytes;
    ModuleImage module;
    std::string error;
    CHECK_FALSE(verifyFunction(module, fn, &error));
    CHECK(error.find("<anon>") != std::string::npos);
    CHECK(error.find("0000") != std::string::npos);
  }
}

// spec: VM-VER-002(2), VM-VER-012(6)
TEST_CASE("absent register types skip kind checks and integer operations accept u8 and f32 bits") {
  BytecodeBuilder code;
  code.emitI32Add(0, 1, 2);
  code.emitRet(0);
  auto fn = test::buildFunction("metadata", 3, 0, code);
  ModuleImage module;
  std::string error;
  fn.regTypes.clear();
  CHECK(verifyFunction(module, fn, &error));
  fn.regTypes.assign(3, VmValueType::U8);
  CHECK(verifyFunction(module, fn, &error));
  fn.regTypes.assign(3, VmValueType::F32);
  CHECK(verifyFunction(module, fn, &error));
  fn.regTypes.assign(3, static_cast<VmValueType>(8));
  CHECK_FALSE(verifyFunction(module, fn, &error));
}

// spec: VM-VER-003(2)
TEST_CASE("try regions validate numeric ranges and handler slices without instruction alignment") {
  BytecodeBuilder code;
  code.emitI32Const(0, 1);
  code.emitRet(0);
  const auto original = test::buildFunction("try_bounds", 1, 0, code);
  ModuleImage module;
  for (int variant = 0; variant != 5; ++variant) {
    auto fn = original;
    fn.handlers.push_back({VmFunction::HandlerKind::Catch, 7, 0});
    fn.tryRegions.push_back({1, 2, 0, 1});
    if (variant == 1) fn.tryRegions[0].endPc = 1;
    if (variant == 2) fn.tryRegions[0].endPc = 100;
    if (variant == 3) fn.tryRegions[0].handlerStart = 1;
    if (variant == 4) fn.tryRegions[0].handlerCount = 2;
    std::string error;
    CHECK(verifyFunction(module, fn, &error) == (variant == 0));
  }
}

// spec: VM-VER-008(2), VM-VER-008(4)
TEST_CASE("closure call verification bounds its window without resolving parameter types") {
  for (uint16_t width = 0; width != 5; ++width) {  // the closure and its arguments, from r1
    for (const bool named : {true, false}) {
      BytecodeBuilder code;
      code.emitCallClosureWindow();
      code.emitRet(0);
      auto fn = test::buildFunction("closure_window", 4, 0, code);
      fn.regTypes = {VmValueType::I32, VmValueType::String, VmValueType::F64, VmValueType::Cap};
      // The reader records each site's pc from its Closure evidence; the
      // loader resolves its types after verification.
      if (named)
        fn.closureSites = {VmFunction::ClosureSite{0, 0, {}, {}, width}};
      ModuleImage module;
      std::string error;
      CHECK(verifyFunction(module, fn, &error) == (named && width > 0 && width < 4));
      if (!named)
        CHECK(error.find("closure window has no resolved site") != std::string::npos);
    }
  }
}

// spec: VM-VER-009(2), INTRINSIC-006(2)
TEST_CASE("isolate spawn has a fixed four handle register window") {
  for (int variant = 0; variant != 6; ++variant) {
    VmFunction fn;
    fn.name = "spawn_window";
    fn.regCount = variant == 5 ? 3 : 4;
    fn.regTypes.assign(fn.regCount, VmValueType::Handle);
    fn.code = {static_cast<uint8_t>(Op::ISOLATE_SPAWN)};
    if (variant < 4) fn.regTypes[variant] = VmValueType::I32;
    ModuleImage module;
    std::string error;
    CHECK(verifyFunction(module, fn, &error) == (variant == 4));
  }
}

// spec: VM-VER-010(3)
TEST_CASE("verification decodes an unwind opcode without enforcing dynamic nesting") {
  VmFunction fn;
  fn.name = "unbalanced";
  fn.code = {static_cast<uint8_t>(Op::END_FINALLY)};
  ModuleImage module;
  std::string error;
  CHECK(verifyFunction(module, fn, &error));
}

// spec: VM-VER-011(1), VM-VAL-006(3)
TEST_CASE("capability registers cannot be constants arithmetic equality or branch conditions") {
  for (int operation = 0; operation != 4; ++operation) {
    BytecodeBuilder code;
    const auto finish = code.newLabel();
    if (operation == 0) code.emitI32Const(0, 1);
    if (operation == 1) code.emitI32Add(0, 1, 2);
    if (operation == 2) code.emitI32Eq(0, 1, 2);
    if (operation == 3) code.emitBrTrue(1, finish);
    code.bind(finish);
    code.emitRet(0);
    auto fn = test::buildFunction("capability_bits", 3, 0, code);
    fn.regTypes.assign(3, VmValueType::Cap);
    ModuleImage module;
    std::string error;
    CHECK_FALSE(verifyFunction(module, fn, &error));
  }
}

// spec: VM-VER-011(2), VM-PORT-001(3)
TEST_CASE("capability moves need matching kinds or explicit generic or transport provenance") {
  for (const auto role : {RmodValueSlotRole::Ordinary, RmodValueSlotRole::GenericAbi,
                          RmodValueSlotRole::Transport}) {
    for (const bool incoming : {false, true}) {
      for (int operation = 0; operation != 3; ++operation) {
        BytecodeBuilder code;
        if (operation == 0) code.emitMov(0, 1);
        if (operation == 1) code.emitLdLocal(0, 0);
        if (operation == 2) code.emitStLocal(0, 0);
        code.emitRet(0);
        auto fn = test::buildFunction("cap_move", 2, 1, code);
        const auto first = incoming ? VmValueType::Cap : VmValueType::Handle;
        const auto second = incoming ? VmValueType::Handle : VmValueType::Cap;
        fn.regTypes = {first, second};
        fn.localTypes = {second};
        fn.regRoles = {incoming ? RmodValueSlotRole::Ordinary : role,
                       incoming ? role : RmodValueSlotRole::Ordinary};
        fn.localRoles = {incoming ? role : RmodValueSlotRole::Ordinary};
        ModuleImage module;
        std::string error;
        CHECK(verifyFunction(module, fn, &error) == (role != RmodValueSlotRole::Ordinary));
        fn.regTypes.assign(2, VmValueType::Cap);
        fn.localTypes.assign(1, VmValueType::Cap);
        CHECK(verifyFunction(module, fn, &error));
      }
    }
  }
}

// spec: VM-VER-012(3)
TEST_CASE("wide arithmetic and comparisons require the exact numeric register kinds") {
  for (const auto op : {Op::F64_ADD, Op::F64_DIV, Op::F64_EQ, Op::F64_LT}) {
    const bool comparison = op == Op::F64_EQ || op == Op::F64_LT;
    BytecodeBuilder code;
    code.emitTernary(op, 0, 1, 2);
    code.emitRet(0);
    auto fn = test::buildFunction("wide_types", 3, 0, code);
    fn.regTypes.assign(3, VmValueType::F64);
    if (comparison) fn.regTypes[0] = VmValueType::Bool;
    ModuleImage module;
    std::string error;
    CHECK(verifyFunction(module, fn, &error));
    for (size_t index = 0; index != 3; ++index) {
      auto invalid = fn;
      invalid.regTypes[index] = VmValueType::String;
      CHECK_FALSE(verifyFunction(module, invalid, &error));
    }
  }
}

// spec: INTRINSIC-002(4)
TEST_CASE("every retired iterator intrinsic is rejected regardless of its former arity") {
  for (uint16_t id = 15; id <= 19; ++id) {
    for (uint16_t arity = 0; arity <= 2; ++arity) {
      BytecodeBuilder code;
      code.emitIntrinsic(id, arity);
      code.emitRet(0);
      auto fn = test::buildFunction("retired_iterator", 3, 0, code);
      ModuleImage module;
      std::string error;
      CHECK_FALSE(verifyFunction(module, fn, &error));
      CHECK(error.find("intrinsic") != std::string::npos);
    }
  }
}

TEST_CASE("VM verifier accepts simple function") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 123);
  builder.emitRet(0);
  auto fn = test::buildFunction("main", 1, 0, builder);

  ModuleImage module;
  module.stringPool.emplace_back("test");
  module.moduleNameSid = 0;
  module.functions.push_back(fn);

  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());
}

// spec: VM-CONF-005(1)
TEST_CASE("VM verifier rejects invalid reg") {
  BytecodeBuilder builder;
  builder.emitI32Const(1, 0);
  builder.emitRet(1);
  auto fn = test::buildFunction("bad_reg", 1, 0, builder);

  ModuleImage module;
  module.stringPool.emplace_back("test");
  module.moduleNameSid = 0;
  module.functions.push_back(fn);

  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("invalid reg") != std::string::npos);
}

// spec: VM-VER-010(1), VM-CONF-005(1)
TEST_CASE("VM verifier rejects invalid branch target") {
  BytecodeBuilder builder;
  const auto label = builder.newLabel();
  builder.bind(label);
  builder.emitBr(label);
  auto fn = test::buildFunction("bad_branch", 0, 0, builder);
  if (fn.code.size() >= 5) {
    fn.code[1] = 0xff;
    fn.code[2] = 0xff;
    fn.code[3] = 0xff;
    fn.code[4] = 0x7f;
  }

  ModuleImage module;
  module.stringPool.emplace_back("test");
  module.moduleNameSid = 0;
  module.functions.push_back(fn);

  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("invalid branch") != std::string::npos);
}

// spec: VM-VER-010(4)
TEST_CASE("VM verifier rejects a branch, a resume target or a handler inside an instruction") {
  // br L; i64_const r0, <eight bytes>; ret r0. The eight bytes spell `ret r7`,
  // which the verifier refuses where it can see it (the function has one
  // register). A target inside the constant would run those bytes as code
  // that no check ever saw: found by the mutation fuzzer, whose mutants ran
  // into InvalidOpcode and BadBranch traps in verified functions.
  const auto build = [](Op transfer, int32_t offset) {
    BytecodeBuilder builder;
    const auto next = builder.newLabel();
    if (transfer == Op::ENTER_FINALLY)
      builder.emitEnterFinally(next);
    else
      builder.emitBr(next);
    builder.bind(next);
    builder.emitF64ConstBits(0, (uint64_t{7} << 8) | static_cast<uint64_t>(Op::RET));
    builder.emitRet(0);
    auto fn = test::buildFunction("hidden", 1, 0, builder);
    REQUIRE(fn.code.size() == 5 + 11 + 3);
    for (int byte = 0; byte < 4; ++byte)
      fn.code[1 + byte] = static_cast<uint8_t>(static_cast<uint32_t>(offset) >> (8 * byte));
    return fn;
  };
  const auto verifies = [](const VmFunction& fn, std::string& error) {
    ModuleImage module;
    module.stringPool.emplace_back("test");
    module.moduleNameSid = 0;
    module.functions.push_back(fn);
    return verify(module, &error);
  };
  std::string error;
  // To the next instruction, and over it to the return: instruction starts.
  for (const auto transfer : {Op::BR, Op::ENTER_FINALLY}) {
    CHECK(verifies(build(transfer, 0), error));
    CHECK(verifies(build(transfer, 11), error));
  }
  // Into the constant's register operand, and onto the bytes that spell `ret r7`.
  for (const int32_t inside : {1, 3, 10}) {
    CHECK_FALSE(verifies(build(Op::BR, inside), error));
    CHECK(error.find("branch target is inside an instruction") != std::string::npos);
    CHECK_FALSE(verifies(build(Op::ENTER_FINALLY, inside), error));
    CHECK(error.find("resume target is inside an instruction") != std::string::npos);
  }
  // A handler is entered by the unwinder, so it starts an instruction too.
  for (const uint32_t handlerPc : {uint32_t{5}, uint32_t{16}, uint32_t{8}}) {
    auto fn = build(Op::BR, 0);
    fn.handlers.push_back(VmFunction::VmHandler{});
    fn.handlers.back().kind = VmFunction::HandlerKind::Catch;
    fn.handlers.back().handlerPc = handlerPc;
    const bool expected = handlerPc != 8;
    CHECK(verifies(fn, error) == expected);
    if (!expected)
      CHECK(error.find("handler pc is inside an instruction") != std::string::npos);
  }
}

// spec: VM-CONF-005(1)
TEST_CASE("VM verifier rejects invalid string constant id") {
  BytecodeBuilder builder;
  builder.emitStringConst(0, 42);
  builder.emitRet(0);
  auto fn = test::buildFunction("bad_string", 1, 0, builder);

  ModuleImage module;
  module.stringPool.emplace_back("test");
  module.moduleNameSid = 0;
  module.functions.push_back(fn);

  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("invalid string") != std::string::npos);
}

// spec: VM-CONF-005(1)
TEST_CASE("VM verifier rejects invalid call target") {
  BytecodeBuilder builder;
  builder.emitCall(2);
  builder.emitRet(0);
  auto fn = test::buildFunction("bad_call", 1, 0, builder);

  ModuleImage module;
  module.stringPool.emplace_back("test");
  module.moduleNameSid = 0;
  module.functions.push_back(fn);

  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("invalid function") != std::string::npos);
}

// spec: VM-VER-007(1)
TEST_CASE("VM verifier accepts new_obj of a class") {
  BytecodeBuilder builder;
  builder.emitNewObj(1, 1);
  builder.emitRet(1);
  auto fn = test::buildFunction("new_ok", 2, 0, builder);
  fn.regTypes = {VmValueType::TypeId, VmValueType::Object};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());
}

// spec: VM-VER-007(1)
TEST_CASE("VM verifier rejects new_obj into a register that holds no object") {
  for (const auto kind : {VmValueType::I32, VmValueType::F64, VmValueType::TypeId, VmValueType::String}) {
    BytecodeBuilder builder;
    builder.emitNewObj(1, 1);
    builder.emitRet(0);
    auto fn = test::buildFunction("new_bad_destination", 2, 0, builder);
    fn.regTypes = {VmValueType::I32, kind};

    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("new_obj") != std::string::npos);
  }
}

// spec: VM-VER-006(1), VM-CONF-005(1)
TEST_CASE("VM verifier rejects typeid reg used in i32 op") {
  BytecodeBuilder builder;
  builder.emitConstTid(0, 1);
  builder.emitI32Const(1, 2);
  builder.emitI32Add(1, 0, 1);
  builder.emitRet(1);
  auto fn = test::buildFunction("tid_bad_i32", 2, 0, builder);
  fn.regTypes = {VmValueType::TypeId, VmValueType::I32};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("typeid") != std::string::npos);
}

// spec: VM-VER-009(1)
TEST_CASE("VM verifier accepts the fiber intrinsic call windows") {
  BytecodeBuilder builder;
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  builder.emitRet(0);
  auto fn = test::buildFunction("fiber_intrinsics", 2, 0, builder);
  // The calls share a window whose registers hold values of several kinds.
  fn.regTypes = {VmValueType::Handle, VmValueType::Handle};
  fn.regRoles = {RmodValueSlotRole::Transport, RmodValueSlotRole::Transport};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());

  // VM-VER-009(3): an ordinary register holds one kind, and @fiber_spawn answers an i32.
  module.functions.front().regRoles.clear();
  CHECK_FALSE(verify(module, &error));
  CHECK_MESSAGE(error.find("fiber_spawn expects i32 reg r0") != std::string::npos, error);
}

// spec: VM-VER-011(3), INTRINSIC-002(4), INTRINSIC-002(5)
TEST_CASE("VM verifier rejects calls to retired intrinsic identities") {
  size_t retired = 0;
  for (uint16_t id = 0; id < 512; ++id) {
    if (!isRetiredIntrinsicId(id))
      continue;
    ++retired;
    BytecodeBuilder builder;
    builder.emitIntrinsic(id, 1);
    builder.emitRet(0);
    auto fn = test::buildFunction("retired_intrinsic", 2, 0, builder);
    fn.regTypes = {VmValueType::I32, VmValueType::I32};
    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    const auto named = "retired intrinsic " + std::string(intrinsicName(id)) + " (" + std::to_string(id) +
                       "); recompile the module";
    CHECK_MESSAGE(error.find(named) != std::string::npos, error);
  }
  CHECK(retired > 56);
  // What only the Caldril language called: printing, its Result and its module constants.
  for (const auto id : {IntrinsicId::PrintI32, IntrinsicId::PrintString, IntrinsicId::FiberJoin,
                        IntrinsicId::OkTyped, IntrinsicId::Promote, IntrinsicId::ModuleConstantAcquire})
    CHECK(isRetiredIntrinsicId(static_cast<uint16_t>(id)));
}

// spec: VM-VER-011(3), INTRINSIC-002(5)
TEST_CASE("an intrinsic that is an instruction is refused by the names of both") {
  for (const auto& [id, opcode] : {std::pair{IntrinsicId::Cast, "CAST"}, std::pair{IntrinsicId::TypeTest, "TYPE_TEST"},
                                   std::pair{IntrinsicId::F64Remainder, "F64_REM"},
                                   std::pair{IntrinsicId::ProviderCreate, "PROVIDER_CREATE"},
                                   std::pair{IntrinsicId::IsolateSpawnGranted, "ISOLATE_SPAWN"}}) {
    BytecodeBuilder builder;
    builder.emitIntrinsic(static_cast<uint16_t>(id), *intrinsicArgumentCountFromId(static_cast<uint16_t>(id)));
    builder.emitRet(0);
    auto module = test::buildModule({test::buildFunction("called", 8, 0, builder)}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    const auto text = std::string(intrinsicName(static_cast<uint16_t>(id))) + " intrinsic must use " + opcode;
    CHECK_MESSAGE(error.find(text) != std::string::npos, error);
  }
}

// spec: VM-VER-011(3), INTRINSIC-002(5), VM-GC-003(3)
TEST_CASE("a module that asks for a collection is refused by the intrinsic's name") {
  BytecodeBuilder builder;
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::GcCollect), 0);
  builder.emitRet(0);
  auto module = test::buildModule({test::buildFunction("collects", 1, 0, builder)}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK_MESSAGE(error.find("retired intrinsic GcCollect (14); recompile the module") != std::string::npos, error);
}

// spec: VM-FIBER-009(2), INTRINSIC-002(5)
TEST_CASE("the retired direct clock read is refused at load and has no handler") {
  BytecodeBuilder builder;
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimeNowMilliseconds), 0);
  builder.emitRet(0);
  auto fn = test::buildFunction("clock", 2, 0, builder);
  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("retired intrinsic") != std::string::npos);
  // Run without verification, it reaches the dispatch, which has no case for
  // a retired identity.
  const auto result = exec(module.functions[0]);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidIntrinsic);
}

// spec: VM-VER-011(3), INTRINSIC-001(1)
TEST_CASE("VM verifier rejects identities reserved for another stream and not yet assigned") {
  for (uint16_t id = 1; id <= kLastIntrinsicId; ++id) {
    if (kIntrinsicArgumentCounts[id] != kUnassignedArity) continue;
    CHECK_FALSE(intrinsicArgumentCountFromId(id));
    BytecodeBuilder builder;
    builder.emitIntrinsic(id, 0);
    builder.emitRet(0);
    auto fn = test::buildFunction("unassigned_intrinsic", 2, 0, builder);
    fn.regTypes = {VmValueType::I32, VmValueType::I32};
    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("invalid intrinsic") != std::string::npos);
  }
  CHECK(*intrinsicArgumentCountFromId(static_cast<uint16_t>(IntrinsicId::StringCut)) == 3);
  CHECK(intrinsicArgumentCountFromId(static_cast<uint16_t>(IntrinsicId::FiberAwait)) == 1);
  CHECK_FALSE(intrinsicArgumentCountFromId(180));
  CHECK_FALSE(intrinsicArgumentCountFromId(194));
  CHECK(*intrinsicArgumentCountFromId(static_cast<uint16_t>(IntrinsicId::StringParseF64OrNan)) == 1);
}

// spec: VM-VER-009(1), VM-CONF-005(1)
TEST_CASE("VM verifier rejects malformed fiber intrinsic call windows") {
  auto verifyInvalid = [](IntrinsicId intrinsic, uint16_t argumentCount,
                          uint16_t registerCount) {
    BytecodeBuilder builder;
    builder.emitIntrinsic(static_cast<uint16_t>(intrinsic), argumentCount);
    builder.emitRet(0);
    auto fn = test::buildFunction(
        "bad_fiber_intrinsic", registerCount, 0, builder);
    fn.regTypes.resize(registerCount, VmValueType::Handle);

    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("invalid intrinsic args") != std::string::npos);
  };

  SUBCASE("spawn requires one argument") {
    verifyInvalid(IntrinsicId::FiberSpawn, 0, 2);
    verifyInvalid(IntrinsicId::FiberSpawn, 2, 3);
  }
  SUBCASE("yield requires no arguments") {
    verifyInvalid(IntrinsicId::FiberYield, 1, 2);
  }
  SUBCASE("join requires one argument") {
    verifyInvalid(IntrinsicId::FiberAwait, 0, 2);
    verifyInvalid(IntrinsicId::FiberAwait, 2, 3);
  }
  SUBCASE("argument windows include r0 plus r1") {
    verifyInvalid(IntrinsicId::FiberSpawn, 1, 1);
    verifyInvalid(IntrinsicId::FiberAwait, 1, 1);
  }
}

TEST_CASE("VM verifier refuses the retired constant even through a move") {
  BytecodeBuilder builder;
  builder.emitProviders(0, 0);
  builder.emitMov(1, 0);
  builder.emitRet(1);
  auto fn = test::buildFunction("token_ok", 2, 0, builder);
  fn.code[0] = 39;

  auto module = test::buildModule({fn}, 0);
  module.tokens.resize(1);

  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("opcode 39") != std::string::npos);
}

// spec: RMOD-SECTIONS-010(3)
TEST_CASE("VM verifier refuses a local provision token constant") {
  BytecodeBuilder builder;
  builder.emitProviders(0, 0);
  builder.emitRet(0);
  auto fn = test::buildFunction("provision_constant", 1, 0, builder);
  fn.code[0] = 39;
  auto module = test::buildModule({fn}, 0);
  module.rmodTokens.resize(1);
  module.rmodTokens[0].kind = RmodTokenKind::Provision;
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK_MESSAGE(error.find("opcode 39") !=
      std::string::npos, error);
}

// spec: VM-VER-021(1), RMOD-SECTIONS-011(2)
TEST_CASE("VM verifier only discovers providers for an in-range provision declaration") {
  BytecodeBuilder builder;
  builder.emitProviders(0, 0);  // PROVIDERS has the same operand layout.
  builder.emitRet(0);
  auto fn = test::buildFunction("providers", 1, 0, builder);
  fn.regTypes = {VmValueType::Array};
  auto module = test::buildModule({fn}, 0);
  auto& code = module.functions[0].code;
  code[0] = static_cast<uint8_t>(Op::PROVIDERS);
  module.rmodTokens.resize(1);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("requires a provision token") != std::string::npos);

  module.rmodTokens[0].kind = RmodTokenKind::Provision;
  CHECK(verify(module, &error));
  code[3] = 1;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("invalid token index") != std::string::npos);
}

// spec: VM-VER-006(1)
TEST_CASE("VM verifier rejects token used in i32 op") {
  BytecodeBuilder builder;
  builder.emitProviders(0, 0);
  builder.emitI32Const(1, 2);
  builder.emitI32Add(2, 0, 1);
  builder.emitRet(2);
  auto fn = test::buildFunction("token_bad_i32", 3, 0, builder);
  fn.code[0] = 39;

  auto module = test::buildModule({fn}, 0);
  module.tokens.resize(1);

  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("opcode 39") != std::string::npos);
}

// spec: VM-VER-006(2)
TEST_CASE("VM verifier accepts equality between matching type ids") {
  BytecodeBuilder builder;
  builder.emitI32Eq(0, 1, 2);
  builder.emitRet(0);
  auto fn = test::buildFunction("type_id_equality", 3, 0, builder);
  fn.regTypes = {VmValueType::I32, VmValueType::TypeId, VmValueType::TypeId};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());
}

// spec: VM-VER-006(2)
TEST_CASE("VM verifier rejects equality between a type id and an ordinary value") {
  BytecodeBuilder builder;
  builder.emitI32Eq(0, 1, 2);
  builder.emitRet(0);
  auto fn = test::buildFunction("mixed_type_id_equality", 3, 0, builder);
  fn.regTypes = {VmValueType::I32, VmValueType::TypeId, VmValueType::I32};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("type-id operand mismatch") != std::string::npos);
}

// spec: VM-VER-007(1)
TEST_CASE("VM verifier accepts make_iface with valid operands") {
  BytecodeBuilder builder;
  builder.emitMakeIface(0, 1, 2);  // rd, objReg, exactIfaceTypeReg
  builder.emitRet(0);

  auto fn = test::buildFunction("iface_ok", 3, 0, builder);
  fn.regTypes = {VmValueType::Object, VmValueType::Object, VmValueType::TypeId};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());
}

// spec: VM-VER-007(2)
TEST_CASE("VM verifier rejects make_iface with a non-typeid witness") {
  BytecodeBuilder builder;
  builder.emitMakeIface(0, 1, 2);
  builder.emitRet(0);

  auto fn = test::buildFunction("iface_bad_witness", 3, 0, builder);
  fn.regTypes = {VmValueType::Object, VmValueType::Object, VmValueType::I32};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("make_iface exact type expects typeid reg r2") != std::string::npos);
}

// spec: VM-VER-008(3)
TEST_CASE("VM verifier accepts call_iface with valid operands") {
  BytecodeBuilder builder;
  builder.emitCallIfaceWindow(1, 0, 0, 5);  // base, result, flags, ifaceMethodSlot
  builder.emitRet(0);

  auto fn = test::buildFunction("call_iface_ok", 3, 0, builder);
  fn.receiverSites = {{0, 7, 2}};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier rejects call_iface with zero argCount") {
  BytecodeBuilder builder;
  builder.emitCallIfaceWindow(1, 0, 0, 5);
  builder.emitRet(0);

  auto fn = test::buildFunction("call_iface_bad_args", 2, 0, builder);
  fn.receiverSites = {{0, 7, 0}};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("indirect call window exceeds the caller frame") != std::string::npos);
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier rejects a call_iface window outside the caller frame") {
  BytecodeBuilder builder;
  builder.emitCallIfaceWindow(1, 0, 0, 5);
  builder.emitRet(0);

  auto fn = test::buildFunction("call_iface_bad_window", 2, 0, builder);
  fn.receiverSites = {{0, 7, 2}};  // r1 and r2 of two registers

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("indirect call window exceeds the caller frame") != std::string::npos);
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier rejects call_iface with reserved flags") {
  for (const uint16_t flags : {uint16_t{2}, uint16_t{0x8001}}) {
    INFO(flags);
    BytecodeBuilder builder;
    builder.emitCallIfaceWindow(1, 0, flags, 5);  // a reserved flag bit
    builder.emitRet(0);

    auto fn = test::buildFunction("call_iface_bad_flags", 3, 0, builder);
    fn.receiverSites = {{0, 7, 2}};  // a site does not excuse a reserved bit

    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("flags must be 0 or 1") != std::string::npos);
  }
}

// spec: VM-VER-008(3), VM-EXEC-015(3)
TEST_CASE("VM verifier accepts a raw-receiver call_iface only with a resolved site") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 0);
  builder.emitCallIfaceWindow(1, 0, 1, 5);  // flags 1: a raw receiver
  builder.emitRet(0);
  auto fn = test::buildFunction("call_iface_raw", 3, 0, builder);
  constexpr uint32_t callPc = 7;  // after the 7-byte I32_CONST

  SUBCASE("with a site at the call's pc") {
    fn.receiverSites = {{callPc, 7, 2}};
    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK(verify(module, &error));
    CHECK(error.empty());
  }
  SUBCASE("with no site") {
    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("method window has no resolved site") != std::string::npos);
  }
  SUBCASE("with a site at another pc") {
    fn.receiverSites = {{0, 7, 2}};
    auto module = test::buildModule({fn}, 0);
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find("method window has no resolved site") != std::string::npos);
  }
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier accepts call_virt flags 1 only with a resolved generic virtual site") {
  // Flags 1 is a virtual generic call: an interface site does not stand for one.
  BytecodeBuilder builder;
  builder.emitCallVirtWindow(1, 0, 1, 3);
  builder.emitRet(0);
  auto fn = test::buildFunction("call_virt_flag_one", 3, 0, builder);
  fn.receiverSites = {{0, 7, 2}};
  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("generic call_virt has no resolved site") != std::string::npos);

  // The site the slot operand names, at this instruction.
  module.functions[0].genericVirtualCallSites = {{0, 3}};
  error.clear();
  CHECK(verify(module, &error));
  CHECK(error.empty());
  module.functions[0].genericVirtualCallSites = {{0, 4}};
  CHECK_FALSE(verify(module, &error));
}

// spec: VM-VER-008(3)
TEST_CASE("VM verifier accepts call_virt with valid operands") {
  BytecodeBuilder builder;
  builder.emitCallVirtWindow(1, 0, 0, 3);  // base, result, flags, vtableSlot
  builder.emitRet(0);

  auto fn = test::buildFunction("call_virt_ok", 3, 0, builder);
  fn.receiverSites = {{0, 7, 2}};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK(verify(module, &error));
  CHECK(error.empty());
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier rejects call_virt with zero argCount") {
  BytecodeBuilder builder;
  builder.emitCallVirtWindow(1, 0, 0, 3);
  builder.emitRet(0);

  auto fn = test::buildFunction("call_virt_bad_args", 2, 0, builder);
  fn.receiverSites = {{0, 7, 0}};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("indirect call window exceeds the caller frame") != std::string::npos);
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier rejects a call_virt window outside the caller frame") {
  BytecodeBuilder builder;
  builder.emitCallVirtWindow(1, 0, 0, 3);
  builder.emitRet(0);

  auto fn = test::buildFunction("call_virt_bad_window", 2, 0, builder);
  fn.receiverSites = {{0, 7, 2}};  // r1 and r2 of two registers

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("indirect call window exceeds the caller frame") != std::string::npos);
}

// spec: VM-VER-008(3), VM-CONF-005(1)
TEST_CASE("VM verifier rejects call_virt with reserved flags") {
  BytecodeBuilder builder;
  builder.emitCallVirtWindow(1, 0, 2, 3);  // bits 1 to 15 are reserved
  builder.emitRet(0);

  auto fn = test::buildFunction("call_virt_bad_flags", 3, 0, builder);
  fn.receiverSites = {{0, 7, 2}};

  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("flags must be 0 or 1") != std::string::npos);
}

// spec: VM-VER-010(2), VM-TRAP-009
TEST_CASE("VM verifier rejects a targeted rethrow that does not name a catch handler") {
  BytecodeBuilder builder;
  const auto ordinaryBlock = builder.newLabel();
  builder.emitRethrowHandler(ordinaryBlock);
  builder.bind(ordinaryBlock);
  builder.emitI32Const(0, 0);
  builder.emitRet(0);

  auto fn = test::buildFunction("bad_targeted_rethrow", 1, 0, builder);
  auto module = test::buildModule({fn}, 0);
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("rethrow target is not a catch handler") != std::string::npos);
}

} // namespace caldril::vm
