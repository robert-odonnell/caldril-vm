#include "tools/host/typescript_values.h"

#include <algorithm>
#include <cctype>
#include <vector>

namespace caldril::host {

namespace {

constexpr std::string_view kLibrary = "Caldril.TypeScript.Runtime.";

// Where a name's type arguments start. The angle brackets of a name such as
// `<>literal0` are its own.
std::size_t argumentsAt(std::string_view name) {
  auto open = name.find('<');
  while (open != std::string_view::npos && name.substr(open, 2) == "<>")
    open = name.find('<', open + 2);
  return open;
}

struct TypeParts {
  std::string_view module;  // The path before the name
  std::string_view name;    // Without its arity
  std::vector<std::string_view> arguments;
};

TypeParts partsOf(std::string_view type) {
  TypeParts parts;
  const auto open = argumentsAt(type);
  auto path = type.substr(0, open);
  if (open != std::string_view::npos && type.ends_with('>')) {
    const auto inner = type.substr(open + 1, type.size() - open - 2);
    std::size_t depth = 0;
    std::size_t start = 0;
    for (std::size_t at = 0; at <= inner.size(); ++at) {
      if (at == inner.size() || (inner[at] == ',' && depth == 0)) {
        auto argument = inner.substr(start, at - start);
        while (argument.starts_with(' '))
          argument.remove_prefix(1);
        parts.arguments.push_back(argument);
        start = at + 1;
      } else if (inner[at] == '<') {
        ++depth;
      } else if (inner[at] == '>' && depth != 0) {
        --depth;
      }
      // `<>` opens and closes at once, so a name's own brackets balance.
    }
  }
  if (const auto dot = path.rfind('.'); dot != std::string_view::npos) {
    parts.module = path.substr(0, dot + 1);
    path = path.substr(dot + 1);
  }
  parts.name = path.substr(0, path.find('`'));
  return parts;
}

std::string libraryName(std::string_view name) {
  if (name == "RegexValue")
    return "RegExp";
  if (name == "RegexMatchValue")
    return "RegExpMatchArray";
  if (name.ends_with("Value"))
    name.remove_suffix(5);
  return std::string(name);
}

std::string nameOf(std::string_view type, bool nested) {
  if (type.ends_with('?'))
    return nameOf(type.substr(0, type.size() - 1), nested) + " | undefined";
  const auto parts = partsOf(type);
  if (parts.module.empty() && parts.arguments.empty()) {
    if (type == "f64" || type == "f32" || type == "i32" || type == "u8" || type == "i64")
      return "number";
    if (type == "bool")
      return "boolean";
    if (type == "void" || type == "Void")
      return "void";
    if (type == "object" || type == "handle")
      return nested ? "unknown" : "object";
  }
  if (parts.name == "array" && parts.arguments.size() == 1)
    return nameOf(parts.arguments[0], true) + "[]";
  if (parts.name == "TableEntry" && parts.module.starts_with(kLibrary) &&
      parts.arguments.size() == 2)
    return "[" + nameOf(parts.arguments[0], true) + ", " + nameOf(parts.arguments[1], true) + "]";
  auto name = typeScriptClass(type);
  if (name == "object" || name == "function" || parts.arguments.empty())
    return name;
  name += '<';
  for (std::size_t index = 0; index < parts.arguments.size(); ++index)
    name += (index == 0 ? "" : ", ") + nameOf(parts.arguments[index], true);
  return name + '>';
}

}  // namespace

TypeScriptForm typeScriptForm(std::string_view type) {
  const auto parts = partsOf(type);
  // VM-DIAG-013(8). HIL uses a local class for Date.
  if (parts.name == "<>Date")
    return TypeScriptForm::Date;
  if (parts.name.starts_with("<>literal"))
    return TypeScriptForm::Literal;
  if (parts.name.starts_with("<>Promise"))
    return TypeScriptForm::Promise;
  if (parts.name.starts_with("<>env") || parts.name.starts_with("<>async"))
    return TypeScriptForm::Function;
  if (!parts.module.starts_with(kLibrary))
    return TypeScriptForm::Instance;
  if (parts.name == "Map")
    return TypeScriptForm::Map;
  if (parts.name == "Set")
    return TypeScriptForm::Set;
  if (parts.name == "WeakMap" || parts.name == "WeakSet")
    return TypeScriptForm::Weak;
  if (parts.name == "DateValue")
    return TypeScriptForm::Date;
  if (parts.name == "RegexValue")
    return TypeScriptForm::RegExp;
  if (parts.name == "RegexMatchValue" || parts.name == "TableEntry")
    return TypeScriptForm::Instance;
  if (parts.module == "Caldril.TypeScript.Runtime.errors.ts.")
    return TypeScriptForm::Error;
  return TypeScriptForm::Opaque;
}

std::string typeScriptName(std::string_view type) { return nameOf(type, false); }

std::string typeScriptClass(std::string_view type) {
  const auto parts = partsOf(type);
  switch (typeScriptForm(type)) {
    case TypeScriptForm::Literal:
      return "object";
    case TypeScriptForm::Function:
      return "function";
    case TypeScriptForm::Date:
      return "Date";
    case TypeScriptForm::Promise:
      return "Promise";
    default:
      return parts.module.starts_with(kLibrary) ? libraryName(parts.name)
                                                : std::string(parts.name);
  }
}

std::string typeScriptFunction(std::string_view name) {
  for (const std::string_view added : {"<>body", "<>worker"})
    name = name.substr(0, name.find(added));
  if (name.starts_with("<>closure") || name.starts_with("<>gclosure"))
    return std::string(kAnonymousFunction);
  return std::string(name.substr(0, argumentsAt(name)));
}

}  // namespace caldril::host
