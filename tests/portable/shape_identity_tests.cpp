#include <doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "support/shape_fixture.h"
#include "support/vm_test_helpers.h"

// Program-wide shape identities. Portable: these run natively
// and under Emscripten, and their results and trap messages must agree.

using namespace caldril::vm;
using test::ShapeCallerOptions;
using test::ShapeLibraryOptions;

namespace {

struct Loaded {
  bool ok = false;
  std::string error;
  std::vector<ModuleImage> images;
  LoadedProgram program;
};

Loaded load(std::vector<ModuleImage> images) {
  Loaded result;
  result.images = std::move(images);
  result.ok = test::loadPinnedFixtures(result.images, result.program, &result.error);
  return result;
}

VmExecResult run(const ShapeCallerOptions& caller, const ShapeLibraryOptions& library = {}) {
  auto loaded = load({test::shapeCaller(caller), test::shapeLibrary(library)});
  if (!loaded.ok) {
    VmExecResult failed;
    failed.trapped = true;
    failed.trapMsg = loaded.error;
    return failed;
  }
  return exec(loaded.program, FuncRef{0, 0});
}

uint32_t runtimeId(const Loaded& loaded, std::size_t module, uint32_t typeIndex) {
  return loaded.program.modules[module].rmodTypeRuntimeIds[typeIndex];
}

}  // namespace

// spec: VM-LOAD-016(1), VM-LOAD-016(2), RMOD-IDENTITY-005(1)
TEST_CASE("two modules spelling one shape intern to one interface in either order") {
  for (const bool callerFirst : {true, false}) {
    INFO(callerFirst);
    std::vector<ModuleImage> images{test::shapeCaller(), test::shapeLibrary()};
    if (!callerFirst)
      std::swap(images[0], images[1]);
    const auto loaded = load(std::move(images));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto library = runtimeId(loaded, callerFirst ? 1 : 0, test::kShShape);
    const auto caller = runtimeId(loaded, callerFirst ? 0 : 1, test::kShShape);
    CHECK(library == caller);
    CHECK(runtimeTypeKind(loaded.program, library) == RuntimeTypeKind::Interface);
    CHECK(isShapeType(loaded.program, library));
    CHECK(runtimeTypeDescriptor(loaded.program, library)->displayName == "{n: i32}");
    // The slot contract is the identity's: get n(): i32, set n(i32): void.
    const auto& contract = loaded.program.runtimeInterfaces[library];
    REQUIRE(contract.isValid);
    REQUIRE(contract.members.size() == 2);
    CHECK(contract.members[0].parameterTypeIds.empty());
    CHECK(contract.members[1].parameterTypeIds.size() == 1);
  }
}

// spec: VM-LOAD-016(1)
TEST_CASE("shapes with different exact types but one runtime form are one runtime type") {
  // The caller's {readonly n: i32} and the library's {n: i32} differ as
  // identities and share a runtime form.
  ShapeCallerOptions readonlyCaller;
  readonlyCaller.shapeFlags = kRmodShapeReadonly;
  const auto loaded = load({test::shapeCaller(readonlyCaller), test::shapeLibrary()});
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  CHECK(runtimeId(loaded, 0, test::kShShape) == runtimeId(loaded, 1, test::kShShape));

  // An array of a shape is an array of object.
  auto library = test::shapeLibrary();
  RmodTypeRecord ofShape{};
  ofShape.kind = RmodTypeKind::Array;
  ofShape.element = RmodClosedTypeUse{test::kShShape, RmodNullability::NonNullable};
  RmodTypeRecord ofObject = ofShape;
  ofObject.element.typeIndex = test::kShObject;
  library.rmodTypes.push_back(ofShape);
  library.rmodTypes.push_back(ofObject);
  const auto arrays = load({library});
  INFO(arrays.error);
  REQUIRE(arrays.ok);
  CHECK(runtimeId(arrays, 0, 7) == runtimeId(arrays, 0, 8));
}

// spec: VM-LOAD-016(2)
TEST_CASE("a class whose accessor differs from the shape's contract fails even as the first contributor") {
  ShapeLibraryOptions wrong;
  wrong.getterResult = test::kShBool;
  auto library = test::shapeLibrary(wrong);
  library.rmodTypes[test::kShBool] = test::shapeBuiltIn(RmodBuiltInType::Boolean);
  const auto loaded = load({library});
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: closed interface dispatch contract conflict");
}

// spec: VM-LOAD-016(3)
TEST_CASE("a shape is refused as a storage type") {
  const std::vector<std::pair<const char*, void (*)(ModuleImage&)>> cases = {
      {"a function's return type", [](ModuleImage& image) {
         image.rmodFunctions[0].signature.returnType.typeIndex = test::kShShape;
       }},
      {"a register slot", [](ModuleImage& image) {
         RmodValueSlotDescriptor slot{};
         slot.kind = RmodCompilerValueKind::Reference;
         slot.semanticType = RmodClosedTypeUse{test::kShShape, RmodNullability::NonNullable};
         image.rmodFunctions[0].frame.registers = {slot};
       }},
      {"a field", [](ModuleImage& image) {
         RmodModuleFieldLayout field{};
         field.offset = 4;
         field.size = 4;
         field.alignment = 4;
         field.isReference = true;
         field.typeIndex = test::kShShape;
         image.rmodTypeLayouts[0].fields = {field};
         image.rmodTypeLayouts[0].size = 8;
         image.rmodTypeLayouts[0].referenceOffsets = {4};
       }},
      {"an itable signature", [](ModuleImage& image) {
         image.rmodDispatchTables[0].interfaces[0].signatures[0].returnType.typeIndex = test::kShShape;
       }},
      {"a type argument", [](ModuleImage& image) {
         RmodInstantiationRequest request{};
         request.targetKind = RmodInstantiationTargetKind::Type;
         request.typeArguments = {test::shapeClosed(test::kShShape)};
         image.rmodInstantiations = {request};
       }},
      {"a layout of its own", [](ModuleImage& image) {
         image.rmodTypeLayouts[0].typeIndex = test::kShShape;
       }},
  };
  for (const auto& [name, mutate] : cases) {
    INFO(name);
    auto library = test::shapeLibrary();
    mutate(library);
    const auto loaded = load({library});
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: a shape is not a storage type");
  }
}

// spec: VM-LOAD-016(3), RMOD-IDENTITY-005(3)
TEST_CASE("a contract may name a shape where its body names object") {
  ShapeLibraryOptions contract;
  contract.makeContractResult = test::kShShape;
  const auto loaded = load({test::shapeLibrary(contract)});
  INFO(loaded.error);
  CHECK(loaded.ok);
}

// spec: VM-LOAD-016(4), VM-EXEC-015(1)
TEST_CASE("a class from one module passes another module's test and call through its own spelling") {
  using Probe = ShapeCallerOptions::Probe;
  struct Case {
    Probe probe;
    bool other;
    bool trapped;
    int32_t value;
    const char* message;
  };
  for (const auto& item : {
           Case{Probe::TypeTest, false, false, 1, ""},
           Case{Probe::TypeTest, true, false, 0, ""},
           Case{Probe::RawCall, false, false, 5, ""},
           Case{Probe::RawCall, true, true, 0,
                "class `shape.lib.Api.D` does not implement interface `{n: i32}`"},
       }) {
    INFO(static_cast<int>(item.probe));
    INFO(item.other);
    ShapeCallerOptions caller;
    caller.probe = item.probe;
    caller.importOther = item.other;
    const auto result = run(caller);
    INFO(result.trapMsg);
    CHECK(result.trapped == item.trapped);
    if (item.trapped) {
      CHECK(result.code == TrapCode::TypeMismatch);
      CHECK(result.trapMsg.find(item.message) != std::string::npos);
    } else {
      CHECK(result.value == item.value);
    }
  }
}

// spec: VM-LOAD-016(4)
TEST_CASE("a shape's value is never boxed: MAKE_IFACE and CAST return the raw handle") {
  using Probe = ShapeCallerOptions::Probe;
  for (const auto probe : {Probe::MakeIface, Probe::Cast}) {
    INFO(static_cast<int>(probe));
    ShapeCallerOptions caller;
    caller.probe = probe;
    const auto same = run(caller);
    INFO(same.trapMsg);
    CHECK_FALSE(same.trapped);
    CHECK(same.value == 1);  // the very handle given, no box

    caller.importOther = true;  // a D lists nothing
    const auto refused = run(caller);
    CHECK(refused.trapped);
    CHECK(refused.code == TrapCode::TypeMismatch);
  }
}

// spec: VM-LOAD-016(1), RMOD-IDENTITY-005(3)
TEST_CASE("an importer that expects a different exact shape fails to link") {
  ShapeLibraryOptions contract;
  contract.makeContractResult = test::kShShape;  // make(): {n: i32}
  for (const uint8_t flags : {uint8_t{0}, kRmodShapeReadonly}) {
    INFO(static_cast<int>(flags));
    ShapeCallerOptions options;
    options.shapeFlags = flags;
    auto caller = test::shapeCaller(options);
    caller.rmodImports[0].signature.returnType = test::shapeClosed(test::kShShape);
    const auto loaded = load({caller, test::shapeLibrary(contract)});
    // The full identities differ only by readonly: the same runtime form, a
    // different contract.
    CHECK(loaded.ok == (flags == 0));
  }
}

// spec: RMOD-IDENTITY-005(3)
TEST_CASE("the shape fingerprint vector is shared with the managed builder") {
  // () -> {n: i32}: ModuleVerifierTests.ShapesShareTheLoadersFingerprintVector
  // computes the same words.
  const auto library = test::shapeLibrary();
  const auto signature = test::shapeSignature({}, test::kShShape);
  RmodTypeContractFingerprint fingerprint{};
  std::string error;
  REQUIRE(rebuildRmodSignatureFingerprint(library, signature, fingerprint, &error));
  CHECK(fingerprint.a == 10007906453413219071ull);
  CHECK(fingerprint.b == 7579465443705212882ull);
  CHECK(fingerprint.c == 9397976952017696519ull);
  CHECK(fingerprint.d == 10453190256709575956ull);
}

// VM-LOAD-016(1), RMOD-IDENTITY-005(3). The string has exactly the symbol
// reference's bytes, so ignoring the discriminator would accept this import.
TEST_CASE("a string member cannot satisfy an imported symbol-keyed shape contract") {
  ShapeLibraryOptions options;
  options.makeContractResult = test::kShShape;
  auto library = test::shapeLibrary(options);
  const auto sid = static_cast<uint32_t>(library.stringPool.size());
  library.stringPool.push_back("9:shape.lib1:n");
  auto& key = library.rmodTypes[test::kShShape].shapeMembers[0];
  key.nameSid = sid;
  key.keyKind = MemberKeyKind::SymbolDeclaration;
  RmodTokenDefinition symbol{};
  symbol.identity.ownerModuleSid = 1;
  symbol.identity.nameSid = 3;
  symbol.identity.declarationKind = RmodSymbolDeclarationKind::Token;
  symbol.serviceType = {test::kShVoid, RmodNullability::Oblivious};
  symbol.kind = RmodTokenKind::SymbolDeclaration;
  library.rmodTokens.push_back(symbol);
  const auto valid = load({library});
  INFO(valid.error);
  REQUIRE(valid.ok);
  auto caller = test::shapeCaller();
  caller.stringPool[6] = library.stringPool[sid];
  caller.rmodImports[0].signature.returnType = test::shapeClosed(test::kShShape);
  auto stringProvider = library;
  stringProvider.rmodTypes[test::kShShape].shapeMembers[0].keyKind = MemberKeyKind::String;
  const auto sameKey = load({caller, stringProvider});
  INFO(sameKey.error);
  REQUIRE(sameKey.ok);
  CHECK_FALSE(load({caller, library}).ok);

  auto reserved = library;
  reserved.rmodTypes[test::kShShape].shapeMembers[0].keyKind = static_cast<MemberKeyKind>(2);
  CHECK_FALSE(load({reserved}).ok);
  auto service = library;
  service.rmodTokens[0].kind = RmodTokenKind::Invalid;
  CHECK_FALSE(load({service}).ok);

  library.rmodTokens.clear();
  const auto forged = load({library});
  CHECK_FALSE(forged.ok);
  CHECK(forged.error == "vm.load: invalid symbol member key declaration");
}

// RMOD-IDENTITY-005(1), VM-LOAD-016(1). A provider accepting the identical
// string satisfies the string contract only, even with the same slot layout.
TEST_CASE("well-known iterator keys have exact identity across modules") {
  ShapeLibraryOptions options;
  options.makeContractResult = test::kShShape;
  auto library = test::shapeLibrary(options);
  auto caller = test::shapeCaller();
  auto& expected = caller.rmodTypes[test::kShShape].shapeMembers[0];
  auto& provided = library.rmodTypes[test::kShShape].shapeMembers[0];
  expected.keyKind = provided.keyKind = MemberKeyKind::WellKnownSymbol;
  expected.nameSid = provided.nameSid = 1;
  caller.rmodImports[0].signature.returnType = test::shapeClosed(test::kShShape);
  const auto match = load({caller, library});
  INFO(match.error);
  REQUIRE(match.ok);
  for (const auto* spelling : {"iterator", "<Symbol.iterator>"}) {
    provided.keyKind = MemberKeyKind::String;
    provided.nameSid = static_cast<uint32_t>(library.stringPool.size());
    library.stringPool.emplace_back(spelling);
    CHECK_FALSE(load({caller, library}).ok);
  }
  provided.keyKind = MemberKeyKind::WellKnownSymbol;
  // Ids 2 to 4 link too, but each must fail against a consumer of another.
  for (uint32_t id : {2u, 3u, 4u}) {
    provided.nameSid = id;
    expected.nameSid = id;
    CHECK(load({caller, library}).ok);
    expected.nameSid = id == 4u ? 2u : id + 1u;
    CHECK_FALSE(load({caller, library}).ok);
  }
  for (uint32_t reserved : {0u, 5u, 0x3fffffffu}) {
    provided.nameSid = reserved;
    CHECK_FALSE(load({library}).ok);
  }
}

// spec: VM-LOAD-016(2), VM-LAYOUT-008(2)
TEST_CASE("shape witnesses keep their method ranges in either declaration order") {
  for (const bool reverse : {false, true}) {
    auto image = test::shapeLibrary();
    auto& rows = image.rmodDispatchTables.front().interfaces;
    for (uint32_t n = 0; n < 32; ++n) {
      const auto name = static_cast<uint32_t>(image.stringPool.size());
      image.stringPool.push_back("field" + std::to_string(n));
      auto row = rows.front();
      row.interfaceTypeIndex = static_cast<uint32_t>(image.rmodTypes.size());
      image.rmodTypes.push_back(test::shapeOfN(name));
      rows.push_back(row);
    }
    image.stringPool.push_back("missing");
    image.rmodTypes.push_back(test::shapeOfN(static_cast<uint32_t>(image.stringPool.size() - 1)));
    const auto absent = static_cast<uint32_t>(image.rmodTypes.size() - 1);
    if (reverse)
      std::reverse(rows.begin(), rows.end());
    auto loaded = load({image});
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto type = runtimeId(loaded, 0, test::kShClass);
    const auto& table = loaded.program.classVtables[type];
    REQUIRE(table.itableOffsets.size() == rows.size());
    std::size_t index = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto id = runtimeId(loaded, 0, rows[i].interfaceTypeIndex);
      REQUIRE(tryFindInterfaceDispatch(loaded.program, type, id, index));
      REQUIRE(index < table.itableOffsets.size());
      const auto& row = table.itableOffsets[index];
      CHECK(row.ifaceTypeId == id);
      CHECK(row.methodCount == 2);
      if (index)
        CHECK(table.itableOffsets[index - 1].ifaceTypeId < id);
    }
    CHECK_FALSE(tryFindInterfaceDispatch(loaded.program, type, runtimeId(loaded, 0, absent), index));
    rows.push_back(rows.front());
    CHECK_FALSE(load({image}).ok);
    rows.pop_back();
    rows.back().methods.pop_back();
    CHECK_FALSE(load({image}).ok);
  }
}
