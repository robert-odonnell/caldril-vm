#include "regex.h"
#include "unicode_case.h"
#include "unicode_properties.h"

#include "runtime/vm/utf8_text.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace caldril::vm::regex {
namespace {

constexpr int32_t kLimit = 4096;
constexpr int32_t kDepth = 128;
constexpr char32_t kEnd = 0x110000;
constexpr std::string_view kFlags = "gimsuy";

enum Flag { Global = 1, IgnoreCase = 2, Multiline = 4, DotAll = 8, Unicode = 16, Sticky = 32, ByUnits = 64 };

void work(uint64_t units) {
  PreparationWork::debit(units);
  metering::work(units);
}

// A text of Reading::Units has been classified before. In it half of a pair is a sequence of three bytes.
struct Subject {
  std::string_view bytes;
  bool known = false;

  std::size_t size() const { return bytes.size(); }
  bool empty() const { return bytes.empty(); }
  char operator[](std::size_t at) const { return bytes[at]; }
};

char32_t decode(const Subject& text, uint32_t& offset) {
  if (offset == text.size()) return kEnd;
  const auto width = text.known ? utf8::knownSequenceLength(static_cast<uint8_t>(text[offset])) : utf8::sequenceLength(text.bytes, offset);
  if (width == 0) throw TrapException(0, TrapCode::InvalidString, utf8::kIllFormed);
  const auto first = static_cast<uint8_t>(text[offset++]);
  if (width == 1) return first;
  char32_t value = first & (0x7f >> width);
  for (std::size_t i = 1; i < width; ++i)
    value = (value << 6) | (static_cast<uint8_t>(text[offset++]) & 0x3f);
  return value;
}

uint32_t previousByte(const Subject& text, uint32_t offset) {
  if (offset != 0) {
    --offset;
    for (int count = 0; count < 3 && offset > 0 &&
         utf8::isContinuation(static_cast<uint8_t>(text[offset])); ++count) --offset;
  }
  return offset;
}

bool digit(char32_t cp) { return cp >= U'0' && cp <= U'9'; }
bool word(char32_t cp) {
  return digit(cp) || cp == U'_' || (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z');
}
bool space(char32_t cp) {
  return (cp >= 9 && cp <= 13) || cp == 0x20 || cp == 0xa0 || cp == 0x1680 ||
         (cp >= 0x2000 && cp <= 0x200a) || cp == 0x2028 || cp == 0x2029 ||
         cp == 0x202f || cp == 0x205f || cp == 0x3000 || cp == 0xfeff;
}
bool line(char32_t cp) { return cp == U'\r' || cp == U'\n' || cp == 0x2028 || cp == 0x2029; }

// With the flags i and u, ECMAScript counts the long s and the Kelvin sign as s and k.
bool foldedWord(char32_t cp, bool unicode) { return word(cp) || (unicode && (cp == 0x17f || cp == 0x212a)); }

enum class Op { Accept, Set, Dot, Split, Save, Clear, Begin, End, Boundary, NonBoundary, Progress, Look };
enum class Term { Range, Digit, Word, Space, Category, Script, Extensions, Binary };

struct Member {
  Term kind;
  char32_t first = 0, last = 0;  // A property has its value in first.
  bool negate = false;

  // INTRINSIC-014(3): whether the member has the character in any spelling that counts as the same.
  bool matches(char32_t cp, std::span<const int32_t> spellings, bool unicode) const {
    if (kind == Term::Word) return foldedWord(cp, unicode) != negate;
    return std::any_of(spellings.begin(), spellings.end(), [&](int32_t one) { return one >= 0 && matches(static_cast<char32_t>(one), false); });
  }

  bool matches(char32_t cp, bool fold) const {
    switch (kind) {
      case Term::Digit: return digit(cp) != negate;
      case Term::Word: return word(cp) != negate;
      case Term::Space: return space(cp) != negate;
      case Term::Category: return unicode::inCategory(cp, first) != negate;
      case Term::Script: return unicode::inScript(cp, first) != negate;
      case Term::Extensions: return unicode::inScriptExtensions(cp, first) != negate;
      case Term::Binary: return unicode::inBinary(cp, first) != negate;
      case Term::Range: {
        return (first <= cp && cp <= last) ||
               (fold && unicode::foldedRange(cp, first, last));
      }
    }
    return false;
  }
};

struct Set {
  std::vector<Member> members;
  bool negate = false;
};

struct Instruction {
  Op op;
  int32_t out = -1, other = -1, arg = 0;
};

enum class Kind { Empty, Cat, Alt, Repeat, Group, Atom, Look };
struct Node {
  Kind kind;
  int32_t left = 0, right = 0;
  int32_t firstGroup = 0, afterGroup = 0;
  int32_t minimum = 0, maximum = 0;
  bool lazy = false;
  Op op = Op::Accept;
  int32_t arg = 0;
};

#include "regex_identifiers.inc"

struct Name {
  int32_t group;
  std::u32string value;
};

// INTRINSIC-012(3): the instructions [first, last) are one machine that is entered at entry. The
// machine of a lookbehind reads the text backwards from its position.
struct Segment {
  int32_t first = 0, last = 0, entry = -1;
  bool backward = false;

  int32_t size() const { return last - first; }
  std::size_t words() const { return (static_cast<std::size_t>(size()) + 63) / 64; }
};

struct Lookaround {
  Segment segment;
  bool negate = false;
  int32_t firstGroup = 0, afterGroup = 0;

  // A negative lookaround never leaves a capture.
  bool captures() const { return !negate && firstGroup < afterGroup; }
};

} // namespace

struct Program {
  std::vector<Set> sets;
  std::vector<Lookaround> looks;  // An inner lookaround stands before the one around it.
  Segment main;
  std::vector<Instruction> code;
  std::vector<Name> names;
  std::vector<int32_t> reverseHeads;
  struct Edge { int32_t from, next; };
  std::vector<Edge> reverseEdges;
  int32_t groups = 1;
  uint8_t flags = 0;
};

namespace {

// INTRINSIC-012(2): the budget counts every expanded instruction, including
// its progress variants, and every character class member.
class Compiler {
public:
  Compiler(std::string_view pattern, uint64_t& units, bool metered, Reading reading)
      : pattern_{pattern, reading == Reading::Units}, units_(units), metered_(metered), byUnits_(reading == Reading::Units) {}

  void run(Program& program, std::string_view flags) {
    program_ = &program;
    uint32_t at = 0, index = 0;
    while (at < flags.size()) {
      tick(1);
      const auto cp = decode({flags}, at);
      // spec: INTRINSIC-014(2)
      // d exposes the spans we already return. Keep it separate from ByUnits.
      const auto slot = byUnits_ && cp == 'd' ? 7 : cp < 128 ? kFlags.find(static_cast<char>(cp)) : kFlags.npos;
      if (slot == kFlags.npos || (program.flags & (1 << slot))) throw Diagnostic{Error::Flag, index};
      program.flags |= static_cast<uint8_t>(1 << slot);
      ++index;
    }
    if (pattern_.size() > 4 * kLimit) fail(Error::Limit);
    if (byUnits_) {
      program.flags |= ByUnits;
      unitAtoms_ = !(program.flags & Unicode);
    }
    if (unitAtoms_) {
      split_ = utf16::split({pattern_.bytes, utf8::classify(pattern_.bytes)});
      pattern_.bytes = split_;
    }
    const auto tree = alternatives(0);
    if (peek() != kEnd) fail();
    // spec: INTRINSIC-014(2)
    // A dynamic constructor must distinguish bad syntax from a valid pattern
    // the linear matcher cannot run. References may name later captures.
    if (unsupported_) {
      if (highest_ >= program.groups) fail();
      for (const auto& name : references_) {
        if (std::none_of(program.names.begin(), program.names.end(), [&](const Name& n) {
              tick(1);
              if (name.size() != n.value.size()) return false;
              tick(name.size());
              return name == n.value;
            })) fail();
      }
      throw Diagnostic{Error::Backreference, unsupported_};
    }
    // A lookaround inside a counted repetition is one machine, however many copies refer to it.
    for (std::size_t i = 0; i < program.looks.size(); ++i) {
      auto& segment = program.looks[i].segment;
      backward_ = segment.backward;
      segment.first = static_cast<int32_t>(program.code.size());
      const auto accept = emit(Op::Accept, 0);
      segment.entry = build(bodies_[i], accept, 0, 0);
      segment.last = static_cast<int32_t>(program.code.size());
    }
    backward_ = false;
    program.main.first = static_cast<int32_t>(program.code.size());
    const auto done = emit(Op::Accept, 0);
    const auto end = emit(Op::Save, 0, done, 1);
    const auto body = build(tree, end, 0, 0);
    program.main.entry = emit(Op::Save, 0, body, 0);
    program.main.last = static_cast<int32_t>(program.code.size());
    makeReverseEdges();
  }

private:
  Subject pattern_;
  uint64_t& units_;
  bool metered_;
  bool byUnits_;
  bool unitAtoms_ = false;  // Without u, each half of a pair is an atom.
  uint32_t unsupported_ = 0;
  int32_t highest_ = 0;
  std::vector<std::u32string> references_;
  std::string split_;
  Program* program_ = nullptr;
  std::vector<Node> nodes_;
  std::vector<int32_t> bodies_;
  bool backward_ = false;
  uint32_t offset_ = 0, position_ = 0;
  int32_t expanded_ = 0, visits_ = 0, nextDisjunction_ = 0;
  using Branch = std::pair<int32_t, int32_t>;
  std::vector<Branch> branches_;
  std::vector<std::vector<Branch>> nameBranches_;

  void tick(uint64_t count) {
    units_ += count;
    if (metered_) work(count);
  }

  [[noreturn]] void fail(Error error = Error::Syntax) const { throw Diagnostic{error, position_}; }

  char32_t peek() const {
    auto offset = offset_;
    return decode(pattern_, offset);
  }

  char32_t take() {
    tick(1);
    const auto cp = decode(pattern_, offset_);
    if (cp != kEnd) ++position_;
    return cp;
  }

  bool eat(char32_t ch) {
    if (peek() != ch) return false;
    take();
    return true;
  }

  void expect(char32_t ch) { if (!eat(ch)) fail(); }

  // The character that stands so many after the next one. Only ASCII is looked for with it.
  char ahead(uint32_t count) const { return offset_ + count < pattern_.size() ? pattern_[offset_ + count] : '\0'; }

  void weight(int32_t size) {
    tick(size);
    if (size > kLimit - expanded_) fail(Error::Limit);
    expanded_ += size;
  }

  int32_t append(Node node) {
    tick(1);
    if (nodes_.size() == kLimit) fail(Error::Limit);
    nodes_.push_back(node);
    return static_cast<int32_t>(nodes_.size() - 1);
  }

  int32_t pair(Kind kind, int32_t left, int32_t right) {
    return append({kind, left, right, nodes_[left].firstGroup, nodes_[right].afterGroup});
  }

  int32_t empty() {
    return append({Kind::Empty, 0, 0, program_->groups, program_->groups});
  }

  using Pieces = std::array<int32_t, 13>;

  void insert(Pieces& pieces, Kind kind, int32_t node) {
    for (auto& piece : pieces) {
      tick(1);
      if (piece < 0) {
        piece = node;
        return;
      }
      node = pair(kind, piece, node);
      piece = -1;
    }
    fail(Error::Limit);
  }

  int32_t finish(const Pieces& pieces, Kind kind) {
    int32_t result = -1;
    for (auto it = pieces.rbegin(); it != pieces.rend(); ++it) {
      tick(1);
      if (*it >= 0) result = result < 0 ? *it : pair(kind, result, *it);
    }
    return result < 0 ? empty() : result;
  }

  int32_t alternatives(int depth) {
    Pieces pieces;
    pieces.fill(-1);
    branches_.emplace_back(nextDisjunction_++, 0);
    insert(pieces, Kind::Alt, sequence(depth));
    while (eat(U'|')) {
      ++branches_.back().second;
      insert(pieces, Kind::Alt, sequence(depth));
    }
    branches_.pop_back();
    return finish(pieces, Kind::Alt);
  }

  int32_t sequence(int depth) {
    Pieces pieces;
    pieces.fill(-1);
    for (;;) {
      const auto cp = peek();
      if (cp == kEnd || cp == U'|' || cp == U')') return finish(pieces, Kind::Cat);
      insert(pieces, Kind::Cat, quantified(depth));
    }
  }

  int32_t number() {
    if (!digit(peek())) fail();
    int32_t value = 0;
    while (digit(peek())) {
      const auto digitValue = static_cast<int32_t>(take() - U'0');
      value = std::min(kLimit + 1, value * 10 + digitValue);
    }
    return value;
  }

  int32_t quantified(int depth) {
    const auto inner = atom(depth);
    int32_t minimum = 0, maximum = -1;
    if (eat(U'*')) {}
    else if (eat(U'+')) minimum = 1;
    else if (eat(U'?')) maximum = 1;
    else if (eat(U'{')) {
      minimum = number();
      maximum = minimum;
      if (eat(U',')) maximum = digit(peek()) ? number() : -1;
      expect(U'}');
      if (maximum != -1 && minimum > maximum) fail();
      if (minimum > kLimit || maximum > kLimit) fail(Error::Limit);
    } else return inner;
    const auto &child = nodes_[inner];
    if (child.kind == Kind::Look) fail();
    if (child.kind == Kind::Atom && (child.op == Op::Begin || child.op == Op::End ||
        child.op == Op::Boundary || child.op == Op::NonBoundary)) fail();
    return append({Kind::Repeat, inner, 0, child.firstGroup, child.afterGroup,
                   minimum, maximum, eat(U'?')});
  }

  int32_t atomOp(Op op, int32_t arg = 0) {
    return append({Kind::Atom, 0, 0, program_->groups, program_->groups, 0, 0, false, op, arg});
  }

  int32_t setAtom(Set set) {
    const auto slot = static_cast<int32_t>(program_->sets.size());
    program_->sets.push_back(std::move(set));
    return atomOp(Op::Set, slot);
  }

  void addMember(Set& set, Member member) {
    weight(1);
    set.members.push_back(member);
  }

  int32_t atom(int depth) {
    const auto cp = take();
    switch (cp) {
      case U'(': return group(depth);
      case U'[': return characterClass();
      case U'.': return atomOp(Op::Dot);
      case U'^': return atomOp(Op::Begin);
      case U'$': return atomOp(Op::End);
      case U'{': case U'}': case U']':
      case U'*': case U'+': case U'?': fail();
      default: {
        Set set;
        if (cp == U'\\') {
          if (eat(U'b')) return atomOp(Op::Boundary);
          if (eat(U'B')) return atomOp(Op::NonBoundary);
          addMember(set, escape(false));
        } else {
          return setAtom(single(cp));
        }
        return setAtom(std::move(set));
      }
    }
  }

  Set single(char32_t cp) {
    Set set;
    addMember(set, {Term::Range, cp, cp});
    return set;
  }

  int32_t group(int depth) {
    if (depth == kDepth) fail(Error::Limit);
    const auto first = program_->groups;
    int32_t capture = -1;
    if (!eat(U'?')) capture = program_->groups++;
    else if (eat(U'<')) {
      if (peek() == U'=' || peek() == U'!') return lookaround(depth, true);
      capture = program_->groups++;
      addName(capture);
    } else if (!eat(U':')) {
      if (peek() == U'=' || peek() == U'!') return lookaround(depth, false);
      fail();
    }
    const auto body = alternatives(depth + 1);
    expect(U')');
    return append({Kind::Group, body, 0, first, program_->groups, 0, 0, false, Op::Save, capture});
  }

  int32_t lookaround(int depth, bool backward) {
    const bool negate = take() == U'!';
    const auto first = program_->groups;
    const auto body = alternatives(depth + 1);
    expect(U')');
    const auto look = static_cast<int32_t>(program_->looks.size());
    program_->looks.push_back({{0, 0, -1, backward}, negate, first, program_->groups});
    bodies_.push_back(body);
    return append({Kind::Look, 0, 0, first, program_->groups, 0, 0, false, Op::Look, look});
  }

  bool isIdentifier(char32_t cp, bool first) {
    const auto ranges = first ? std::span<const char32_t>(idStart) : std::span<const char32_t>(idPart);
    std::size_t low = 0, high = ranges.size() / 2;
    while (low < high) {
      tick(1);
      const auto middle = (low + high) / 2;
      if (ranges[2 * middle + 1] < cp) low = middle + 1;
      else high = middle;
    }
    return low < ranges.size() / 2 && ranges[2 * low] <= cp;
  }

  bool distinctBranches(std::span<const Branch> left) {
    std::size_t i = 0, j = 0;
    while (i < left.size() && j < branches_.size()) {
      tick(1);
      if (left[i].first < branches_[j].first) ++i;
      else if (branches_[j].first < left[i].first) ++j;
      else if (left[i++].second != branches_[j++].second) return true;
    }
    return false;
  }

  std::u32string groupName() {
    std::u32string spelling;
    while (peek() != U'>' && peek() != kEnd) {
      auto cp = take();
      if (cp == U'\\') {
        expect(U'u');
        cp = unicodeEscape(true);
      } else if (unitAtoms_ && utf16::isHigh(static_cast<int32_t>(cp)) && utf16::isLow(static_cast<int32_t>(peek()))) {
        cp = 0x10000 + ((cp - 0xd800) << 10) + (take() - 0xdc00);
      }
      if (!isIdentifier(cp, spelling.empty())) fail();
      weight(1);
      spelling.push_back(cp);
    }
    if (spelling.empty()) fail();
    expect(U'>');
    return spelling;
  }

  void addName(int32_t group) {
    auto spelling = groupName();
    for (std::size_t n = 0; n < program_->names.size(); ++n) {
      const auto& prior = program_->names[n].value;
      tick(1);
      if (prior.size() != spelling.size()) continue;
      tick(prior.size());
      if (prior == spelling && !distinctBranches(nameBranches_[n])) fail();
    }
    tick(branches_.size());
    nameBranches_.push_back(branches_);
    program_->names.push_back({group, std::move(spelling)});
  }

  int32_t characterClass() {
    Set set;
    set.negate = eat(U'^');
    while (!eat(U']')) {
      if (peek() == kEnd) fail();
      auto member = classMember();
      if (eat(U'-')) {
        if (peek() == U']') {
          addMember(set, member);
          member = {Term::Range, U'-', U'-'};
        } else {
          const auto last = classMember();
          if (member.kind != Term::Range || last.kind != Term::Range || member.first > last.last) fail();
          member.last = last.last;
        }
      }
      addMember(set, member);
    }
    return setAtom(std::move(set));
  }

  Member classMember() {
    const auto cp = take();
    if (cp == kEnd) fail();
    return cp == U'\\' ? escape(true) : Member{Term::Range, cp, cp};
  }

  char32_t hexadecimal(int exact) {
    char32_t value = 0;
    int count = 0;
    while (exact == 0 || count < exact) {
      const auto ch = peek();
      int nibble;
      if (digit(ch)) nibble = static_cast<int>(ch - U'0');
      else if (ch >= U'a' && ch <= U'f') nibble = static_cast<int>(ch - U'a' + 10);
      else if (ch >= U'A' && ch <= U'F') nibble = static_cast<int>(ch - U'A' + 10);
      else break;
      take();
      ++count;
      value = (value << 4) | nibble;
      if (value >= kEnd) fail(Error::Unicode);
    }
    if (count == 0 || (exact != 0 && count != exact)) fail();
    return value;
  }

  char32_t unicodeEscape(bool whole) {
    if (whole && eat(U'{')) {
      const auto cp = hexadecimal(0);
      expect(U'}');
      return cp;
    }
    const auto cp = hexadecimal(4);
    if (whole && cp >= 0xd800 && cp <= 0xdbff && pattern_.size() - offset_ >= 6 &&
        pattern_[offset_] == '\\' && pattern_[offset_ + 1] == 'u' &&
        (pattern_[offset_ + 2] == 'd' || pattern_[offset_ + 2] == 'D') &&
        std::string_view("cdefCDEF").find(pattern_[offset_ + 3]) != std::string_view::npos) {
      expect(U'\\');
      expect(U'u');
      return 0x10000 + ((cp - 0xd800) << 10) + (hexadecimal(4) - 0xdc00);
    }
    return cp;
  }

  std::string_view propertyWord() {
    const auto begin = offset_;
    while (word(peek())) take();
    return pattern_.bytes.substr(begin, offset_ - begin);
  }

  // INTRINSIC-012(2): the flag i does not change what a property matches, as with \w.
  Member property(bool negate) {
    expect(U'{');
    const auto name = propertyWord();
    const unicode::PropertyName* found = nullptr;
    if (eat(U'=')) {
      const auto value = propertyWord();
      if (name.empty() || value.empty()) fail();
      expect(U'}');
      tick(16);
      if (name == "gc" || name == "General_Category") {
        found = unicode::named(unicode::PropertyNames, value);
        if (found && found->kind != unicode::PropertyKind::Category) found = nullptr;
        // Any and Assigned stand alone. They are no values of General_Category.
        if (value == "Any" || value == "Assigned") found = nullptr;
      } else if (name == "sc" || name == "Script" || name == "scx" || name == "Script_Extensions") {
        found = unicode::named(unicode::ScriptNames, value);
        if (found) return {name == "sc" || name == "Script" ? Term::Script : Term::Extensions, found->value, 0, negate};
      }
    } else {
      if (name.empty()) fail();
      expect(U'}');
      tick(16);
      found = unicode::named(unicode::PropertyNames, name);
    }
    if (!found) fail(Error::Property);
    return {found->kind == unicode::PropertyKind::Category ? Term::Category : Term::Binary, found->value, 0, negate};
  }

  Member escape(bool inClass) {
    auto cp = take();
    switch (cp) {
      case U'd': case U'D': return {Term::Digit, 0, 0, cp == U'D'};
      case U'w': case U'W': return {Term::Word, 0, 0, cp == U'W'};
      case U's': case U'S': return {Term::Space, 0, 0, cp == U'S'};
      case U'n': cp = U'\n'; break;
      case U'r': cp = U'\r'; break;
      case U't': cp = U'\t'; break;
      case U'f': cp = U'\f'; break;
      case U'v': cp = U'\v'; break;
      case U'b': cp = U'\b'; break;
      case U'0':
        if (digit(peek())) {
          if (!byUnits_) fail(Error::Backreference);
          fail();
        }
        cp = 0;
        break;
      case U'x':
        cp = hexadecimal(2);
        break;
      case U'u':
        cp = unicodeEscape(!unitAtoms_);
        break;
      case U'p': case U'P':
        if (unitAtoms_) fail();
        return property(cp == U'P');
      case U'k':
        if (!byUnits_) fail(Error::Backreference);
        if (inClass) fail();
        if (!unsupported_) unsupported_ = position_;
        expect(U'<');
        references_.push_back(groupName());
        cp = 0;
        break;
      case U'c':
        if (byUnits_) {
          const auto next = static_cast<char32_t>(static_cast<uint8_t>(ahead(0)));
          if (word(next) && !digit(next) && next != U'_') {
            cp = take() % 32;
            break;
          }
        }
        fail();
      default:
        if (digit(cp)) {
          if (!byUnits_) fail(Error::Backreference);
          if (!unsupported_) unsupported_ = position_;
          if (inClass) fail();
          --offset_;
          --position_;
          highest_ = std::max(highest_, number());
          // Only the parser sees this atom. No program is built for it.
          cp = 0;
          break;
        }
        // spec: INTRINSIC-014(2). Without u, identity escapes
        // admit non-identifier characters, including punctuation.
        if (unitAtoms_ && cp != kEnd && !isIdentifier(cp, false)) break;
        if (cp >= 128 || (std::string_view("^$\\.*+?()[]{}|/").find(static_cast<char>(cp)) ==
                            std::string_view::npos && !(inClass && cp == U'-'))) fail();
    }
    return {Term::Range, cp, cp};
  }

  int32_t emit(Op op, int depth, int32_t out = -1, int32_t arg = 0, int32_t other = -1) {
    weight((depth + 1) * (op == Op::Set ? 1 + static_cast<int32_t>(program_->sets[arg].members.size()) : 1));
    const auto begin = static_cast<int32_t>(program_->code.size());
    for (int i = 0; i <= depth; ++i) {
      Instruction inst{op, out < 0 ? -1 : out + i, other < 0 ? -1 : other + i, arg};
      if (op == Op::Set || op == Op::Dot) inst.out = out;
      if (op == Op::Progress) inst.out = i == 0 ? out : -1;
      program_->code.push_back(inst);
    }
    return begin;
  }

  int32_t clear(const Node& node, int32_t target, int depth) {
    for (int32_t group = node.afterGroup - 1; group >= node.firstGroup; --group) {
      target = emit(Op::Clear, depth, target, 2 * group + 1);
      target = emit(Op::Clear, depth, target, 2 * group);
    }
    return target;
  }

  int32_t build(int32_t id, int32_t next, int depth, int recursion) {
    tick(1);
    if (recursion == 512 || ++visits_ > 4 * kLimit) fail(Error::Limit);
    const auto& node = nodes_[id];
    switch (node.kind) {
      case Kind::Empty: return next;
      case Kind::Cat: {
        const auto rest = build(backward_ ? node.left : node.right, next, depth, recursion + 1);
        return build(backward_ ? node.right : node.left, rest, depth, recursion + 1);
      }
      case Kind::Alt: {
        const auto lhs = build(node.left, next, depth, recursion + 1);
        const auto rhs = build(node.right, next, depth, recursion + 1);
        return emit(Op::Split, depth, lhs, 0, rhs);
      }
      case Kind::Group: {
        if (node.arg < 0) return build(node.left, next, depth, recursion + 1);
        const auto end = emit(Op::Save, depth, next, 2 * node.arg + !backward_);
        const auto body = build(node.left, end, depth, recursion + 1);
        return emit(Op::Save, depth, body, 2 * node.arg + backward_);
      }
      case Kind::Look:
      case Kind::Atom: return emit(node.op, depth, next, node.arg);
      case Kind::Repeat: {
        const int optional = node.maximum < 0 ? 1 : node.maximum - node.minimum;
        int32_t tail = next;
        for (int i = 0; i < optional; ++i) {
          const auto branch = emit(Op::Split, depth);
          const auto check = emit(Op::Progress, depth + 1, node.maximum < 0 ? branch : tail);
          const auto body = clear(node, build(node.left, check, depth + 1, recursion + 1), depth + 1);
          for (int z = 0; z <= depth; ++z) {
            auto& inst = program_->code[branch + z];
            inst.out = node.lazy ? next + z : body + z + 1;
            inst.other = node.lazy ? body + z + 1 : next + z;
          }
          tail = branch;
        }
        for (int i = 0; i < node.minimum; ++i)
          tail = clear(node, build(node.left, tail, depth, recursion + 1), depth);
        return tail;
      }
    }
    return next;
  }

  void makeReverseEdges() {
    const auto size = static_cast<int32_t>(program_->code.size());
    tick(size);
    program_->reverseHeads.assign(size, -1);
    auto add = [&](int32_t from, int32_t target) {
      if (target < 0) return;
      const auto edge = static_cast<int32_t>(program_->reverseEdges.size());
      program_->reverseEdges.push_back({from, program_->reverseHeads[target]});
      program_->reverseHeads[target] = edge;
      tick(1);
    };
    for (int32_t i = 0; i < size; ++i) {
      const auto& inst = program_->code[i];
      if (inst.op == Op::Set || inst.op == Op::Dot) continue;
      add(i, inst.out);
      add(i, inst.other);
    }
  }
};

Compiled compileProgram(std::string_view pattern, std::string_view flags, bool metered, Reading reading) {
  Compiled result;
  auto program = std::make_shared<Program>();
  try {
    Compiler(pattern, result.work, metered, reading).run(*program, flags);
    result.program = std::move(program);
  } catch (Diagnostic diagnostic) {
    result.error = diagnostic;
  }
  return result;
}

} // namespace

Compiled compile(std::string_view pattern, std::string_view flags, Reading reading) {
  return compileProgram(pattern, flags, false, reading);
}

Compiled Cache::get(std::string_view pattern, std::string_view flags,
                    const std::shared_ptr<AllocationBudget>& budget, Reading reading) {
  // INTRINSIC-012(6): reserve the same compilation storage and debit the same
  // work on a cache hit. Entries are bounded and contain no guest handles.
  work(4 * (pattern.size() + flags.size() + 1));
  uint64_t expansion = 1, nesting = 1;
  if (pattern.size() <= 4 * kLimit) {
    for (const auto ch : pattern) {
      if (ch == '+') expansion = std::min<uint64_t>(kLimit, expansion * 2);
      else if (ch == '{') expansion = kLimit;
      if (ch == '(' || ch == '*' || ch == '?' || ch == '+') ++nesting;
    }
  }
  const auto base = std::min<uint64_t>(kLimit, pattern.size());
  const uint64_t bound = 512 + 192 * base + 96 * std::min<uint64_t>(kLimit, (4 * base + 3) * expansion * nesting);
  MemoryCharge compileScratch(budget, bound);
  for (const auto& entry : entries_) {
    if (!entry.compiled.program || entry.pattern.size() != pattern.size() || entry.flags.size() != flags.size()) continue;
    if (entry.reading == reading && entry.pattern == pattern && entry.flags == flags) {
      work(entry.compiled.work);
      return entry.compiled;
    }
  }
  auto result = compileProgram(pattern, flags, true, reading);
  if (result.program) {
    auto& entry = entries_[next_++ % entries_.size()];
    entry = {std::string(pattern), std::string(flags), reading, result};
  }
  return result;
}

namespace {

struct Position {
  uint32_t byte, next;
  int32_t index;
  char32_t before, after;
};

Position at(const Subject& text, uint32_t byte, int32_t index) {
  work(1);
  auto next = byte;
  auto previous = previousByte(text, byte);
  const auto before = byte == 0 ? kEnd : decode(text, previous);
  if (byte != 0 && previous != byte)
    throw TrapException(0, TrapCode::InvalidString, utf8::kNotABoundary);
  const auto after = decode(text, next);
  return {byte, next, index, before, after};
}

Position advance(const Subject& text, Position pos) {
  work(1);
  auto next = pos.next;
  const auto after = decode(text, next);
  return {pos.next, next, pos.index + 1, pos.after, after};
}

Position retreat(const Subject& text, Position pos) {
  return at(text, previousByte(text, pos.byte), pos.index - 1);
}

// Whether each lookaround holds at each byte offset that starts a code point, or ends the text.
class Answers {
public:
  Answers(const Program& program, const Subject& text, const std::shared_ptr<AllocationBudget>& budget);

  bool holds(int32_t look, uint32_t byte) const {
    return (bits_[look * words_ + byte / 64] >> (byte % 64)) & 1;
  }

private:
  std::size_t words_;
  MemoryCharge charge_;
  std::vector<uint64_t> bits_;
};

bool isWord(const Program& program, char32_t cp) {
  return foldedWord(cp, (program.flags & ByUnits) && (program.flags & IgnoreCase) && (program.flags & Unicode));
}

bool enabled(const Program& program, const Instruction& inst, Position pos, const Answers& answers) {
  switch (inst.op) {
    case Op::Begin: return pos.before == kEnd || ((program.flags & Multiline) && line(pos.before));
    case Op::End: return pos.after == kEnd || ((program.flags & Multiline) && line(pos.after));
    case Op::Boundary: return isWord(program, pos.before) != isWord(program, pos.after);
    case Op::NonBoundary: return isWord(program, pos.before) == isWord(program, pos.after);
    case Op::Look: return answers.holds(inst.arg, pos.byte);
    default: return true;
  }
}

bool consumes(const Program& program, const Instruction& inst, char32_t cp) {
  if (cp == kEnd) return false;
  if (inst.op == Op::Dot) return (program.flags & DotAll) || !line(cp);
  const auto& set = program.sets[inst.arg];
  if ((program.flags & ByUnits) && (program.flags & IgnoreCase)) {
    const bool unicode = program.flags & Unicode;
    const auto spellings = unicode::spellings(static_cast<int32_t>(cp), !unicode);
    work(4);
    for (const auto& member : set.members) {
      work(member.kind < Term::Category ? 1 : 64);
      if (member.matches(cp, spellings, unicode)) return !set.negate;
    }
    return set.negate;
  }
  for (const auto& member : set.members) {
    work(member.kind < Term::Category ? 1 : 16);  // A property takes a binary search.
    if (member.matches(cp, program.flags & IgnoreCase)) return !set.negate;
  }
  return set.negate;
}

// The slot that an instruction assigns, and its value there. A lookaround that captures marks the
// first slot of its groups with its position: resolveLookarounds puts the captures there.
struct Assignment { int32_t slot = -1, value = -1; };

Assignment assignment(const Program& program, const Instruction& inst, Position pos) {
  switch (inst.op) {
    case Op::Save: return {inst.arg, static_cast<int32_t>(pos.byte)};
    case Op::Clear: return {inst.arg, -1};
    case Op::Look:
      if (program.looks[inst.arg].captures())
        return {2 * program.looks[inst.arg].firstGroup, static_cast<int32_t>(pos.byte)};
      return {};
    default: return {};
  }
}

class Writer {
public:
  Writer(const Program& program, bool whole, const std::shared_ptr<AllocationBudget>& budget)
      : program_(program), budget_(budget), whole_(whole) {}

  int32_t slots() const { return whole_ ? 2 : 2 * program_.groups; }

  void append(int32_t index, std::span<const int32_t> captures) {
    if (answer_.cells.empty()) {
      const auto names = whole_ ? 0 : program_.names.size();
      std::size_t header = 3 + 2 * names;
      for (std::size_t i = 0; i < names; ++i) header += program_.names[i].value.size();
      reserve(header + 1 + captures.size());
      answer_.cells.push_back(slots() / 2);
      answer_.cells.push_back(static_cast<int32_t>(names));
      answer_.cells.push_back(static_cast<int32_t>(header));
      for (std::size_t i = 0; i < names; ++i) {
        const auto& name = program_.names[i];
        answer_.cells.push_back(name.group);
        answer_.cells.push_back(static_cast<int32_t>(name.value.size()));
        answer_.cells.insert(answer_.cells.end(), name.value.begin(), name.value.end());
      }
      work(2 * names);
      metering::copyBytes(4 * header);
    }
    reserve(answer_.cells.size() + 1 + captures.size());
    answer_.cells.push_back(index);
    answer_.cells.insert(answer_.cells.end(), captures.begin(), captures.end());
    metering::copyBytes(4 * (1 + captures.size()));
  }

  std::span<int32_t> rows() {
    if (answer_.cells.empty()) return {};
    return std::span(answer_.cells).subspan(answer_.cells[2]);
  }

  Matches finish() { return std::move(answer_); }

private:
  const Program& program_;
  std::shared_ptr<AllocationBudget> budget_;
  bool whole_;
  Matches answer_;
  std::size_t capacity_ = 0;

  void reserve(std::size_t size) {
    if (size <= capacity_) return;
    constexpr auto limit = static_cast<std::size_t>(std::numeric_limits<int32_t>::max() / 8);
    if (size > limit) throw TrapException(0, TrapCode::BudgetExhausted, "regex match list is too large");
    const auto capacity = std::min(limit, std::max(size, capacity_ * 2));
    auto charge = std::make_shared<MemoryCharge>(budget_, 4 * capacity);
    metering::copyBytes(4 * answer_.cells.size());
    answer_.cells.reserve(capacity);
    capacity_ = capacity;
    answer_.charge = std::move(charge);
  }
};

struct Thread {
  int32_t state, history, index;
};

// INTRINSIC-012(3): history appends are constant time. Compact after a
// states × slots batch of appends. At most one assignment per slot per live
// thread survives, so compaction has linear amortized cost in the appends.
class Histories {
public:
  Histories(int32_t states, int32_t slots) : slots_(slots), batch_((states + 1) * slots) {}

  int32_t add(int32_t parent, int32_t slot, int32_t value) {
    items_.push_back({parent, slot, value});
    return static_cast<int32_t>(items_.size()) - 1;
  }

  void read(int32_t leaf, std::span<int32_t> values) const {
    std::fill(values.begin(), values.end(), -2);
    work(values.size());
    for (auto here = leaf; here >= 0; here = items_[here].parent) {
      work(1);
      const auto& item = items_[here];
      if (values[item.slot] == -2) values[item.slot] = item.value;
    }
    for (auto& value : values)
      if (value == -2) value = -1;
    work(values.size());
  }

  void compact(std::span<Thread> live, std::optional<Thread>& best) {
    const auto size = static_cast<int32_t>(items_.size());
    if (size <= 2 * batch_) return;
    work(10ULL * size + (live.size() + 1) * (1 + slots_));
    std::vector<int32_t> first(size + 1, -1), sibling(size, -1), previous(size, -1);
    std::vector<int32_t> latest(slots_, -1), remap(size, -1);
    std::vector<uint8_t> leaf(size), kept(size);
    for (const auto& thread : live)
      if (thread.history >= 0) leaf[thread.history] = 1;
    if (best && best->history >= 0) leaf[best->history] = 1;
    for (int32_t j = 0; j < size; ++j) {
      auto& head = first[items_[j].parent + 1];
      sibling[j] = head;
      head = j;
    }
    int32_t node = first[0];
    while (node >= 0) {
      const auto slot = items_[node].slot;
      previous[node] = std::exchange(latest[slot], node);
      if (leaf[node])
        for (const auto marker : latest)
          if (marker >= 0) kept[marker] = 1;
      if (first[node + 1] >= 0) {
        node = first[node + 1];
        continue;
      }
      while (node >= 0) {
        latest[items_[node].slot] = previous[node];
        const auto next = sibling[node];
        node = next >= 0 ? next : items_[node].parent;
        if (next >= 0) break;
      }
    }
    int32_t write = 0;
    for (int32_t j = 0; j < size; ++j) {
      const auto item = items_[j];
      const auto parent = item.parent < 0 ? -1 : remap[item.parent];
      remap[j] = kept[j] ? write : parent;
      if (kept[j]) items_[write++] = {parent, item.slot, item.value};
    }
    for (auto& thread : live)
      if (thread.history >= 0) thread.history = remap[thread.history];
    if (best && best->history >= 0) best->history = remap[best->history];
    items_.resize(write);
  }

private:
  struct Item { int32_t parent, slot, value; };
  int32_t slots_, batch_;
  std::vector<Item> items_;
};

void pike(const Program& program, const Answers& answers, const Subject& text, Position pos, Writer& output,
          const std::shared_ptr<AllocationBudget>& budget) {
  const auto size = static_cast<int32_t>(program.code.size());
  // Histories, compaction tables, ordered state lists and DFS work stack.
  const auto slots = output.slots();
  const auto units = static_cast<uint64_t>(size + 1) * slots;
  MemoryCharge scratch(budget, 128 * units + 80 * size + 8 * slots);
  work(size);
  std::vector<int32_t> seen(size, -1);
  std::vector<Thread> active, next, stack;
  Histories history(size, slots);
  std::optional<Thread> best;
  const bool sticky = program.flags & Sticky;
  const auto initial = pos.index;
  for (;;) {
    if (!best && (!sticky || initial == pos.index)) active.push_back({program.main.entry, -1, pos.index});
    if (active.empty()) break;
    bool accepted = false;
    for (auto seed : active) {
      work(1);
      stack.push_back(seed);
      while (!stack.empty()) {
        work(1);
        auto thread = stack.back();
        stack.pop_back();
        if (thread.state < 0 || seen[thread.state] == pos.index) continue;
        seen[thread.state] = pos.index;
        const auto& inst = program.code[thread.state];
        if (inst.op == Op::Accept) {
          best = thread;
          accepted = true;
          stack.clear();
          break;
        }
        if (inst.op == Op::Set || inst.op == Op::Dot) {
          if (consumes(program, inst, pos.after)) next.push_back({inst.out, thread.history, thread.index});
          continue;
        }
        if (!enabled(program, inst, pos, answers)) continue;
        if (const auto set = assignment(program, inst, pos); set.slot >= 0 && set.slot < slots)
          thread.history = history.add(thread.history, set.slot, set.value);
        if (inst.other >= 0) stack.push_back({inst.other, thread.history, thread.index});
        stack.push_back({inst.out, thread.history, thread.index});
      }
      if (accepted) break;
    }
    if (pos.after == kEnd || (next.empty() && (best || sticky))) break;
    history.compact(next, best);
    active.swap(next);
    next.clear();
    pos = advance(text, pos);
  }
  if (best) {
    std::vector<int32_t> captures(slots);
    history.read(best->history, captures);
    output.append(best->index, captures);
  }
}

uint32_t strideFor(std::size_t bytes) {
  uint32_t stride = 1;
  while (static_cast<uint64_t>(stride) * stride < bytes) stride *= 2;
  return stride;
}

// INTRINSIC-012(4): reverse reachability is a fixed point over epsilon
// predecessors, seeded by Accept and by consumers viable at the next position.
class Reachability {
public:
  Reachability(const Program& program, const Segment& segment, const Answers& answers)
      : program_(program), segment_(segment), answers_(answers), words_(segment.words()) {
    pending_.reserve(segment.size());
  }

  bool test(const uint64_t* row, int32_t state) const {
    state -= segment_.first;
    return (row[state / 64] >> (state % 64)) & 1;
  }

  // The states that reach Accept from this position, given those that do from the next one read.
  void fill(uint64_t* row, const uint64_t* next, Position pos) {
    work(words_ + segment_.size());
    std::fill_n(row, words_, 0);
    const auto mark = [&](int32_t candidate) {
      if (!test(row, candidate)) {
        const auto bit = candidate - segment_.first;
        row[bit / 64] |= uint64_t{1} << (bit % 64);
        pending_.push_back(candidate);
      }
    };
    const auto cp = segment_.backward ? pos.before : pos.after;
    for (int32_t i = segment_.first; i < segment_.last; ++i) {
      const auto& inst = program_.code[i];
      if (inst.op == Op::Accept ||
          ((inst.op == Op::Set || inst.op == Op::Dot) && test(next, inst.out) &&
           consumes(program_, inst, cp))) mark(i);
    }
    while (!pending_.empty()) {
      work(1);
      const auto to = pending_.back();
      pending_.pop_back();
      for (auto edge = program_.reverseHeads[to]; edge >= 0; edge = program_.reverseEdges[edge].next) {
        work(1);
        const auto from = program_.reverseEdges[edge].from;
        if (enabled(program_, program_.code[from], pos, answers_)) mark(from);
      }
    }
  }

private:
  const Program& program_;
  const Segment& segment_;
  const Answers& answers_;
  std::size_t words_;
  std::vector<int32_t> pending_;
};

// INTRINSIC-012(3): one pass over the text for each lookaround, the inner ones first. A lookahead
// is answered from the end of the text and a lookbehind from its start, so no position is tried twice.
Answers::Answers(const Program& program, const Subject& text, const std::shared_ptr<AllocationBudget>& budget)
    : words_(program.looks.empty() ? 0 : text.size() / 64 + 1),
      charge_(budget, 8ULL * words_ * program.looks.size()) {
  if (program.looks.empty()) return;
  work(words_ * program.looks.size());
  bits_.resize(words_ * program.looks.size());
  for (std::size_t i = 0; i < program.looks.size(); ++i) {
    const auto& look = program.looks[i];
    const auto& segment = look.segment;
    const auto words = segment.words();
    MemoryCharge scratch(budget, 16ULL * words + 4ULL * segment.size());
    std::vector<uint64_t> rolling(2 * words);
    Reachability reach(program, segment, *this);
    auto pos = at(text, segment.backward ? 0 : static_cast<uint32_t>(text.size()), 0);
    for (std::size_t parity = 0;; parity = 1 - parity) {
      auto* row = rolling.data() + parity * words;
      reach.fill(row, rolling.data() + (1 - parity) * words, pos);
      if (reach.test(row, segment.entry) != look.negate)
        bits_[i * words_ + pos.byte / 64] |= uint64_t{1} << (pos.byte % 64);
      if (segment.backward) {
        if (pos.after == kEnd) break;
        pos = advance(text, pos);
      } else {
        if (pos.byte == 0) break;
        pos = retreat(text, pos);
      }
    }
  }
}

// The rows of Reachability at every position, kept at checkpoints and filled in between on demand.
class Viability {
public:
  Viability(const Program& program, const Segment& segment, const Answers& answers, const Subject& text,
            const std::shared_ptr<AllocationBudget>& budget)
      : reach_(program, segment, answers), text_(text), backward_(segment.backward),
        stride_(strideFor(text.size())), words_(segment.words()),
        charge_(budget, 8ULL * words_ * (text.size() / stride_ + stride_ + 5) +
                       4ULL * (text.size() / stride_ + 1 + segment.size())),
        points_(text.size() / stride_ + 1),
        checkpoints_(points_.size() * words_), block_((stride_ + 1) * words_) {
    work(points_.size() + checkpoints_.size() + block_.size() + stride_);
    std::vector<uint64_t> rolling(2 * words_);
    auto position = at(text_, backward_ ? 0 : static_cast<uint32_t>(text_.size()), 0);
    uint32_t distance = 0;
    for (;;) {
      const auto parity = distance % 2;
      auto* row = rolling.data() + parity * words_;
      reach_.fill(row, rolling.data() + (1 - parity) * words_, position);
      if (distance % stride_ == 0) {
        const auto checkpoint = distance / stride_;
        points_[checkpoint] = position.byte;
        std::copy_n(row, words_, checkpoints_.data() + checkpoint * words_);
        metering::copyBytes(8 * words_);
      }
      if (position.byte == (backward_ ? text_.size() : 0)) break;
      position = before(position.byte);
      ++distance;
    }
    length_ = distance;
  }

  int32_t length() const { return static_cast<int32_t>(length_); }

  bool accepts(Position position, int32_t state) {
    if (state < 0) return false;
    const auto index = static_cast<uint32_t>(position.index);
    const auto distance = backward_ ? index : length_ - index;
    const auto checkpoint = distance == 0 ? 0 : (distance - 1) / stride_;
    if (checkpoint != current_) load(checkpoint);
    const auto row = block_.data() + (distance - checkpoint * stride_) * words_;
    return reach_.test(row, state);
  }

private:
  Reachability reach_;
  const Subject& text_;
  bool backward_;
  uint32_t stride_, length_ = 0;
  std::size_t words_;
  MemoryCharge charge_;
  std::vector<uint32_t> points_;
  std::vector<uint64_t> checkpoints_, block_;
  uint32_t current_ = std::numeric_limits<uint32_t>::max();

  // The position that the machine reads just before this one.
  Position before(uint32_t byte) const {
    if (!backward_) return at(text_, previousByte(text_, byte), 0);
    decode(text_, byte);
    return at(text_, byte, 0);
  }

  void load(uint32_t checkpoint) {
    const auto distance = checkpoint * stride_;
    current_ = checkpoint;
    work(metering::blocks(8 * words_));
    std::copy_n(checkpoints_.data() + checkpoint * words_, words_, block_.data());
    auto byte = points_[checkpoint];
    const auto count = std::min(stride_, length_ - distance);
    for (uint32_t i = 1; i <= count; ++i) {
      const auto position = before(byte);
      byte = position.byte;
      reach_.fill(block_.data() + i * words_, block_.data() + (i - 1) * words_, position);
    }
  }
};

// INTRINSIC-012(4): the captures of one lookaround at each position a match took it from. All the
// positions are followed in one pass over the text. Two that meet in a state go on as one, so a
// state is entered once at a position, however many matches there are. The later one then takes
// what the earlier one assigned after the meeting.
class Replay {
public:
  Replay(const Program& program, const Lookaround& look, const Answers& answers, const Subject& text,
         std::span<int32_t> rows, int32_t slots, const std::shared_ptr<AllocationBudget>& budget)
      : program_(program), look_(look), rows_(rows), stride_(slots + 1),
        first_(2 * look.firstGroup), width_(2 * (look.afterGroup - look.firstGroup)) {
    std::size_t count = 0;
    work(rows.size() / stride_);
    for (std::size_t row = 0; row < rows.size(); row += stride_) count += rows[row + 1 + first_] >= 0;
    if (count == 0) return;
    const auto size = static_cast<std::size_t>(look.segment.size());
    MemoryCharge scratch(budget, count * (sizeof(Request) + 12 + 8ULL * width_) + 40 * size);
    work(count * (static_cast<uint64_t>(std::bit_width(count)) + width_) + size);
    requests_.reserve(count);
    for (std::size_t row = 0; row < rows.size(); row += stride_) {
      auto& marker = rows[row + 1 + first_];
      if (marker < 0) continue;
      requests_.push_back({static_cast<uint32_t>(marker), static_cast<uint32_t>(row + 1 + first_)});
      marker = -1;
    }
    const bool backward = look.segment.backward;
    std::sort(requests_.begin(), requests_.end(), [&](const Request& a, const Request& b) {
      if (a.byte != b.byte) return (a.byte < b.byte) != backward;
      return a.cells < b.cells;
    });
    times_.resize(count * width_);
    visited_.resize(size, {-1, 0, 0});
    Viability viability(program, look.segment, answers, text, budget);
    auto pos = backward ? at(text, static_cast<uint32_t>(text.size()), viability.length()) : at(text, 0, 0);
    std::vector<std::pair<int32_t, uint32_t>> active, next;
    active.reserve(size);
    next.reserve(size);
    std::size_t started = 0;
    for (;;) {
      work(1);
      for (const auto [state, request] : active) follow(viability, pos, state, request, next);
      for (; started < count && requests_[started].byte == pos.byte; ++started)
        follow(viability, pos, look.segment.entry, static_cast<uint32_t>(started), next);
      active.swap(next);
      next.clear();
      if (active.empty() && started == count) break;
      pos = backward ? retreat(text, pos) : advance(text, pos);
    }
    settle();
  }

private:
  static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
  struct Request {
    uint32_t byte, cells;
    uint32_t heir = kNone;             // the request that it went on as
    uint64_t met = 0, ended = 0;       // the times of the heir and of its own at the meeting
  };
  struct Visit { int32_t index; uint32_t request; uint64_t time; };

  const Program& program_;
  const Lookaround& look_;
  std::span<int32_t> rows_;
  int32_t stride_, first_, width_;
  std::vector<Request> requests_;
  std::vector<uint64_t> times_;
  std::vector<Visit> visited_;
  uint64_t clock_ = 0;

  void follow(Viability& viability, Position pos, int32_t state, uint32_t request,
              std::vector<std::pair<int32_t, uint32_t>>& next) {
    for (;;) {
      work(1);
      auto& visit = visited_[state - look_.segment.first];
      if (visit.index == pos.index) {
        requests_[request].heir = visit.request;
        requests_[request].met = visit.time;
        requests_[request].ended = ++clock_;
        return;
      }
      visit = {pos.index, request, clock_};
      const auto& inst = program_.code[state];
      if (inst.op == Op::Accept) return;
      if (inst.op == Op::Set || inst.op == Op::Dot) {
        next.push_back({inst.out, request});
        return;
      }
      if (const auto set = assignment(program_, inst, pos); set.slot >= 0) {
        rows_[requests_[request].cells + set.slot - first_] = set.value;
        times_[static_cast<std::size_t>(request) * width_ + set.slot - first_] = ++clock_;
      }
      state = inst.op == Op::Split && !viability.accepts(pos, inst.out) ? inst.other : inst.out;
    }
  }

  // An heir is settled before what went on as it. The chains are followed without recursion.
  void settle() {
    std::vector<uint32_t> chain;
    for (uint32_t i = 0; i < requests_.size(); ++i) {
      for (auto here = i; requests_[here].heir != kNone; here = requests_[here].heir) chain.push_back(here);
      while (!chain.empty()) {
        const auto here = chain.back();
        chain.pop_back();
        auto& request = requests_[here];
        const auto& heir = requests_[request.heir];
        work(width_);
        for (int32_t k = 0; k < width_; ++k) {
          const auto from = static_cast<std::size_t>(request.heir) * width_ + k;
          if (times_[from] <= request.met) continue;
          rows_[request.cells + k] = rows_[heir.cells + k];
          times_[static_cast<std::size_t>(here) * width_ + k] = request.ended;
        }
        request.heir = kNone;
      }
    }
  }
};

// An outer lookaround marks the ones inside it, so it comes first.
void resolveLookarounds(const Program& program, const Answers& answers, const Subject& text,
                        std::span<int32_t> rows, int32_t slots, const std::shared_ptr<AllocationBudget>& budget) {
  if (rows.empty()) return;
  for (auto look = program.looks.rbegin(); look != program.looks.rend(); ++look)
    if (look->captures() && 2 * look->firstGroup < slots) Replay(program, *look, answers, text, rows, slots, budget);
}

void findAll(const Program& program, const Answers& answers, const Subject& text, Position position, Mode mode,
             Writer& output, const std::shared_ptr<AllocationBudget>& budget) {
  Viability viability(program, program.main, answers, text, budget);
  const bool split = mode == Mode::Split;
  const bool sticky = !split && (program.flags & Sticky);
  const auto slots = output.slots();
  MemoryCharge scratch(budget, 4ULL * slots);
  std::vector<int32_t> captures(slots);
  uint32_t consumed = position.byte;

  for (;;) {
    work(1);
    if (split && position.after == kEnd && !text.empty()) return;
    if (!viability.accepts(position, program.main.entry)) {
      if (sticky || position.after == kEnd) return;
      position = advance(text, position);
      continue;
    }
    const auto start = position;
    work(slots);
    std::fill(captures.begin(), captures.end(), -1);
    auto state = program.main.entry;
    for (;;) {
      work(1);
      const auto& inst = program.code[state];
      if (inst.op == Op::Accept) break;
      if (inst.op == Op::Set || inst.op == Op::Dot) position = advance(text, position);
      else if (const auto set = assignment(program, inst, position); set.slot >= 0 && set.slot < slots)
        captures[set.slot] = set.value;
      state = inst.op == Op::Split && !viability.accepts(position, inst.out) ? inst.other : inst.out;
    }
    const bool empty = position.byte == start.byte;
    if (!split || text.empty() || !empty || position.byte != consumed) {
      output.append(start.index, captures);
      consumed = position.byte;
    }
    if (empty) {
      if (position.after == kEnd) return;
      position = advance(text, position);
    }
  }
}

} // namespace

namespace {

// The matches from a position, with positions in bytes.
Matches matchFrom(const Program& program, const Subject& text, Position pos, Mode mode, const std::shared_ptr<AllocationBudget>& budget) {
  Writer output(program, mode == Mode::FirstWhole || mode == Mode::AllWhole, budget);
  const Answers answers(program, text, budget);
  if (mode == Mode::First || mode == Mode::FirstWhole) pike(program, answers, text, pos, output, budget);
  else findAll(program, answers, text, pos, mode, output, budget);
  resolveLookarounds(program, answers, text, output.rows(), output.slots(), budget);
  return output.finish();
}

// How many units come before each byte that begins a sequence, counted once for every block of bytes.
class UnitsBefore {
public:
  UnitsBefore(std::string_view text, const std::shared_ptr<AllocationBudget>& budget)
      : text_(text), charge_(budget, 4ULL * (text.size() / kBlock + 1)), before_(text.size() / kBlock + 1) {
    metering::copyBytes(text.size());
    PreparationWork::debit(text.size());
    for (std::size_t block = 1; block < before_.size(); ++block)
      before_[block] = before_[block - 1] + count((block - 1) * kBlock, block * kBlock);
  }

  int32_t operator()(int32_t byte) const {
    work(4);
    const auto block = static_cast<std::size_t>(byte) / kBlock;
    return before_[block] + count(block * kBlock, static_cast<std::size_t>(byte));
  }

private:
  static constexpr std::size_t kBlock = 64;
  std::string_view text_;
  MemoryCharge charge_;
  std::vector<int32_t> before_;

  int32_t count(std::size_t from, std::size_t to) const {
    int32_t units = 0;
    for (; from < to; ++from) {
      const auto byte = static_cast<uint8_t>(text_[from]);
      units += !utf8::isContinuation(byte) + (byte >= 0xf0);
    }
    return units;
  }
};

} // namespace

Matches match(const Program& program, std::string_view text, int32_t start, Mode mode,
              const std::shared_ptr<AllocationBudget>& budget) {
  if (start < 0 || static_cast<uint32_t>(start) > text.size() || !utf8::isBoundary(text, start))
    throw TrapException(0, TrapCode::InvalidString, "regex start is not a code-point boundary");
  const Subject subject{text};
  auto pos = at(subject, 0, 0);
  while (pos.byte < static_cast<uint32_t>(start)) pos = advance(subject, pos);
  return matchFrom(program, subject, pos, mode, budget);
}

// INTRINSIC-014(4). Without the flag u every pair is matched as its two halves, each a sequence of its own.
Matches matchUnits(const Program& program, const utf16::Text& text, int32_t start, Mode mode,
                   const std::shared_ptr<AllocationBudget>& budget) {
  if (start < 0 || start > text.units()) throw TrapException(0, TrapCode::InvalidString, utf16::kOutside);
  const bool splits = !(program.flags & Unicode) && text.units() != text.facts.codePoints;
  std::optional<MemoryCharge> scratch;
  std::string split;
  if (splits) {
    scratch.emplace(budget, text.bytes.size() + 2ULL * (text.units() - text.facts.codePoints));
    split = utf16::split(text);
  }
  const Subject subject{splits ? std::string_view(split) : text.bytes, true};
  // A start inside a pair that is one character is that character's.
  auto pos = at(subject, 0, 0);
  for (int32_t unit = 0; unit < start; pos = advance(subject, pos)) {
    unit += pos.next - pos.byte == 4 ? 2 : 1;
    if (unit > start) break;
  }
  auto found = matchFrom(program, subject, pos, mode, budget);
  if (text.ascii() || found.cells.empty()) return found;
  const UnitsBefore units(subject.bytes, budget);
  const auto first = static_cast<std::size_t>(found.cells[2]);
  const auto stride = 1 + 2 * static_cast<std::size_t>(found.cells[0]);
  for (auto cell = first; cell < found.cells.size(); ++cell) {
    auto& position = found.cells[cell];
    if ((cell - first) % stride == 0) position = units(found.cells[cell + 1]);
    else if (position >= 0) position = units(position);
  }
  return found;
}

} // namespace caldril::vm::regex
