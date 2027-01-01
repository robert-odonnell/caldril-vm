#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "runtime/vm/utf8_text.h"

namespace caldril::vm {

// CONTRACT-HOST-004(2). The diagnostic retains its established text. Sites
// with actionable facts attach these fields before the loader loses context.
struct LoadDetails {
  using Field = std::pair<std::string_view, std::string>;
  std::string_view code = "module-invalid";
  std::string_view stage;
  std::string module;
  std::string origin;
  std::vector<Field> data;
};

inline void setLoadDetails(LoadDetails* details, std::string_view code,
                           std::initializer_list<LoadDetails::Field> data = {}) {
  if (details) {
    details->code = code;
    details->data.assign(data);
  }
}

inline bool codedLoadError(std::string* error, LoadDetails* details,
                           std::string_view code, std::string message,
                           std::initializer_list<LoadDetails::Field> data = {}) {
  setLoadDetails(details, code, data);
  if (error)
    *error = std::move(message);
  return false;
}

inline constexpr std::size_t kLoadDetailsBytes = 16384;

// CONTRACT-HOST-004(2), CONTRACT-HOST-004(7)
inline void appendJsonString(std::string& out, std::string_view value, std::size_t limit = std::string::npos) {
  static constexpr char hex[] = "0123456789abcdef";
  out += '"';
  for (std::size_t at = 0, written = 0; at < value.size();) {
    const auto ch = static_cast<uint8_t>(value[at]);
    char escaped[] = {'\\', 'u', '0', '0', hex[ch >> 4], hex[ch & 15]};
    auto consumed = std::size_t{1};
    std::string_view unit = value.substr(at, 1);
    if (ch < 0x20) {
      unit = {escaped, sizeof escaped};
    } else if (ch == '"' || ch == '\\') {
      escaped[1] = static_cast<char>(ch);
      unit = {escaped, 2};
    } else if (ch >= 0x80) {
      if (const auto size = utf8::sequenceLength(value, at)) {
        consumed = size;
        unit = value.substr(at, size);
      } else {
        unit = "\\ufffd";
      }
    }
    if (unit.size() > limit - written ||
        (at + consumed < value.size() && limit - written - unit.size() < 3)) {
      out += "...";
      break;
    }
    out += unit;
    written += unit.size();
    at += consumed;
  }
  out += '"';
}

inline std::string loadDetailsJson(const LoadDetails& details, std::string_view message) {
  if (details.stage.empty())
    return {};
  std::string out = "{\"code\":";
  appendJsonString(out, details.code);
  out += ",\"stage\":";
  appendJsonString(out, details.stage);
  if (!details.module.empty()) {
    out += ",\"module\":";
    appendJsonString(out, details.module, 1024);
  }
  if (!details.origin.empty()) {
    out += ",\"origin\":";
    appendJsonString(out, details.origin, 2048);
  }
  out += ",\"message\":";
  appendJsonString(out, message, 8192);
  if (!details.data.empty()) {
    out += ",\"data\":{";
    constexpr std::string_view tail = "}}";
    for (const auto& [name, value] : details.data) {
      if (name == "dependencyOrigin" && value.empty())
        continue;
      std::string field;
      appendJsonString(field, name);
      field += ':';
      appendJsonString(field, value, 768);
      if (out.size() + field.size() + 1 + tail.size() > kLoadDetailsBytes)
        break;
      if (out.back() != '{')
        out += ',';
      out += field;
    }
    out += '}';
  }
  out += '}';
  return out;
}

} // namespace caldril::vm
