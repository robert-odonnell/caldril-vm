#pragma once

// Just enough JSON for the Debug Adapter Protocol.
//
// The protocol's messages are small and regular: objects, arrays, strings,
// numbers, booleans and null. This reads and writes exactly that, so the
// adapter needs no third-party dependency for a handful of message shapes.
// Numbers are doubles, as JSON defines them, with integer accessors for the
// line numbers and identifiers the protocol actually carries.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace caldril::host {

class Json {
public:
  enum class Kind : uint8_t { Null, Bool, Number, String, Array, Object };

  Json() = default;
  static Json boolean(bool value);
  static Json number(double value);
  static Json integer(int64_t value);
  static Json string(std::string value);
  static Json array();
  static Json object();

  Kind kind() const { return kindValue; }
  bool isNull() const { return kindValue == Kind::Null; }

  // Reading. Each accessor answers with the fallback rather than throwing when
  // the value is absent or of another kind, because a protocol client may omit
  // any optional field.
  bool asBool(bool fallback = false) const;
  double asNumber(double fallback = 0.0) const;
  int64_t asInteger(int64_t fallback = 0) const;
  const std::string& asString() const;
  const std::vector<Json>& asArray() const;

  // An object's member, or a null value when it has none.
  const Json& operator[](std::string_view name) const;
  bool has(std::string_view name) const;

  // Building.
  void push(Json value);
  void set(std::string name, Json value);
  void set(std::string name, bool value) { set(std::move(name), boolean(value)); }
  void set(std::string name, int64_t value) { set(std::move(name), integer(value)); }
  void set(std::string name, uint32_t value) { set(std::move(name), integer(value)); }
  void set(std::string name, std::string value) { set(std::move(name), string(std::move(value))); }
  void set(std::string name, const char* value) { set(std::move(name), string(value)); }

  // Text, with no whitespace between tokens.
  std::string text() const;

  // Read one value. Returns nothing when the text is not one JSON value.
  static std::optional<Json> parse(std::string_view text);

private:
  Kind kindValue{Kind::Null};
  bool boolValue = false;
  double numberValue = 0.0;
  std::string stringValue;
  std::vector<Json> arrayValue;
  // Members keep their insertion order, so a message reads the way it was
  // built.
  std::vector<std::pair<std::string, Json>> objectValue;
};

}  // namespace caldril::host
