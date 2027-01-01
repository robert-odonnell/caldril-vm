#include <doctest.h>

#include <iostream>
#include <string>
#include "runtime/vm/vm_disasm.h"
#include "runtime/vm/vm_opcodes.h"
#include "common/source/string_interner.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {

using test::buildFunction;
using test::buildModule;

// spec: VM-DIAG-005(1)
TEST_CASE("disassembly adds source comments only for instructions inside the debug span") {
  StringInterner strings;
  SourceManager sources;
  sources.strings = &strings;
  const auto source = sources.addBlob(strings.intern("span.caldril"), "first\n  second");
  BytecodeBuilder code;
  code.emitI32Const(0, 42);
  code.emitRet(0);
  auto function = buildFunction("span", 1, 0, code);
  function.debug.spans.push_back({0, 7, SourceSpan{source, 8, 6}});
  const auto text = disasm(function, &sources);
  CHECK(text.find("; span.caldril:2:3\n0000:") != std::string::npos);
  CHECK(text.find("\n0007: RET") != std::string::npos);
  CHECK(text.find(";", text.find(";") + 1) == std::string::npos);
  CHECK(disasm(function).find("; span.caldril") == std::string::npos);
}

// spec: VM-DIAG-006(1), VM-DIAG-006(2)
TEST_CASE("module disassembly is only a token summary even when functions are present") {
  BytecodeBuilder code;
  code.emitI32Const(0, 42);
  code.emitRet(0);
  auto module = buildModule({buildFunction("visible_only_in_detail", 1, 0, code)}, 0);
  module.rmodTokens.resize(3);
  const auto summary = disasm(module);
  CHECK(summary == "vm.module tokens=3\n");
  CHECK(summary.find("I32_CONST") == std::string::npos);
  CHECK(disasm(module.functions[0]).find("I32_CONST") != std::string::npos);
}

// spec: VM-DIAG-004(1), VM-DIAG-004(2)
TEST_CASE("vm_disasm constant return") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 123);
  builder.emitRet(0);

  auto fn = buildFunction("main", 1, 0, builder);
  const auto text = disasm(fn);
  const std::string expected = R"(vm.fn main regs=1 locals=0 bytes=10
0000: I32_CONST r0, 123
0007: RET r0
)";
  CHECK(text == expected);
}

// spec: VM-DIAG-005(2)
TEST_CASE("vm_disasm truncated") {
  VmFunction fn;
  fn.name = "bad";
  fn.regCount = 1;
  fn.localCount = 0;
  fn.code = {static_cast<uint8_t>(Op::I32_CONST)};

  const auto text = disasm(fn);
  CHECK(text.find("**** DISASM ERROR:") != std::string::npos);
}

// spec: VM-DIAG-004(2)
TEST_CASE("vm_disasm mov call intrinsic") {
  BytecodeBuilder builder;
  builder.emitMov(1, 0);
  builder.emitCall(2);
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringByteLength), 1);
  builder.emitRet(0);

  auto fn = buildFunction("main", 2, 0, builder);
  const auto text = disasm(fn);
  CHECK(text.find("MOV r1, r0") != std::string::npos);
  CHECK(text.find("CALL f2") != std::string::npos);
  CHECK(text.find("INTRINSIC 45, 1") != std::string::npos);
}

// spec: VM-DIAG-004(2)
TEST_CASE("vm_disasm typeid ops") {
  BytecodeBuilder builder;
  builder.emitConstTid(0, 1);
  builder.emitNewObj(1, 2);
  builder.emitRet(1);

  auto fn = buildFunction("main", 2, 0, builder);
  const auto text = disasm(fn);
  CHECK(text.find("CONST_TID r0, type 1") != std::string::npos);
  CHECK(text.find("NEW_OBJ r1, type 2") != std::string::npos);
}

// spec: VM-DIAG-004(2)
TEST_CASE("vm_disasm const_token") {
  BytecodeBuilder builder;
  builder.emitProviders(0, 1);
  builder.emitRet(0);

  auto fn = buildFunction("main", 1, 0, builder);
  auto module = buildModule({fn}, 0);
  module.tokens.resize(2);
  module.tokens[1].serviceTypeId = 7;

  const auto text = disasm(module.functions[0], module);
  CHECK(text.find("PROVIDERS r0, t#1 type=7") != std::string::npos);
}

// spec: VM-DIAG-004(2)
TEST_CASE("vm_disasm make_iface") {
  BytecodeBuilder builder;
  builder.emitMakeIface(0, 1, 2);  // rd, objReg, exactIfaceTypeReg
  builder.emitRet(0);

  auto fn = buildFunction("main", 3, 0, builder);
  const auto text = disasm(fn);
  CHECK(text.find("MAKE_IFACE r0, r1, r2") != std::string::npos);
}

// spec: VM-DIAG-004(2)
TEST_CASE("vm_disasm call_iface") {
  BytecodeBuilder builder;
  builder.emitCallIfaceWindow(1, 0, 0, 5);  // base, result, flags, ifaceMethodSlot
  builder.emitRet(0);

  auto fn = buildFunction("main", 3, 0, builder);
  const auto text = disasm(fn);
  CHECK(text.find("CALL_IFACE_WINDOW r1, r0, 0, imethod 5") != std::string::npos);
}

// spec: VM-DIAG-004(2)
TEST_CASE("vm_disasm call_virt") {
  BytecodeBuilder builder;
  builder.emitCallVirtWindow(1, 0, 0, 3);  // base, result, flags, vtableSlot
  builder.emitRet(0);

  auto fn = buildFunction("main", 3, 0, builder);
  const auto text = disasm(fn);
  CHECK(text.find("CALL_VIRT_WINDOW r1, r0, 0, vmethod 3") != std::string::npos);
}

} // namespace caldril::vm
