#include <doctest.h>

#include "runtime/vm/regex.h"
#include "runtime/vm/utf8_text.h"
#include "runtime/vm/work_meter.h"

#include <charconv>
#include <limits>
#include <span>

namespace {
using namespace caldril::vm;

constexpr std::string_view vectors[] = {
#include "fixtures/regex-vectors.inc"
};

std::vector<std::string_view> fields(std::string_view text, char separator) {
  std::vector<std::string_view> out;
  for (;;) {
    const auto end = text.find(separator);
    out.push_back(text.substr(0, end));
    if (end == text.npos) return out;
    text.remove_prefix(end + 1);
  }
}

std::vector<std::string_view> allRows() {
  std::vector<std::string_view> out;
  for (const auto chunk : vectors) {
    auto part = fields(chunk, '\n');
    out.insert(out.end(), part.begin(), part.end());
  }
  return out;
}

int32_t number(std::string_view input, int radix = 10) {
  int32_t value = 0;
  REQUIRE(std::from_chars(input.data(), input.data() + input.size(), value, radix).ec == std::errc{});
  return value;
}

std::string unhex(std::string_view input) {
  std::string text;
  for (size_t i = 0; i < input.size(); i += 2) text.push_back(static_cast<char>(number(input.substr(i, 2), 16)));
  return text;
}

std::shared_ptr<AllocationBudget> budget() {
  return std::make_shared<AllocationBudget>(BudgetLimits{});
}

std::span<const int32_t> rows(const regex::Matches& result) {
  if (result.cells.empty()) return {};
  return std::span(result.cells).subspan(result.cells[2]);
}

uint64_t visits(std::string_view pattern, std::string_view text, regex::Mode mode) {
  const auto compiled = regex::compile(pattern, "");
  REQUIRE(compiled.program);
  metering::Meter meter;
  const metering::Meter::Scope scope(&meter);
  regex::match(*compiled.program, text, 0, mode, budget());
  return meter.used();
}

} // namespace

// spec: INTRINSIC-012(2)
TEST_CASE("regex syntax agrees with the shared literal corpus") {
  for (const auto row : allRows()) {
    const auto field = fields(row, '\t');
    if (field[0] != "V") continue;
    const auto pattern = unhex(field[1]);
    CAPTURE(pattern);
    const auto compiled = regex::compile(pattern, unhex(field[2]));
    CHECK(static_cast<int>(compiled.error.code) == number(field[3]));
    CHECK(compiled.error.position == static_cast<uint32_t>(number(field[4])));
    CHECK(static_cast<bool>(compiled.program) == (compiled.error.code == regex::Error::None));
  }
}

// spec: INTRINSIC-012(2)
TEST_CASE("regex Unicode simple folding in both match modes") {
  // Unicode 17 CaseFolding C and S. Include reverse-only ranges, negation,
  // multi-member classes, and characters with only a full or Turkic fold.
  struct Example { const char *pattern, *input; bool expected; };
  const Example cases[] = {
    {"ÉÆΣΣ", "éæςσ", true}, {"ᎠᲐ𐐀", "ꭰა𐐨", true}, {"ẞ", "ß", true},
    {"[A-Z]", "K", true}, {"[ſ-ſ]", "S", true}, {"[Σ-Τ]", "ς", true},
    {"[K-Å]", "k", true}, {"[^Σ]", "ς", false}, {"[A-Z]", "ı", false},
    {"İ", "i", false}, {"ß", "SS", false}, {"ﬀ", "ff", false}, {"\\w", "K", false},
  };
  for (const auto& row : cases) {
    INFO(row.pattern);
    for (auto flags : {"i", "iu"}) {
      const auto compiled = regex::compile(row.pattern, flags);
      REQUIRE(compiled.program);
      for (auto mode : {regex::Mode::First, regex::Mode::All}) {
        const auto actual = regex::match(*compiled.program, row.input, 0, mode, budget());
        CHECK((!rows(actual).empty()) == row.expected);
      }
    }
  }
}

// spec: INTRINSIC-012(3)
// spec: INTRINSIC-012(4)
// spec: INTRINSIC-012(5)
TEST_CASE("regex Pike and checkpointed paths match recorded captures") {
  for (const auto row : allRows()) {
    const auto field = fields(row, '\t');
    if (field[0] != "M") continue;
    const auto pattern = unhex(field[1]);
    const auto flags = unhex(field[2]);
    const auto text = unhex(field[3]);
    CAPTURE(pattern);
    CAPTURE(flags);
    CAPTURE(text);
    const auto compiled = regex::compile(pattern, flags);
    REQUIRE(compiled.program);
    std::vector<int32_t> expected;
    if (!field[4].empty())
      for (const auto cell : fields(field[4], ',')) expected.push_back(number(cell));
    const auto all = regex::match(*compiled.program, text, 0, regex::Mode::All, budget());
    const auto actual = rows(all);
    CHECK(std::vector<int32_t>(actual.begin(), actual.end()) == expected);

    std::vector<int32_t> repeated;
    int32_t start = 0;
    while (static_cast<size_t>(start) <= text.size()) {
      const auto single = regex::match(*compiled.program, text, start, regex::Mode::First, budget());
      const auto one = rows(single);
      if (one.empty()) break;
      repeated.insert(repeated.end(), one.begin(), one.end());
      REQUIRE(one[2] >= start);
      start = one[2];
      if (one[1] == one[2]) {
        if (static_cast<size_t>(start) == text.size()) break;
        start += static_cast<int32_t>(utf8::sequenceLength(text, start));
      }
    }
    CHECK(repeated == expected);
  }
}

// spec: INTRINSIC-012(2)
TEST_CASE("regex Unicode properties in both match modes") {
  // The flag i leaves a property as it is. The script Garay is of Unicode 16, Sidetic of 17.
  struct Example { const char *pattern, *input; bool expected; };
  const Example cases[] = {
    {"^\\p{Lu}$", "É", true}, {"^\\p{Lu}$", "é", false}, {"^\\P{Lu}$", "é", true}, {"^\\P{Lu}$", "É", false},
    {"^[\\p{Nd}_]+$", "٣_5", true}, {"^[^\\p{L}]$", "ñ", false}, {"^[\\P{L}\\d]$", "ñ", false},
    {"^\\p{sc=Greek}+$", "αβγ", true}, {"^\\p{Script=Cyrillic}$", "α", false},
    {"^\\p{sc=Zyyy}$", "\u0301", false}, {"^\\p{sc=Zinh}$", "\u0301", true}, {"^\\p{scx=Zinh}$", "\u0301", false},
    {"^\\p{scx=Deva}$", "\u0964", true}, {"^\\p{sc=Deva}$", "\u0964", false},
    {"^\\p{sc=Gara}$", "\U00010D50", true}, {"^\\p{sc=Sidt}$", "\U00010940", true},
    {"^\\p{Emoji_Presentation}$", "😀", true}, {"^\\p{Any}$", "\U0010FFFF", true}, {"^\\p{Cn}$", "\U0010FFFF", true},
    {"^\\p{ASCII}$", "\x7f", true}, {"^\\p{ASCII}$", "\u0080", false}, {"^\\p{Bidi_M}$", "(", true},
    {"^\\p{CWKCF}$", "\u00ad", true}, {"^\\p{gc=Co}$", "\ue000", true}, {"^\\p{Assigned}$", "\u0378", false},
  };
  for (const auto& row : cases) {
    INFO(row.pattern);
    INFO(row.input);
    for (auto flags : {"", "u", "i", "iu"}) {
      const auto compiled = regex::compile(row.pattern, flags);
      REQUIRE(compiled.program);
      for (auto mode : {regex::Mode::First, regex::Mode::All}) {
        const auto actual = regex::match(*compiled.program, row.input, 0, mode, budget());
        CHECK((!rows(actual).empty()) == row.expected);
      }
    }
  }
}

// spec: INTRINSIC-012(3)
// spec: INTRINSIC-012(4)
TEST_CASE("regex lookarounds take linear work, their captures included") {
  // Every match of the third to the last has a capture that runs over the rest of the text, or over
  // all of the text before it.
  const auto n = std::string(4096, 'a');
  const auto twice = n + n;
  for (const auto pattern : {"(?=(a*)*b)a|a", "(?<=(a|aa)+)$", "a(?=(.*))", "(?<=(.*))a", "(?=(?=(a*))(a)*)a",
                             "(?:(?=(a*))a)*", "(?<!(?=a*b)a*)a?"}) {
    CAPTURE(pattern);
    for (const auto mode : {regex::Mode::First, regex::Mode::All}) {
      const auto small = visits(pattern, n, mode);
      CHECK(visits(pattern, twice, mode) * 10 <= small * 22);
    }
  }
}

// spec: INTRINSIC-012(6)
TEST_CASE("regex charges linear work and reserves its scratch before use") {
  const auto n = std::string(4096, 'a');
  const auto twice = n + n;
  for (const auto pattern : {"(a*)*b", "(a|aa)+$"}) {
    const auto small = visits(pattern, n, regex::Mode::First);
    CHECK(visits(pattern, twice, regex::Mode::First) * 10 <= small * 22);
  }
  const auto small = visits("[ac]*b|a", n + "d", regex::Mode::All);
  CHECK(visits("[ac]*b|a", twice + "d", regex::Mode::All) * 10 <= small * 22);

  const auto compiled = regex::compile("[ac]*b|a", "g");
  REQUIRE(compiled.program);
  BudgetLimits limits;
  limits.maxHeapBytes = 128;
  const auto tight = std::make_shared<AllocationBudget>(limits);
  try {
    regex::match(*compiled.program, n, 0, regex::Mode::All, tight);
    FAIL("scratch should exhaust the allocation budget");
  } catch (const TrapException& trap) {
    CHECK(trap.code == TrapCode::BudgetExhausted);
  }

  regex::Cache cache;
  metering::Meter work;
  const metering::Meter::Scope scope(&work);
  REQUIRE(cache.get("(a|aa)+$", "", budget()).program);
  const auto cold = work.used();
  REQUIRE(cache.get("(a|aa)+$", "", budget()).program);
  CHECK(cold == work.used() - cold);
}

namespace {

std::string ofUnits(std::u16string_view units) {
  std::string text;
  for (const auto unit : units) {
    std::string one;
    utf16::append(one, unit);
    text = utf16::joined(text, one);
  }
  return text;
}

// The spans of every match by units, as "0-1 3-4" with the groups after a slash and "-" for one that took no part.
std::string found(std::u16string_view pattern, std::string_view flags, std::u16string_view text, regex::Mode mode, int32_t start = 0) {
  const auto compiled = regex::compile(ofUnits(pattern), flags, regex::Reading::Units);
  if (!compiled.program) return "error " + std::to_string(static_cast<int>(compiled.error.code));
  const auto bytes = ofUnits(text);
  const auto result = regex::matchUnits(*compiled.program, {bytes, utf8::classify(bytes)}, start, mode, budget());
  const auto cells = rows(result);
  std::string out;
  if (cells.empty()) return out;
  const auto groups = static_cast<std::size_t>(result.cells[0]);
  for (std::size_t row = 0; row < cells.size(); row += 1 + 2 * groups) {
    CHECK(cells[row] == cells[row + 1]);
    if (!out.empty()) out += " ";
    for (std::size_t group = 0; group < groups; ++group) {
      if (group != 0) out += "/";
      const auto from = cells[row + 1 + 2 * group];
      out += from < 0 ? "-" : std::to_string(from) + "-" + std::to_string(cells[row + 2 + 2 * group]);
    }
  }
  return out;
}

} // namespace

// spec: INTRINSIC-014(2)
TEST_CASE("only a unit pattern takes the indices flag, once") {
  CHECK(found(u"(.)|(a)", "du", u"😀", regex::Mode::First) == "0-2/0-2/-");
  CHECK(found(u"a", "dgd", u"a", regex::Mode::First) == "error 2");
  CHECK(regex::compile("a", "d").error.code == regex::Error::Flag);
}

// spec: INTRINSIC-014(2)
TEST_CASE("a valid reference is distinguished from a syntax error before matching") {
  CHECK(found(u"\\1(a)", "u", u"", regex::Mode::First) == "error 3");
  CHECK(found(u"\\2(a)", "u", u"", regex::Mode::First) == "error 1");
  CHECK(found(u"(a)\\1(", "", u"", regex::Mode::First) == "error 1");
  CHECK(found(u"\\k<a>(?<a>x)", "u", u"", regex::Mode::First) == "error 3");
  CHECK(found(u"\\k<b>(?<a>x)", "", u"", regex::Mode::First) == "error 1");
  CHECK(found(u"[\\1]", "u", u"", regex::Mode::First) == "error 1");
}

// spec: INTRINSIC-014(2)
TEST_CASE("a pattern by units has ECMAScript's syntax") {
  struct Example { std::u16string_view pattern, text; std::string_view flags, expected; };
  const Example cases[] = {
    // spec: INTRINSIC-014(2). The ordinary grammar applies in both modes.
    {u"{", u"a{", "", "error 1"}, {u"}]", u"a}]", "", "error 1"}, {u"a{,2}", u"a{,2}", "", "error 1"}, {u"a{1", u"a{1", "", "error 1"},
    {u"a{2}", u"aaa", "", "0-2"}, {u"x{2,}", u"xxxx", "", "0-4"}, {u"\\-\\_\\e", u"-_e", "", "error 1"}, {u"[\\-\\B]+", u"B-", "", "error 1"},
    {u"[\\w-.]+", u"a-.", "", "error 1"}, {u"[a-\\d]+", u"-a1b", "", "error 1"}, {u"\\x4", u"x4", "", "error 1"}, {u"\\x41", u"A", "", "0-1"},
    {u"\\u{2}", u"uu", "", "error 1"}, {u"\\u{62}", u"b", "u", "0-1"}, {u"\\p{L}", u"p{L}", "", "error 1"}, {u"\\p{L}", u"b", "u", "0-1"},
    {u"\\k", u"k", "", "error 1"}, {u"\\cA", u"\1", "", "0-1"}, {u"\\c", u"\\c", "", "error 1"}, {u"[\\c1]", u"\x11", "", "error 1"},
    {u"(?=a)*b", u"b", "", "error 1"}, {u"(?=a)+a", u"ba", "", "error 1"}, {u"[]", u"a", "", ""}, {u"[^]", u"\n", "", "0-1"},
    {u"\\]\\{\\}", u"]{}", "", "0-3"}, {u"\\-\\!\\:", u"-!:", "", "0-3"}, {u"\\e", u"e", "", "error 1"},
    {u"\\é", u"é", "", "error 1"}, {u"\\01", u"", "", "error 1"}, {u"\\8", u"", "", "error 1"}, {u"[\\1]", u"", "", "error 1"},
    // With u the identity escape is narrower.
    {u"{", u"", "u", "error 1"}, {u"]", u"", "u", "error 1"}, {u"\\-", u"", "u", "error 1"}, {u"[\\w-a]", u"", "u", "error 1"},
    {u"(?=a)*", u"", "u", "error 1"}, {u"\\c", u"", "u", "error 1"}, {u"\\x4", u"", "u", "error 1"},
    // Errors in both, and what a matcher in linear time cannot do.
    {u"{1}", u"", "", "error 1"}, {u"a**", u"", "", "error 1"}, {u"(", u"", "", "error 1"}, {u"[b-a]", u"", "", "error 1"},
    {u"(?<=a)*", u"", "", "error 1"}, {u"(a)\\1", u"", "", "error 3"}, {u"(?<n>a)\\k<n>", u"", "", "error 3"}, {u"a", u"", "gg", "error 2"},
  };
  for (const auto& row : cases) {
    CAPTURE(ofUnits(row.pattern));
    CAPTURE(row.flags);
    CHECK(found(row.pattern, row.flags, row.text, regex::Mode::First) == row.expected);
  }
}

// spec: INTRINSIC-014(3)
TEST_CASE("a pattern by units folds case as ECMAScript does") {
  struct Example { std::u16string_view pattern, text; bool byUnit, byCodePoint; };
  const Example cases[] = {
    {u"a", u"A", true, true},           {u"[A-Z]", u"q", true, true},        {u"\u00e9", u"\u00c9", true, true},
    {u"\u03c3", u"\u03c2", true, true}, {u"\u0399", u"\u1fbe", true, true},  {u"\u0345", u"\u03b9", true, true},
    // The long s and the Kelvin sign have an ASCII uppercase or fold, which counts with the flag u alone.
    {u"s", u"\u017f", false, true},     {u"k", u"\u212a", false, true},      {u"\\w", u"\u017f", false, true},
    {u"\\W", u"\u017f", true, false},  {u"[^x]", u"X", false, false},       {u"\u2126", u"\u03c9", false, true},
    // The uppercase of the sharp s is two characters, and its capital folds to it.
    {u"\u00df", u"\u1e9e", false, true}, {u"\u1e9e", u"\u00df", false, true}, {u"\u1e61", u"\u1e9b", true, true},
    {u"\u0131", u"I", false, false},    {u"\u0130", u"i", false, false},
  };
  for (const auto& row : cases) {
    CAPTURE(ofUnits(row.pattern));
    CAPTURE(ofUnits(row.text));
    for (const auto mode : {regex::Mode::First, regex::Mode::All}) {
      CHECK(!found(row.pattern, "i", row.text, mode).empty() == row.byUnit);
      CHECK(!found(row.pattern, "iu", row.text, mode).empty() == row.byCodePoint);
    }
  }
  CHECK(found(u"\\P{Lu}", "u", u"A", regex::Mode::First).empty());
  CHECK(found(u"\\P{Lu}", "iu", u"A", regex::Mode::First) == "0-1");
  CHECK(found(u"\\b", "iu", u"-\u017f", regex::Mode::First) == "1-1");
  CHECK(found(u"\\b", "i", u"-\u017f", regex::Mode::First).empty());
}

// spec: INTRINSIC-014(4)
TEST_CASE("a match by units gives its places in units") {
  // Two cats, a letter, and a high half alone.
  const std::u16string text = u"\xd83d\xdc31\xd83d\xdc31\u00e9\xd83d";
  CHECK(found(u"\u00e9", "", text, regex::Mode::First) == "4-5");
  CHECK(found(u"\u00e9", "u", text, regex::Mode::First) == "4-5");
  // One unit without the flag u, and one character with it.
  CHECK(found(u".", "g", text, regex::Mode::All) == "0-1 1-2 2-3 3-4 4-5 5-6");
  CHECK(found(u".", "gu", text, regex::Mode::All) == "0-2 2-4 4-5 5-6");
  CHECK(found(u"", "g", text, regex::Mode::All) == "0-0 1-1 2-2 3-3 4-4 5-5 6-6");
  CHECK(found(u"", "gu", text, regex::Mode::All) == "0-0 2-2 4-4 5-5 6-6");
  CHECK(found(u"[\xd83d\xdc31]", "g", text, regex::Mode::All) == "0-1 1-2 2-3 3-4 5-6");
  CHECK(found(u"[\xd83d\xdc31]", "gu", text, regex::Mode::All) == "0-2 2-4");
  CHECK(found(u"\xd83d", "g", text, regex::Mode::All) == "0-1 2-3 5-6");
  CHECK(found(u"\xd83d", "gu", text, regex::Mode::All) == "5-6");
  CHECK(found(u"\\ud83d\\udc31", "g", text, regex::Mode::All) == "0-2 2-4");
  CHECK(found(u"\\ud83d\\udc31", "gu", text, regex::Mode::All) == "0-2 2-4");
  CHECK(found(u"\\ud83d", "gu", text, regex::Mode::All) == "5-6");
  CHECK(found(u"(\xdc31)(?=(\xd83d))|(x)", "g", text, regex::Mode::All) == "1-2/1-2/2-3/-");
  CHECK(found(u"(?<=(\xdc31))\u00e9", "", text, regex::Mode::First) == "4-5/3-4");
  // A start inside a pair is a place of its own only without the flag u.
  CHECK(found(u".", "y", text, regex::Mode::First, 1) == "1-2");
  CHECK(found(u".", "uy", text, regex::Mode::First, 1) == "0-2");
  CHECK(found(u"$", "", text, regex::Mode::First, 6) == "6-6");
  CHECK_THROWS(found(u"a", "", text, regex::Mode::First, 7));
  CHECK_THROWS(found(u"a", "", text, regex::Mode::First, -1));
}

// spec: INTRINSIC-014(4)
TEST_CASE("the places of matches in a long text are those of its units") {
  std::u16string text;
  std::string expected;
  for (int i = 0; i < 300; ++i) {
    text += i % 3 == 0 ? u"\xd83d\xdc31" : i % 3 == 1 ? u"\u4e2d" : u"\u00e9b";
    if (i % 3 == 2) expected += (expected.empty() ? "" : " ") + std::to_string(text.size() - 1) + "-" + std::to_string(text.size());
  }
  CHECK(found(u"b", "g", text, regex::Mode::All) == expected);
  CHECK(found(u"b", "gu", text, regex::Mode::All) == expected);
}
