#include <doctest.h>
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_opcodes.h"
using namespace caldril::vm;

TEST_CASE("tuple DAG type facts use bounded space") {
  ModuleImage image;
  image.stringPool = {"dag"};
  image.moduleNameSid = 0;
  RmodTypeRecord base;
  base.kind = RmodTypeKind::BuiltIn;
  base.builtInKind = RmodBuiltInType::Int32;
  image.rmodTypes.push_back(base);
  for (uint32_t i = 0; i < 100; ++i) {
    RmodTypeRecord tuple;
    tuple.kind = RmodTypeKind::Tuple;
    tuple.elements = {{i, RmodNullability::NonNullable}, {i, RmodNullability::NonNullable}};
    image.rmodTypes.push_back(tuple);
  }
  std::vector<ModuleImage> images{image};
  LoadedProgram program;
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  CHECK(program.modules[0].rmodTypeRuntimeIds.size() == 101);
  for (const auto& type : program.runtimeTypes) CHECK(type.displayName.size() <= 256);
}

TEST_CASE("loader work is finite across all type facts") {
  ModuleImage image;
  image.stringPool = {"large", std::string(1024 * 1024, 'x')};
  image.moduleNameSid = 0;
  for (unsigned i = 0; i < 32; ++i) {
    RmodTypeRecord nominal;
    nominal.kind = RmodTypeKind::Nominal;
    nominal.moduleIdentitySid = 0;
    nominal.nameSid = 1;
    nominal.genericArity = i;
    image.rmodTypes.push_back(nominal);
  }
  std::vector<ModuleImage> images{image};
  LoadedProgram program;
  std::string error;
  CHECK_FALSE(loadProgram(images, program, &error));
  CHECK(error == "vm.load: loader work budget exhausted");
}

// spec: VM-VER-021(1)
TEST_CASE("Token operand scan charges decoded bytes in uninstantiated templates") {
  std::vector<ModuleImage> images(1);
  auto& image = images.front();
  image.stringPool = {"unused.template", "probe"};
  auto& callable = image.rmodTemplates.emplace_back();
  callable.identity.nameSid = 1;
  callable.identity.declaredGenericArity = 1;
  callable.genericParameters.push_back({RmodGenericParameterOwnerKind::Function, 0});
  auto& code = callable.body.code;
  LoadedProgram program;
  std::string error;
  INFO(error);

  SUBCASE("equal instruction counts with different widths straddle the budget") {
    constexpr std::size_t budget = 16u * 1024u * 1024u;
    // The loader also charges length plus one for each atom of the template's
    // symbol key. This fixture has only its module and function names.
    const auto scanBudget = budget - image.stringPool[0].size() - image.stringPool[1].size() - 2;
    constexpr std::size_t f64ConstSize = 11;
    constexpr std::size_t retSize = 3;
    constexpr std::size_t boolConstSize = 4;
    const auto prefixSize = scanBudget - retSize;
    const auto append = [&](Op op, std::size_t size) {
      code.push_back(static_cast<uint8_t>(op));
      code.insert(code.end(), size - 1, 0);
    };
    code.reserve(scanBudget + 1);
    while (code.size() + f64ConstSize <= prefixSize)
      append(Op::F64_CONST, f64ConstSize);
    code.resize(prefixSize, static_cast<uint8_t>(Op::END_FINALLY));
    append(Op::RET, retSize);
    REQUIRE(code.size() == scanBudget);
    REQUIRE(loadProgram(images, program, &error));
    CHECK(image.functions.empty());

    code.resize(prefixSize);
    append(Op::BOOL_CONST, boolConstSize);
    REQUIRE(code.size() == scanBudget + 1);
    CHECK_FALSE(loadProgram(images, program, &error));
    CHECK(error == "vm.load: loader work budget exhausted");
  }

  SUBCASE("a truncated instruction is refused even without an instantiation") {
    code = {static_cast<uint8_t>(Op::RET), 0, 0, static_cast<uint8_t>(Op::F64_CONST)};
    CHECK_FALSE(loadProgram(images, program, &error));
    CHECK(error == "vm.load: truncated instruction in token operand scan");
  }
}

TEST_CASE("public nominal identities ignore extra and reordered modules") {
  auto nominal = [](const char* module, const char* name) {
    ModuleImage image;
    image.stringPool = {module, name};
    image.moduleNameSid = 0;
    RmodTypeRecord type;
    type.kind = RmodTypeKind::Nominal;
    type.moduleIdentitySid = 0;
    type.nameSid = 1;
    image.rmodTypes.push_back(type);
    return image;
  };
  auto target = nominal("target", "C");
  auto extra = nominal("unrelated", "Extra");
  std::string identity;
  for (int order : {0,1,2}) {
    std::vector<ModuleImage> images = order == 0 ? std::vector<ModuleImage>{target} :
      order == 1 ? std::vector<ModuleImage>{extra,target} : std::vector<ModuleImage>{target,extra};
    LoadedProgram program;
    std::string error;
    REQUIRE(loadProgram(images, program, &error));
    auto id = program.modules[order == 1 ? 1 : 0].rmodTypeRuntimeIds[0];
    auto key = program.runtimeTypes[id].canonicalIdentity;
    CHECK(key == "N6:target0;1:C0");
    if (order == 0) identity = key;
    CHECK(key == identity);
  }
}

// spec: VM-LOAD-020(2)
TEST_CASE("provider sorting work is fixed by the count") {
  // Compute ceil(log2(n)) by repeated halving, independently of bit_width
  // and of any comparison sort.
  for (uint64_t count : {0u, 1u, 2u, 3u, 7u, 8u, 9u, 127u, 128u, 129u, 65536u}) {
    uint64_t levels = 0;
    for (auto remaining = count; remaining > 1; remaining = (remaining + 1) / 2)
      ++levels;
    CHECK(providerSortWork(count) == count * levels);
  }
}
