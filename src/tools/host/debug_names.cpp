#include "tools/host/debug_names.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <istream>

namespace caldril::host {

namespace {

std::optional<uint32_t> number(std::string_view text) {
  uint32_t value = 0;
  const auto* end = text.data() + text.size();
  const auto [stop, status] = std::from_chars(text.data(), end, value);
  if (status != std::errc{} || stop != end)
    return std::nullopt;
  return value;
}

std::optional<LocalKind> kindOf(std::string_view keyword) {
  if (keyword == "arg")
    return LocalKind::Parameter;
  if (keyword == "mut")
    return LocalKind::Mutable;
  if (keyword == "let")
    return LocalKind::Let;
  return std::nullopt;
}

// The text before the next separator, which it takes from the front of `text`
// along with the separator.
std::string_view take(std::string_view& text, char separator) {
  const auto end = text.find(separator);
  const auto part = text.substr(0, end);
  text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
  return part;
}

// `<slot>[.<field>]... <name> [<start>-<end>]...`
std::optional<LocalName> localOf(LocalKind kind, std::string_view text) {
  LocalName local;
  local.kind = kind;
  auto place = take(text, ' ');
  const auto slot = number(take(place, '.'));
  if (!slot)
    return std::nullopt;
  local.slot = *slot;
  while (!place.empty()) {
    const auto field = number(take(place, '.'));
    if (!field)
      return std::nullopt;
    local.fields.push_back(*field);
  }
  local.name = take(text, ' ');
  if (local.name.empty())
    return std::nullopt;
  while (!text.empty()) {
    auto range = take(text, ' ');
    const auto start = number(take(range, '-'));
    const auto end = number(range);
    if (!start || !end || *start >= *end)
      return std::nullopt;
    local.ranges.emplace_back(*start, *end);
  }
  return local;
}

// `<field> <ordinal>[.<assigned field>] <name>`
std::optional<ModuleVariableName> moduleVariableOf(LocalKind kind, std::string_view text) {
  ModuleVariableName variable;
  variable.kind = kind;
  const auto field = number(take(text, ' '));
  auto held = take(text, ' ');
  const auto hasFlag = held.find('.') != std::string_view::npos;
  const auto ordinal = number(take(held, '.'));
  if (hasFlag)
    variable.assigned = number(held);
  if (!field || !ordinal || (hasFlag && !variable.assigned) || text.empty())
    return std::nullopt;
  variable.field = *field;
  variable.ordinal = *ordinal;
  variable.name = text;
  return variable;
}

}  // namespace

bool LocalName::holdsAt(uint32_t pc) const {
  return ranges.empty() || std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) {
           return range.first <= pc && pc < range.second;
         });
}

std::string DebugNames::sidecarPath(const std::string& modulePath) {
  auto sidecar = std::filesystem::path(modulePath);
  sidecar.replace_extension(".rdbg");
  return sidecar.string();
}

// spec: CMP-DRIVER-005(9)
DebugNamesStatus DebugNames::load(uint32_t moduleIndex, const std::string& modulePath,
                                  std::string_view moduleDigest) {
  const auto path = sidecarPath(modulePath);
  std::error_code error;
  if (!std::filesystem::exists(path, error) && !error)
    return DebugNamesStatus::Missing;
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return DebugNamesStatus::Unreadable;
  ModuleNames names;
  bool mismatched = false;
  if (!parse(input, moduleDigest, names, mismatched))
    return mismatched ? DebugNamesStatus::Mismatched : DebugNamesStatus::Unreadable;
  modules.insert_or_assign(moduleIndex, std::move(names));
  return DebugNamesStatus::Loaded;
}

// The sidecar is text: a version line, the module and the digest of its bytes,
// then one line per type or function and an indented line per field or local.
// A line that does not parse refuses the whole file, because the names around
// it cannot be told from good ones.
// spec: CMP-DRIVER-005(2), CMP-DRIVER-005(10)
bool DebugNames::parse(std::istream& input, std::string_view moduleDigest, ModuleNames& names,
                       bool& mismatched) {
  std::string line;
  const auto next = [&] {
    if (!std::getline(input, line))
      return false;
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    return true;
  };
  if (!next() || line != "rdbg 3")
    return false;
  if (!next() || !line.starts_with("module "))
    return false;
  if (!next() || !line.starts_with("bytes "))
    return false;
  if (std::string_view(line).substr(6) != moduleDigest) {
    mismatched = true;
    return false;
  }

  TypeFields* fields = nullptr;
  FunctionNames* function = nullptr;
  ModuleFileNames* file = nullptr;
  // What a line indented further says more of: the field or variable above it.
  FieldName* lastField = nullptr;
  std::string* lastType = nullptr;
  while (next()) {
    std::string_view text = line;
    if (text.starts_with("    ")) {
      text.remove_prefix(4);
      const auto keyword = take(text, ' ');
      if (keyword == "type" && lastType && !text.empty()) {
        *lastType = text;
      } else if (keyword == "present" && lastField) {
        const auto holder = number(take(text, ' '));
        const auto mask = number(text);
        if (!holder || !mask || *mask == 0)
          return false;
        lastField->presence.emplace(*holder, *mask);
      } else {
        return false;
      }
      continue;
    }
    lastField = nullptr;
    lastType = nullptr;
    const auto indented = text.starts_with("  ");
    if (indented)
      text.remove_prefix(2);
    const auto keyword = take(text, ' ');
    if (indented && keyword == "field") {
      const auto ordinal = number(take(text, ' '));
      if (!fields || !ordinal || text.empty())
        return false;
      lastField = &(*fields)[*ordinal];
      lastField->name = text;
      lastType = &lastField->type;
    } else if (indented && file) {
      const auto kind = kindOf(keyword);
      auto variable = kind ? moduleVariableOf(*kind, text) : std::nullopt;
      if (!variable)
        return false;
      lastType = &file->variables.emplace_back(std::move(*variable)).type;
    } else if (indented && function && keyword == "name" && !text.empty()) {
      function->name = text;
    } else if (indented && function && keyword == "span") {
      const auto start = number(take(text, '-'));
      const auto end = number(text);
      if (!start || !end || *start > *end)
        return false;
      function->span.emplace(*start, *end);
    } else if (indented && function && keyword == "adapter" && text.empty()) {
      function->isAdapter = true;
    } else if (indented) {
      const auto kind = kindOf(keyword);
      auto local = kind && function ? localOf(*kind, text) : std::nullopt;
      if (!local)
        return false;
      lastType = &function->locals.emplace_back(std::move(*local)).type;
    } else if (keyword == "type" && !text.empty()) {
      fields = &names.types[std::string(text)];
      function = nullptr;
      file = nullptr;
    } else if (keyword == "file") {
      const auto field = number(take(text, ' '));
      const auto stage = number(take(text, ' '));
      if (!field || !stage || text.empty())
        return false;
      file = &names.files[std::string(text)];
      file->field = *field;
      file->stage = *stage;
      fields = nullptr;
      function = nullptr;
    } else if (keyword == "fn" || keyword == "generic") {
      const auto key = number(take(text, ' '));
      if (!key || text.empty())
        return false;
      fields = nullptr;
      file = nullptr;
      function = keyword == "fn" ? &names.functions[*key]
                                 : &names.generics[{std::string(text), *key}];
    } else {
      return false;
    }
  }
  return !input.bad();
}

const FunctionNames* DebugNames::function(uint32_t moduleIndex, uint32_t functionIndex) const {
  const auto module = modules.find(moduleIndex);
  if (module == modules.end())
    return nullptr;
  const auto found = module->second.functions.find(functionIndex);
  return found == module->second.functions.end() ? nullptr : &found->second;
}

const FunctionNames* DebugNames::genericFunction(uint32_t moduleIndex, const std::string& name,
                                                 uint32_t sourceStart) const {
  const auto module = modules.find(moduleIndex);
  if (module == modules.end())
    return nullptr;
  const auto found = module->second.generics.find({name, sourceStart});
  return found == module->second.generics.end() ? nullptr : &found->second;
}

const ModuleFileNames* DebugNames::moduleFile(uint32_t moduleIndex,
                                              const std::string& path) const {
  const auto module = modules.find(moduleIndex);
  if (module == modules.end())
    return nullptr;
  const auto found = module->second.files.find(path);
  return found == module->second.files.end() ? nullptr : &found->second;
}

const std::string* DebugNames::field(const std::string& typeName,
                                     uint32_t ordinal) const {
  const auto* named = fields(typeName);
  const auto field = named ? named->find(ordinal) : TypeFields::const_iterator{};
  return !named || field == named->end() ? nullptr : &field->second.name;
}

const TypeFields* DebugNames::fields(const std::string& typeName) const {
  // A constructed type is named for the definition that declares its fields:
  // `Std.List`1<i32>` is laid out per instantiation, but its fields were
  // written down once. The angle brackets of a name such as `<>literal0` are
  // its own.
  auto open = typeName.find('<');
  while (open != std::string::npos && typeName.compare(open, 2, "<>") == 0)
    open = typeName.find('<', open + 2);
  const auto constructed = open != std::string::npos && typeName.ends_with('>');
  for (const auto& [index, module] : modules) {
    auto found = module.types.find(typeName);
    if (found == module.types.end() && constructed)
      found = module.types.find(typeName.substr(0, open));
    if (found != module.types.end())
      return &found->second;
  }
  return nullptr;
}

}  // namespace caldril::host
