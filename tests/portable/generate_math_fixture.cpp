// Record the portable test corpus using this native build of the VM's math.
#include "f64_math_fixture.h"
#include "runtime/vm/source_number_format.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <numbers>
#include <string_view>
#include <unordered_set>

namespace {
using namespace caldril::test::f64;
using Limits = std::numeric_limits<double>;
constexpr double pi = std::numbers::pi;
constexpr double inf = Limits::infinity();
constexpr double nanValue = Limits::quiet_NaN();

std::vector<double> inputs() {
  std::vector<double> xs;
  std::unordered_set<std::uint64_t> seen;
  // Keep first occurrences in insertion order, collapsing signed zeros and NaNs.
  auto add = [&](double x) {
    if (x == 0) x = 0;
    if (std::isnan(x)) x = nanValue;
    if (seen.insert(std::bit_cast<std::uint64_t>(x)).second) xs.push_back(x);
  };
  auto both = [&](double x) { add(x); add(-x); };
  constexpr double eps = Limits::epsilon();
  for (double x : {0., -0., 1., -1., 0.5, 2., pi, std::numbers::e, inf, -inf, nanValue,
                   Limits::denorm_min(), Limits::max(), eps, 1 - eps, 0x1p-28, 0x1p-27,
                   0x1p-1022, 0x1p1023, 1e-300, 1e300})
    both(x);
  for (int e = -1080; e <= 1080; e += 3) {
    const double x = std::ldexp(1., e);
    both(x);
    add(1.3 * x);
  }
  for (int k = 0; k < 400; ++k) {
    const double x = k * pi / 2;
    for (double d : {0., 1e-9, -1e-9, eps * x, -eps * x}) both(x + d);
  }
  for (int e = 20; e <= 1020; e += 7) {
    const double x = std::ldexp(1., e);
    both(x + 0.5);
    add(pi * x);
  }
  std::uint64_t seed = 20260920;
  auto next = [&] {
    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    return seed;
  };
  for (int i = 0; i < 4000; ++i) add(std::bit_cast<double>(next()));
  for (int i = 0; i < 4000; ++i) {
    const double u = static_cast<double>(next() % 1000000000) / 1e9;
    add(u * 2 * pi - pi);
    add(u * 720 - 360);
    add(u * 2 - 1);
    add(u * 40 - 20);
    add(u * 1e6);
    add(u);
  }
  return xs;
}

void record(std::ostream& out) {
  const auto xs = inputs();
  std::vector<std::array<double, 2>> pairs;
  for (double b : {0., -0., 1., -1., 2., -2., 0.5, 10., pi, 1e100, 1e-100, inf, -inf, nanValue})
    for (double e : {0., -0., 1., -1., 2., -2., 0.5, -0.5, 3., 1023., -1074., 0.1, 1e300, inf, -inf, nanValue})
      pairs.push_back({b, e});
  for (std::size_t i = 0; i < 3000; ++i)
    pairs.push_back({xs[i], math::remainder(partner(xs, i), 64)});

  auto littleEndian = [&](std::uint64_t bits, int width) {
    for (int i = 0; i < width; ++i) out.put(static_cast<char>(bits >> (8 * i)));
  };
  auto count = [&](std::size_t n) { littleEndian(n, 4); };
  auto text = [&](std::string_view s) { count(s.size()); out << s; };
  auto f64 = [&](double x) {
    littleEndian(std::bit_cast<std::uint64_t>(std::isnan(x) ? nanValue : x), 8);
  };
  out << magic;
  text(library);
  count(blockSize);
  count(xs.size());
  for (double x : xs) f64(x);
  count(pairs.size());
  for (auto [b, e] : pairs) {
    f64(b);
    f64(e);
  }
  count(std::size(functions) + 4);
  auto section = [&](const char* name, std::size_t n, auto compute) {
    text(name);
    count(n);
    count((n + blockSize - 1) / blockSize);
    for (std::size_t start = 0; start < n; start += blockSize) {
      Digest digest;
      for (auto i = start; i < std::min(start + blockSize, n); ++i) digest.add(compute(i));
      littleEndian(digest.value(), 8);
    }
  };
  for (const auto& f : functions)
    section(f.name, xs.size(), [&](std::size_t i) { return f.compute(xs[i]); });
  section("atan2", xs.size(), [&](std::size_t i) { return math::atan2(xs[i], partner(xs, i)); });
  section("fmod", xs.size(), [&](std::size_t i) { return math::remainder(xs[i], partner(xs, i)); });
  section("pow", pairs.size(), [&](std::size_t i) { return math::pow(pairs[i][0], pairs[i][1]); });
  section("number-to-string", xs.size(), [&](std::size_t i) { return caldril::vm::formatSourceNumber(xs[i]); });
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "Usage: rill_generate_math_fixture OUTPUT\n";
    return 2;
  }
  std::ofstream out(argv[1], std::ios::binary);
  if (out) record(out);
  out.close();
  if (!out) {
    std::cerr << "Cannot write " << argv[1] << '\n';
    return 1;
  }
  std::cout << "Recorded f64 math in " << argv[1] << '\n';
}
