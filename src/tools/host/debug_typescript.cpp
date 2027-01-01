// A TypeScript program's values, as a debugger shows them: under the source's
// types, a held value in place of the box or cell that holds it, and a library
// value by what it means rather than by the fields that make it up.
//
// Every member's name comes from the `.rdbg` files (CMP-DRIVER-005(12)). A
// program debugged without one shows its members by number.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>

#ifdef _WIN32
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#endif

#include "runtime/vm/memory/byte_views.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/source_number_format.h"
#include "tools/host/abi_text.h"
#include "tools/host/debug_session.h"
#include "tools/host/typescript_values.h"

namespace caldril::host {

namespace {

// CONTRACT-HOST-006(4). Older major-5 libraries have only the fiber query.
using TaskQuery = decltype(&rill_debug_task_object);

TaskQuery taskQuery() {
  if (!rill_has_feature("debug-task-object"))
    return nullptr;
#ifdef _WIN32
  const auto library = GetModuleHandleW(L"caldril_host.dll");
  return library ? reinterpret_cast<TaskQuery>(GetProcAddress(library, "rill_debug_task_object")) : nullptr;
#elif defined(__EMSCRIPTEN__)
  return &rill_debug_task_object;
#else
  return reinterpret_cast<TaskQuery>(dlsym(RTLD_DEFAULT, "rill_debug_task_object"));
#endif
}

std::string numberText(double value) {
  return value == 0 && std::signbit(value) ? "-0" : vm::formatSourceNumber(value);
}

std::optional<double> numberIn(const rill_debug_value_slot& slot) {
  if (slot.value_type != static_cast<uint32_t>(vm::VmValueType::F64))
    return std::nullopt;
  double value = 0;
  std::memcpy(&value, &slot.bits, sizeof(value));
  return value;
}

// Date.prototype.toISOString.
std::string dateText(double milliseconds) {
  if (std::isnan(milliseconds))
    return "Invalid Date";
  const std::chrono::sys_time<std::chrono::milliseconds> time{
      std::chrono::milliseconds(static_cast<int64_t>(milliseconds))};
  const auto day = std::chrono::floor<std::chrono::days>(time);
  const std::chrono::year_month_day date{day};
  const std::chrono::hh_mm_ss clock{time - day};
  const int year = static_cast<int>(date.year());
  char text[48];
  std::snprintf(text, sizeof(text),
                year < 0 ? "-%06d-%02u-%02uT%02d:%02d:%02d.%03dZ"
                : year > 9999 ? "+%06d-%02u-%02uT%02d:%02d:%02d.%03dZ"
                              : "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ",
                std::abs(year), static_cast<unsigned>(date.month()),
                static_cast<unsigned>(date.day()), static_cast<int>(clock.hours().count()),
                static_cast<int>(clock.minutes().count()),
                static_cast<int>(clock.seconds().count()),
                static_cast<int>(clock.subseconds().count()));
  return text;
}

}  // namespace

rill_debug_value_slot DebugSession::fieldAt(int32_t handle, uint32_t ordinal) const {
  rill_debug_value_slot slot{};
  slot.struct_size = sizeof(slot);
  if (rill_debug_object_field(machine, handle, ordinal, &slot) != RILL_OK)
    slot.has_type = 0;
  return slot;
}

std::optional<rill_debug_value_slot> DebugSession::memberOf(int32_t handle,
                                                            const std::string& type,
                                                            std::string_view name) const {
  if (const auto* fields = names.fields(type))
    for (const auto& [ordinal, field] : *fields)
      if (field.name == name)
        if (const auto slot = fieldAt(handle, ordinal); slot.has_type)
          return slot;
  return std::nullopt;
}

DebugVariable DebugSession::textMember(std::string name, std::string value) const {
  DebugVariable member;
  member.name = std::move(name);
  member.type = "string";
  member.value = std::move(value);
  return member;
}

// spec: VM-DIAG-013(8)
DebugVariable DebugSession::describeTypeScript(const rill_debug_value_slot& slot, std::string name,
                                               bool withPreview, const std::string& declared) const {
  using vm::VmValueType;
  auto variable = describeSlot(slot, std::move(name));
  const auto typed = [&](std::string type) {
    variable.type = declared.empty() ? std::move(type) : declared;
  };
  typed(typeScriptName(variable.type));
  if (!slot.has_type)
    return variable;
  switch (static_cast<VmValueType>(slot.value_type)) {
    case VmValueType::F64:
      variable.value = numberText(*numberIn(slot));
      return variable;
    case VmValueType::String:
    case VmValueType::Array:
    case VmValueType::Object:
    case VmValueType::Handle:
      break;
    default:
      return variable;
  }
  const auto handle = static_cast<int32_t>(slot.bits);
  if (vm::isAbsentHandle(handle)) {
    variable.value = absentText(handle);
    if (variable.type == "object" || variable.type == "unknown")
      typed(variable.value);
    return variable;
  }

  // A number or Boolean held where any value may be.
  rill_debug_value_slot held{};
  held.struct_size = sizeof(held);
  if (rill_debug_unbox(machine, handle, &held) == RILL_OK)
    return describeTypeScript(held, std::move(variable.name), withPreview, declared);
  if (auto digits = readText([&](char* buf, size_t cap, size_t* len) {
        return rill_debug_bigint_text(machine, handle, buf, cap, len);
      });
      !digits.empty()) {
    variable.value = std::move(digits) + "n";
    typed("bigint");
    return variable;
  }

  rill_debug_value info{};
  info.struct_size = sizeof(info);
  if (rill_debug_value_info(machine, handle, &info) != RILL_OK)
    return variable;
  if (!info.alive) {
    variable.value = "<collected>";
    return variable;
  }
  variable.handle = handle;
  if (info.kind == RILL_DEBUG_REF_STRING) {
    variable.value = stringPreview(handle, info.length);
    typed("string");
    return variable;
  }

  const auto type = typeName(info.type_id);
  if (info.kind == RILL_DEBUG_REF_ARRAY) {
    typed(typeScriptName("array<" + type + ">"));
    variable.childCount = std::min(info.length, kMaxDebugChildren);
    variable.expansion = DebugExpansion::Handle;
    variable.indexed = true;
    variable.value = info.length == 0 ? "[]" : withPreview ? preview(variable)
                                             : "Array(" + std::to_string(info.length) + ")";
    return variable;
  }
  if (info.kind != RILL_DEBUG_REF_OBJECT)
    return variable;

  typed(typeScriptName(type));
  const auto form = typeScriptForm(type);
  const auto error = form == TypeScriptForm::Error || memberOf(handle, type, "<>given:cause");
  const auto whole = [&](std::string text) {
    variable.value = std::move(text);
    variable.isWhole = true;
  };
  const auto textOf = [&](std::string_view member) {
    const auto text = memberOf(handle, type, member);
    return text ? stringValue(static_cast<int32_t>(text->bits)).value_or("") : std::string{};
  };
  if (form == TypeScriptForm::Function) {
    whole("function");
    return variable;
  }
  rill_debug_bytes bytes{};
  bytes.struct_size = sizeof(bytes);
  if (rill_debug_byte_view(machine, handle, &bytes) == RILL_OK) {
    variable.prefix = typeScriptClass(type) + "(" + std::to_string(bytes.length) + ")";
    variable.childCount = std::min(bytes.length, kMaxDebugChildren);
    variable.expansion = bytes.length == 0 ? DebugExpansion::None : DebugExpansion::Handle;
    variable.indexed = true;
    variable.value = bytes.length == 0 ? variable.prefix + " []"
                     : withPreview     ? preview(variable)
                                       : variable.prefix;
    return variable;
  }
  if (form == TypeScriptForm::Weak || form == TypeScriptForm::Opaque) {
    whole(typeScriptClass(type));
    return variable;
  }
  if (form == TypeScriptForm::Date) {
    // VM-DIAG-013(8). HIL stores the instant on its own Date class.
    const auto time = memberOf(handle, type, type.ends_with(".<>Date") ? "<>time" : "milliseconds");
    if (time && numberIn(*time)) {
      whole(dateText(*numberIn(*time)));
      return variable;
    }
  }

  // What is listed under the value. A value shown inside another is not opened,
  // so that a preview never walks a whole graph.
  variable.expansion = DebugExpansion::Handle;
  variable.childCount = std::min(info.length, kMaxDebugChildren);
  variable.isMap = form == TypeScriptForm::Map;
  if (form == TypeScriptForm::Map || form == TypeScriptForm::Set) {
    const auto size = memberOf(handle, type, "size");
    const auto count = size ? numberIn(*size).value_or(0) : 0;
    // An object read by any key is held as a map, and reads as an object.
    const auto isRecord = declared.starts_with("Record<") || declared.starts_with("{ [") ||
                          declared.starts_with("Readonly<Record<") ||
                          declared.starts_with("Partial<Record<");
    variable.isRecord = isRecord;
    if (!isRecord)
      variable.prefix = typeScriptClass(type) + "(" + numberText(count) + ")";
    variable.childCount =
        static_cast<uint32_t>(std::min(count, static_cast<double>(kMaxDebugChildren)));
    if (withPreview)
      variable.value = preview(variable);
    else
      variable.value = isRecord ? "{…}" : variable.prefix;
    if (count == 0)
      variable.value = isRecord ? "{}" : variable.prefix;
    return variable;
  }
  if (form != TypeScriptForm::Literal)
    variable.prefix = typeScriptClass(type);
  if (withPreview && form != TypeScriptForm::Promise)
    variable.childCount = static_cast<uint32_t>(typeScriptParts(variable, false).size());
  if (error) {
    const auto message = textOf("message");
    whole(variable.prefix + (message.empty() ? "" : ": " + message));
  } else if (form == TypeScriptForm::RegExp) {
    whole("/" + textOf("source") + "/" + textOf("flags"));
  } else if (form == TypeScriptForm::Promise) {
    const auto parts = promiseParts(handle, type, false);
    const auto state = parts.empty() ? std::string{} : parts[0].value;
    variable.childCount = static_cast<uint32_t>(parts.size());
    whole("Promise { " + (parts.empty() ? std::string{"<unavailable>"}
                          : state == "\"fulfilled\"" && parts.size() == 2 ? parts[1].value
                          : state == "\"rejected\""
                              ? "<rejected>" + (parts.size() == 2 ? " " + parts[1].value : "")
                          : state == "\"fulfilled\"" ? "<fulfilled>"
                                                       : "<pending>") + " }");
  } else if (withPreview && variable.childCount != 0) {
    variable.value = preview(variable);
  } else {
    variable.value = variable.prefix + (variable.prefix.empty() ? "" : " ") +
                     (variable.childCount == 0 ? "{}" : "{…}");
  }
  if (variable.childCount == 0)
    variable.expansion = DebugExpansion::None;
  return variable;
}

// VM-DIAG-013(8). A missing receipt says nothing about settlement.
std::vector<DebugVariable> DebugSession::promiseParts(int32_t handle, const std::string& type,
                                                      bool withPreview) const {
  static const auto query = taskQuery();
  std::vector<DebugVariable> parts;
  rill_debug_task task{};
  rill_debug_value_slot result{};
  task.struct_size = sizeof(task);
  result.struct_size = sizeof(result);
  if (!query || query(machine, handle, &task, &result) != RILL_OK)
    return parts;
  if (task.state == RILL_DEBUG_TASK_RUNNING) {
    parts.push_back(textMember("state", "\"pending\""));
    return parts;
  }
  if (task.state == RILL_DEBUG_TASK_COMPLETED) {
    parts.push_back(textMember("state", "\"fulfilled\""));
    if (result.has_type) {
      parts.push_back(describe(result, "value", withPreview));
    } else if (type.ends_with(".<>Promise<Void>")) {
      parts.push_back(textMember("value", "undefined"));
      parts.back().type = "undefined";
    }
    return parts;
  }
  parts.push_back(textMember("state", "\"rejected\""));
  if (task.thrown != 0) {
    rill_debug_value_slot thrown{};
    thrown.struct_size = sizeof(thrown);
    thrown.has_type = 1;
    thrown.value_type = static_cast<uint32_t>(vm::VmValueType::Object);
    thrown.bits = task.thrown;
    // VM-DIAG-013(8). TypeScript wraps a non-Error throw in ThrownObject.
    rill_debug_value info{};
    info.struct_size = sizeof(info);
    if (rill_debug_value_info(machine, task.thrown, &info) == RILL_OK &&
        typeName(info.type_id) == "Caldril.TypeScript.Runtime.errors.ts.ThrownObject") {
      if (auto value = memberOf(task.thrown, typeName(info.type_id), "value"))
        thrown = *value;
    }
    parts.push_back(describe(thrown, "reason", withPreview));
  }
  return parts;
}

// The elements of a typed array, and the bytes of a buffer or a DataView.
std::vector<DebugVariable> DebugSession::byteParts(int32_t handle,
                                                   const rill_debug_bytes& bytes) const {
  // INTRINSIC-013(1): the one kind whose 64 bits have no sign.
  constexpr auto kUnsigned = static_cast<uint32_t>(vm::byte_views::Kind::BigUint64);
  std::vector<DebugVariable> parts;
  for (uint32_t index = 0; index < std::min(bytes.length, kMaxDebugChildren); ++index) {
    rill_debug_value_slot element{};
    element.struct_size = sizeof(element);
    if (rill_debug_byte_element(machine, handle, index, &element) != RILL_OK)
      break;
    const auto isBigInt = element.value_type == static_cast<uint32_t>(vm::VmValueType::I64);
    auto part = textMember("[" + std::to_string(index) + "]",
                           !isBigInt ? numberText(numberIn(element).value_or(0))
                           : bytes.kind == kUnsigned
                               ? std::to_string(static_cast<uint64_t>(element.bits)) + "n"
                               : std::to_string(element.bits) + "n");
    part.type = isBigInt ? "bigint" : "number";
    parts.push_back(std::move(part));
  }
  return parts;
}

// A table keeps its entries in the order they were added, and marks each one
// still in it.
std::vector<DebugVariable> DebugSession::tableParts(const DebugVariable& table,
                                                    const std::string& type,
                                                    bool withPreview) const {
  std::vector<DebugVariable> parts;
  const auto entries = memberOf(table.handle, type, "entries");
  const auto live = memberOf(table.handle, type, "live");
  const auto used = memberOf(table.handle, type, "used");
  const auto count = used ? numberIn(*used).value_or(0) : 0;
  if (!entries || !live)
    return parts;
  for (uint32_t index = 0; index < count && parts.size() < kMaxDebugChildren; ++index) {
    rill_debug_value_slot isLive{};
    rill_debug_value_slot entry{};
    isLive.struct_size = entry.struct_size = sizeof(entry);
    if (rill_debug_array_element(machine, static_cast<int32_t>(live->bits), index, &isLive) !=
            RILL_OK ||
        (isLive.bits & 0xFF) == 0 ||
        rill_debug_array_element(machine, static_cast<int32_t>(entries->bits), index, &entry) !=
            RILL_OK)
      continue;
    const auto handle = static_cast<int32_t>(entry.bits);
    rill_debug_value info{};
    info.struct_size = sizeof(info);
    if (rill_debug_value_info(machine, handle, &info) != RILL_OK)
      continue;
    const auto entryType = typeName(info.type_id);
    const auto key = memberOf(handle, entryType, "key");
    const auto value = memberOf(handle, entryType, "value");
    if (!key || !value)
      continue;
    auto position = "[" + std::to_string(parts.size()) + "]";
    if (!table.isMap) {
      parts.push_back(describe(*key, std::move(position), withPreview));
      continue;
    }
    auto shownKey = describe(*key, {}, false);
    if (shownKey.expansion == DebugExpansion::None) {
      if (table.isRecord)
        shownKey.value = stringValue(shownKey.handle).value_or(shownKey.value);
      parts.push_back(describe(*value, std::move(shownKey.value), withPreview));
      continue;
    }
    // A key that is an object opens like the value does, so the entry is
    // listed, with the two under it.
    auto pair = describe(entry, std::move(position), false);
    pair.value = shownKey.value + " => " + describe(*value, {}, false).value;
    parts.push_back(std::move(pair));
  }
  return parts;
}

// spec: VM-DIAG-013(8)
std::vector<DebugVariable> DebugSession::typeScriptParts(const DebugVariable& value,
                                                         bool withPreview) const {
  std::vector<DebugVariable> parts;
  rill_debug_value info{};
  info.struct_size = sizeof(info);
  if (rill_debug_value_info(machine, value.handle, &info) != RILL_OK || !info.alive)
    return parts;
  const auto type = typeName(info.type_id);
  const auto form = typeScriptForm(type);
  if (form == TypeScriptForm::Promise)
    return promiseParts(value.handle, type, withPreview);
  if (form == TypeScriptForm::Map || form == TypeScriptForm::Set)
    return tableParts(value, type, withPreview);

  const auto* fields = names.fields(type);
  for (uint32_t ordinal = 0; ordinal < std::min(info.length, kMaxDebugChildren); ++ordinal) {
    const auto slot = fieldAt(value.handle, ordinal);
    if (!slot.has_type)
      continue;
    std::string name = "field" + std::to_string(ordinal);
    std::string written;
    if (const auto named = fields ? fields->find(ordinal) : TypeFields::const_iterator{};
        fields && named != fields->end()) {
      name = named->second.name;
      written = named->second.type;
      if (name.starts_with('<'))
        continue;  // The compiler's own
      if (const auto presence = named->second.presence;
          presence && slot.bits == 0 && (static_cast<uint32_t>(fieldAt(value.handle, presence->first).bits) &
                       presence->second) == 0)
        continue;  // An optional member the object does not have: it is empty, and not said to be there
      if (const auto given = memberOf(value.handle, type, "<>given:" + name);
          given && (given->bits & 0xFF) == 0)
        continue;
    }
    parts.push_back(describe(slot, std::move(name), withPreview, written));
    parts.back().slot = ordinal;
  }
  return parts;
}

}  // namespace caldril::host
