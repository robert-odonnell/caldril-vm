// Native and WebAssembly builds check the same recorded f64 math and number
// formatting (INTRINSIC-CORE-008). Report inputs and local results for failing blocks.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

#include "doctest.h"
#include "f64_math_fixture.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "runtime/vm/source_number_format.h"

namespace {

using namespace caldril::test::f64;

struct Section {
  std::string name;
  std::uint32_t cases = 0;
  std::vector<std::uint64_t> blocks;
};

struct Fixture {
  std::vector<double> xs;
  std::vector<std::array<double, 2>> powPairs;
  std::vector<Section> sections;
};

class Reader {
public:
  explicit Reader(std::vector<char> bytes) : bytes_(std::move(bytes)) {}

  bool ok() const { return ok_; }

  std::uint32_t u32() { return static_cast<std::uint32_t>(unsignedLe(4)); }
  std::uint64_t u64() { return unsignedLe(8); }
  double f64() { return std::bit_cast<double>(u64()); }

  std::string text() {
    const auto length = u32();
    if (!ok_ || bytes_.size() - at_ < length) {
      ok_ = false;
      return {};
    }
    std::string value(bytes_.data() + at_, length);
    at_ += length;
    return value;
  }

  std::string raw(std::size_t length) {
    if (bytes_.size() - at_ < length) {
      ok_ = false;
      return {};
    }
    std::string value(bytes_.data() + at_, length);
    at_ += length;
    return value;
  }

  bool atEnd() const { return at_ == bytes_.size(); }

private:
  std::uint64_t unsignedLe(std::size_t width) {
    if (bytes_.size() - at_ < width) {
      ok_ = false;
      return 0;
    }
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i)
      value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes_[at_ + i])) << (8 * i);
    at_ += width;
    return value;
  }

  std::vector<char> bytes_;
  std::size_t at_ = 0;
  bool ok_ = true;
};

const Fixture& fixture() {
  static const Fixture loaded = [] {
    Fixture result;
    std::ifstream file(RILL_F64_MATH_FIXTURE, std::ios::binary);
    REQUIRE_MESSAGE(file.good(), "cannot open " RILL_F64_MATH_FIXTURE);
    Reader in{std::vector<char>(std::istreambuf_iterator<char>(file), {})};
    REQUIRE(in.raw(8) == magic);
    REQUIRE(in.text() == library);
    REQUIRE(in.u32() == blockSize);
    const auto count = in.u32();
    for (std::uint32_t i = 0; i < count && in.ok(); ++i)
      result.xs.push_back(in.f64());
    const auto pairs = in.u32();
    for (std::uint32_t i = 0; i < pairs && in.ok(); ++i) {
      const auto base = in.f64();
      result.powPairs.push_back({base, in.f64()});
    }
    const auto sections = in.u32();
    for (std::uint32_t i = 0; i < sections && in.ok(); ++i) {
      Section section;
      section.name = in.text();
      section.cases = in.u32();
      const auto blocks = in.u32();
      for (std::uint32_t b = 0; b < blocks && in.ok(); ++b)
        section.blocks.push_back(in.u64());
      result.sections.push_back(std::move(section));
    }
    REQUIRE(in.ok());
    REQUIRE(in.atEnd());
    return result;
  }();
  return loaded;
}

std::string hex(double value) {
  char text[20];
  std::snprintf(text, sizeof(text), "%016llx",
      static_cast<unsigned long long>(std::bit_cast<std::uint64_t>(value)));
  return text;
}

std::string show(double value) { return hex(value); }
std::string show(const std::string& value) { return '"' + value + '"'; }

using Result = std::variant<double, std::string>;
// A case's inputs, as bit patterns, and this build's answer.
using Case = std::function<std::pair<std::string, Result>(std::size_t)>;

// Checks every block of one section, reporting at most a few differing ones.
void checkSection(const Section& section, const Case& compute) {
  REQUIRE(section.blocks.size() == (section.cases + blockSize - 1) / blockSize);
  int reported = 0;
  std::size_t differing = 0;
  for (std::size_t block = 0; block < section.blocks.size(); ++block) {
    Digest digest;
    const auto first = block * blockSize;
    const auto last = std::min<std::size_t>(first + blockSize, section.cases);
    for (auto i = first; i < last; ++i)
      std::visit([&](const auto& value) { digest.add(value); }, compute(i).second);
    if (digest.value() == section.blocks[block])
      continue;
    ++differing;
    if (reported++ >= 3)
      continue;
    std::ostringstream detail;
    detail << section.name << ": block " << block << " (cases " << first << ".." << last - 1
           << ") differs from the recorded f64 math; this build computes:";
    for (auto i = first; i < last; ++i) {
      const auto [inputs, result] = compute(i);
      detail << "\n  " << section.name << "(" << inputs << ") = "
             << std::visit([](const auto& value) { return show(value); }, result);
    }
    FAIL_CHECK(detail.str());
  }
  CHECK_MESSAGE(differing == 0, section.name << ": " << differing << " of " << section.blocks.size()
                                             << " blocks differ from the recorded f64 math");
}

const std::set<std::string> kExact = {"sqrt", "floor", "ceil", "trunc", "round", "fmod"};

void checkNamed(const std::string& name) {
  const auto& data = fixture();
  const auto section = std::find_if(data.sections.begin(), data.sections.end(),
      [&](const Section& candidate) { return candidate.name == name; });
  REQUIRE_MESSAGE(section != data.sections.end(), "the fixture has no " << name << " section");
  CAPTURE(name);
  const auto unary = std::find_if(std::begin(functions), std::end(functions),
      [&](const Function& f) { return f.name == name; });
  if (unary != std::end(functions)) {
    REQUIRE(section->cases == data.xs.size());
    checkSection(*section, [&](std::size_t i) {
      return std::pair<std::string, Result>{hex(data.xs[i]), unary->compute(data.xs[i])};
    });
  } else if (name == "atan2" || name == "fmod") {
    REQUIRE(section->cases == data.xs.size());
    const auto binary = name == "atan2" ? math::atan2 : math::remainder;
    checkSection(*section, [&](std::size_t i) {
      return std::pair<std::string, Result>{hex(data.xs[i]) + ", " + hex(partner(data.xs, i)),
                                            binary(data.xs[i], partner(data.xs, i))};
    });
  } else if (name == "pow") {
    REQUIRE(section->cases == data.powPairs.size());
    checkSection(*section, [&](std::size_t i) {
      const auto [base, exponent] = data.powPairs[i];
      return std::pair<std::string, Result>{hex(base) + ", " + hex(exponent), math::pow(base, exponent)};
    });
  } else if (name == "number-to-string") {
    REQUIRE(section->cases == data.xs.size());
    checkSection(*section, [&](std::size_t i) {
      return std::pair<std::string, Result>{hex(data.xs[i]), caldril::vm::formatSourceNumber(data.xs[i])};
    });
  } else {
    FAIL("the fixture's " << name << " section has no check");
  }
}

} // namespace

// spec: INTRINSIC-CORE-008(3)
TEST_CASE("f64 transcendental functions match the recorded f64 math") {
  for (const auto& section : fixture().sections)
    if (!kExact.contains(section.name) && section.name != "number-to-string")
      checkNamed(section.name);
}

// spec: INTRINSIC-CORE-008(3), VM-EXEC-019(9)
TEST_CASE("exact f64 operations match the recorded f64 math") {
  for (const auto& name : kExact)
    checkNamed(name);
}

TEST_CASE("source number formatting matches the recorded f64 text") {
  checkNamed("number-to-string");
}

TEST_CASE("the fixture covers every function the VM computes") {
  std::set<std::string> present;
  for (const auto& section : fixture().sections)
    present.insert(section.name);
  for (const auto& [name, function] : functions)
    CHECK_MESSAGE(present.contains(name), name);
  for (const auto* name : {"atan2", "fmod", "pow", "number-to-string"})
    CHECK_MESSAGE(present.contains(name), name);
  CHECK(fixture().xs.size() == 34451);
  CHECK(fixture().powPairs.size() == 3224);
}

TEST_CASE("pow keeps its specified special cases") {
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  const auto inf = std::numeric_limits<double>::infinity();
  // (+-1) ** (+-inf) and 1 ** NaN are NaN, where C's pow gives 1.
  CHECK(std::isnan(math::pow(1, inf)));
  CHECK(std::isnan(math::pow(-1, -inf)));
  CHECK(std::isnan(math::pow(1, nan)));
  // Anything ** 0 is 1, NaN included.
  CHECK(math::pow(nan, 0) == 1);
  CHECK(math::pow(nan, -0.0) == 1);
}

// spec: OPCODE-002(1), OPCODE-003(1), VM-VAL-007(1)
TEST_CASE("binary64 constants and remainder preserve signs and canonicalize NaNs") {
  using namespace caldril::vm;
  constexpr uint64_t quietNaN = 0x7ff8000000000000ULL;
  auto bits = [](double value) { return std::bit_cast<uint64_t>(value); };
  struct Case { uint64_t lhs, rhs, expected; };
  const double infinity = std::numeric_limits<double>::infinity();
  const double subnormal = std::numeric_limits<double>::denorm_min();
  for (auto [lhs, rhs, expected] : {
           Case{bits(-5.0), bits(2.0), bits(-1.0)},
           Case{bits(-4.0), bits(2.0), bits(-0.0)},
           Case{bits(-0.0), bits(3.0), bits(-0.0)},
           Case{bits(9.25), bits(infinity), bits(9.25)},
           Case{bits(subnormal), bits(1.0), bits(subnormal)},
           Case{bits(infinity), bits(1.0), quietNaN},
           Case{bits(1.0), bits(-0.0), quietNaN},
           Case{0xfff0000000000001ULL, bits(1.0), quietNaN}}) {
    BytecodeBuilder code;
    code.emitF64ConstBits(0, lhs);
    code.emitF64ConstBits(1, rhs);
    code.emitTernary(Op::F64_REM, 0, 0, 1);
    code.emitRet(0);
    auto fn = test::buildFunction("remainder", 2, 0, code);
    fn.regTypes = {VmValueType::F64, VmValueType::F64};
    auto module = test::buildModule({fn}, 0);
    std::string error;
    REQUIRE_MESSAGE(verify(module, &error), error);
    const auto result = exec(module, 0);
    REQUIRE_FALSE(result.trapped);
    CHECK(static_cast<uint64_t>(result.returnCell) == expected);
  }

  BytecodeBuilder code;
  code.emitF64ConstBits(0, 0xfff0000000000001ULL);
  code.emitRet(0);
  auto fn = test::buildFunction("nan", 1, 0, code);
  fn.regTypes = {VmValueType::F64};
  auto module = test::buildModule({fn}, 0);
  CHECK(static_cast<uint64_t>(exec(module, 0).returnCell) == quietNaN);
  module.functions[0].regTypes[0] = VmValueType::I64;
  std::string error;
  CHECK_FALSE(verify(module, &error));
}
