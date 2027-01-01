#include "tools/host/json.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace caldril::host {

namespace {

const Json& nullValue() {
  static const Json value;
  return value;
}

const std::string& emptyString() {
  static const std::string value;
  return value;
}

const std::vector<Json>& emptyArray() {
  static const std::vector<Json> value;
  return value;
}

void writeString(std::ostringstream& out, std::string_view text) {
  out << '"';
  for (const unsigned char character : text) {
    switch (character) {
      case '"': out << "\\\""; break;
      case '\\': out << "\\\\"; break;
      case '\n': out << "\\n"; break;
      case '\r': out << "\\r"; break;
      case '\t': out << "\\t"; break;
      case '\b': out << "\\b"; break;
      case '\f': out << "\\f"; break;
      default:
        if (character < 0x20) {
          // A control character JSON has no short escape for.
          char escape[7];
          std::snprintf(escape, sizeof(escape), "\\u%04x", character);
          out << escape;
        } else {
          out << static_cast<char>(character);
        }
        break;
    }
  }
  out << '"';
}

void writeNumber(std::ostringstream& out, double value) {
  // The protocol's numbers are line numbers, identifiers, and exit codes, so
  // an integral value is written without a fractional part.
  if (std::isfinite(value) && value == std::floor(value) && std::abs(value) < 1e15) {
    out << static_cast<int64_t>(value);
    return;
  }
  char text[32];
  std::snprintf(text, sizeof(text), "%.17g", value);
  out << text;
}

// A recursive-descent reader over one JSON value.
class Reader {
public:
  explicit Reader(std::string_view text) : text(text) {}

  std::optional<Json> read() {
    skipSpace();
    auto value = readValue();
    if (!value)
      return std::nullopt;
    skipSpace();
    // One value, and nothing after it.
    if (position != text.size())
      return std::nullopt;
    return value;
  }

private:
  void skipSpace() {
    while (position < text.size() &&
           (text[position] == ' ' || text[position] == '\t' || text[position] == '\n' ||
            text[position] == '\r')) {
      ++position;
    }
  }

  bool take(char expected) {
    if (position >= text.size() || text[position] != expected)
      return false;
    ++position;
    return true;
  }

  bool takeWord(std::string_view word) {
    if (text.compare(position, word.size(), word) != 0)
      return false;
    position += word.size();
    return true;
  }

  std::optional<Json> readValue() {
    if (position >= text.size())
      return std::nullopt;
    switch (text[position]) {
      case '{': return readObject();
      case '[': return readArray();
      case '"': {
        auto value = readString();
        if (!value)
          return std::nullopt;
        return Json::string(std::move(*value));
      }
      case 't':
        return takeWord("true") ? std::optional<Json>(Json::boolean(true)) : std::nullopt;
      case 'f':
        return takeWord("false") ? std::optional<Json>(Json::boolean(false)) : std::nullopt;
      case 'n':
        return takeWord("null") ? std::optional<Json>(Json()) : std::nullopt;
      default: return readNumber();
    }
  }

  std::optional<Json> readObject() {
    if (!take('{'))
      return std::nullopt;
    auto value = Json::object();
    skipSpace();
    if (take('}'))
      return value;
    for (;;) {
      skipSpace();
      auto name = readString();
      if (!name)
        return std::nullopt;
      skipSpace();
      if (!take(':'))
        return std::nullopt;
      skipSpace();
      auto member = readValue();
      if (!member)
        return std::nullopt;
      value.set(std::move(*name), std::move(*member));
      skipSpace();
      if (take(','))
        continue;
      return take('}') ? std::optional<Json>(std::move(value)) : std::nullopt;
    }
  }

  std::optional<Json> readArray() {
    if (!take('['))
      return std::nullopt;
    auto value = Json::array();
    skipSpace();
    if (take(']'))
      return value;
    for (;;) {
      skipSpace();
      auto element = readValue();
      if (!element)
        return std::nullopt;
      value.push(std::move(*element));
      skipSpace();
      if (take(','))
        continue;
      return take(']') ? std::optional<Json>(std::move(value)) : std::nullopt;
    }
  }

  std::optional<std::string> readString() {
    if (!take('"'))
      return std::nullopt;
    std::string value;
    while (position < text.size()) {
      const char character = text[position++];
      if (character == '"')
        return value;
      if (character != '\\') {
        value.push_back(character);
        continue;
      }
      if (position >= text.size())
        return std::nullopt;
      const char escape = text[position++];
      switch (escape) {
        case '"': value.push_back('"'); break;
        case '\\': value.push_back('\\'); break;
        case '/': value.push_back('/'); break;
        case 'n': value.push_back('\n'); break;
        case 'r': value.push_back('\r'); break;
        case 't': value.push_back('\t'); break;
        case 'b': value.push_back('\b'); break;
        case 'f': value.push_back('\f'); break;
        case 'u': {
          if (position + 4 > text.size())
            return std::nullopt;
          uint32_t code = 0;
          for (int digit = 0; digit < 4; ++digit) {
            const char hex = text[position++];
            code <<= 4;
            if (hex >= '0' && hex <= '9')
              code |= static_cast<uint32_t>(hex - '0');
            else if (hex >= 'a' && hex <= 'f')
              code |= static_cast<uint32_t>(hex - 'a' + 10);
            else if (hex >= 'A' && hex <= 'F')
              code |= static_cast<uint32_t>(hex - 'A' + 10);
            else
              return std::nullopt;
          }
          // UTF-8 for the basic plane. A surrogate pair arrives as two
          // escapes and is written through as-is, which the protocol's paths
          // and identifiers never need.
          if (code < 0x80) {
            value.push_back(static_cast<char>(code));
          } else if (code < 0x800) {
            value.push_back(static_cast<char>(0xC0 | (code >> 6)));
            value.push_back(static_cast<char>(0x80 | (code & 0x3F)));
          } else {
            value.push_back(static_cast<char>(0xE0 | (code >> 12)));
            value.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            value.push_back(static_cast<char>(0x80 | (code & 0x3F)));
          }
          break;
        }
        default: return std::nullopt;
      }
    }
    return std::nullopt;
  }

  std::optional<Json> readNumber() {
    const auto start = position;
    if (position < text.size() && (text[position] == '-' || text[position] == '+'))
      ++position;
    bool digits = false;
    while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
      ++position;
      digits = true;
    }
    if (position < text.size() && text[position] == '.') {
      ++position;
      while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
        ++position;
        digits = true;
      }
    }
    if (digits && position < text.size() && (text[position] == 'e' || text[position] == 'E')) {
      ++position;
      if (position < text.size() && (text[position] == '-' || text[position] == '+'))
        ++position;
      bool exponent = false;
      while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
        ++position;
        exponent = true;
      }
      if (!exponent)
        return std::nullopt;
    }
    if (!digits)
      return std::nullopt;
    const std::string digitsText(text.substr(start, position - start));
    try {
      return Json::number(std::stod(digitsText));
    } catch (...) {
      return std::nullopt;
    }
  }

  std::string_view text;
  std::size_t position = 0;
};

}  // namespace

Json Json::boolean(bool value) {
  Json result;
  result.kindValue = Kind::Bool;
  result.boolValue = value;
  return result;
}

Json Json::number(double value) {
  Json result;
  result.kindValue = Kind::Number;
  result.numberValue = value;
  return result;
}

Json Json::integer(int64_t value) { return number(static_cast<double>(value)); }

Json Json::string(std::string value) {
  Json result;
  result.kindValue = Kind::String;
  result.stringValue = std::move(value);
  return result;
}

Json Json::array() {
  Json result;
  result.kindValue = Kind::Array;
  return result;
}

Json Json::object() {
  Json result;
  result.kindValue = Kind::Object;
  return result;
}

bool Json::asBool(bool fallback) const {
  return kindValue == Kind::Bool ? boolValue : fallback;
}

double Json::asNumber(double fallback) const {
  return kindValue == Kind::Number ? numberValue : fallback;
}

int64_t Json::asInteger(int64_t fallback) const {
  return kindValue == Kind::Number ? static_cast<int64_t>(numberValue) : fallback;
}

const std::string& Json::asString() const {
  return kindValue == Kind::String ? stringValue : emptyString();
}

const std::vector<Json>& Json::asArray() const {
  return kindValue == Kind::Array ? arrayValue : emptyArray();
}

const Json& Json::operator[](std::string_view name) const {
  if (kindValue != Kind::Object)
    return nullValue();
  for (const auto& member : objectValue) {
    if (member.first == name)
      return member.second;
  }
  return nullValue();
}

bool Json::has(std::string_view name) const {
  if (kindValue != Kind::Object)
    return false;
  return std::any_of(objectValue.begin(), objectValue.end(),
                     [&](const auto& member) { return member.first == name; });
}

void Json::push(Json value) {
  kindValue = Kind::Array;
  arrayValue.push_back(std::move(value));
}

void Json::set(std::string name, Json value) {
  kindValue = Kind::Object;
  for (auto& member : objectValue) {
    if (member.first == name) {
      member.second = std::move(value);
      return;
    }
  }
  objectValue.emplace_back(std::move(name), std::move(value));
}

std::string Json::text() const {
  std::ostringstream out;
  switch (kindValue) {
    case Kind::Null:
      out << "null";
      break;
    case Kind::Bool:
      out << (boolValue ? "true" : "false");
      break;
    case Kind::Number:
      writeNumber(out, numberValue);
      break;
    case Kind::String:
      writeString(out, stringValue);
      break;
    case Kind::Array: {
      out << '[';
      bool first = true;
      for (const auto& element : arrayValue) {
        if (!first)
          out << ',';
        first = false;
        out << element.text();
      }
      out << ']';
      break;
    }
    case Kind::Object: {
      out << '{';
      bool first = true;
      for (const auto& member : objectValue) {
        if (!first)
          out << ',';
        first = false;
        writeString(out, member.first);
        out << ':' << member.second.text();
      }
      out << '}';
      break;
    }
  }
  return out.str();
}

std::optional<Json> Json::parse(std::string_view text) { return Reader(text).read(); }

}  // namespace caldril::host
