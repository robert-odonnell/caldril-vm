#pragma once

// What a TypeScript programmer calls the types a machine names, for a debugger
// that shows a program's values as its source writes them.

#include <string>
#include <string_view>

namespace caldril::host {

// The forms of value a debugger shows as TypeScript does rather than as the
// fields that hold them.
enum class TypeScriptForm {
  Instance,  // Of a class
  Literal,   // An object literal
  Map,
  Set,
  Weak,  // A WeakMap or WeakSet, whose members cannot be listed
  Date,
  RegExp,
  Error,
  Promise,
  Function,
  Opaque,  // One of the runtime library's own, with nothing to list
};

// The form of an object, by the name the machine reports for its type.
TypeScriptForm typeScriptForm(std::string_view machineType);

// The type's name in TypeScript: `number` for `f64`, `Box<string>` for
// `app.Box`1<string>`, `Map<string, number>` for the library's map.
std::string typeScriptName(std::string_view machineType);

// The class alone, without type arguments: `Box`.
std::string typeScriptClass(std::string_view machineType);

// A function's name without the parts the compiler added: `Array.map` for
// `Array.map<number[],fn1>`, and `later` for `later<>body1`.
inline constexpr std::string_view kAnonymousFunction = "(anonymous)";
std::string typeScriptFunction(std::string_view machineName);

}  // namespace caldril::host
