#pragma once

// Names for a program's variables and fields, as the debugger reads them.
//
// A module says which slot holds a local but not what the source called it:
// emission addresses a local by its slot. The compiler writes the names beside
// the module in an `.rdbg` sidecar, which this reads. A sidecar belongs to one
// build of its module and names that build's digest. A missing one, one of
// another build and one this cannot read each cost only the names, never the
// session, and each is reported: names are used whole or not at all.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace caldril::host {

// How a local was declared, which is worth showing beside its value.
enum class LocalKind : uint8_t {
  Let,
  Mutable,
  Parameter,
};

// Where a frame keeps a variable, and the code in which it is there.
struct LocalName {
  uint32_t slot = 0;
  std::string name;
  LocalKind kind{LocalKind::Let};
  // The fields to read in turn from the slot's object: a variable a closure
  // shares lives in a cell, and what a closure captured in its environment.
  std::vector<uint32_t> fields;
  // Code offsets, each from its first up to its second; none is all of them.
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  std::string type;  // The type the source gives it; empty when it says none

  bool holdsAt(uint32_t pc) const;
};

// A variable of a source file's top level, which the file's module object holds:
// its field there, and what says that it has a value.
struct ModuleVariableName {
  uint32_t field = 0;
  std::string name;
  LocalKind kind{LocalKind::Let};
  // The declarations the file must have run, as its stage counts them.
  uint32_t ordinal = 0;
  // The field that says whether it has been assigned, when it has one.
  std::optional<uint32_t> assigned;
  std::string type;  // As LocalName's
};

// A function's variables, and how a call stack and a step treat it.
struct FunctionNames {
  std::vector<LocalName> locals;
  std::string name;  // What the source calls it, where that is not its own name
  // The bytes of its source. An instruction that spans all of them is one the
  // compiler added, such as the return at its end.
  std::optional<std::pair<uint32_t, uint32_t>> span;
  bool isAdapter = false;  // It only runs another function
};

// A field, and for an optional member the bit that says the member is there.
struct FieldName {
  std::string name;
  std::optional<std::pair<uint32_t, uint32_t>> presence;  // The field, and its mask
  std::string type;  // As LocalName's
};
using TypeFields = std::map<uint32_t, FieldName>;  // By ordinal

// One source file's variables, and where the module's state keeps its object.
struct ModuleFileNames {
  uint32_t field = 0;  // The file's module object, in the module's state
  uint32_t stage = 0;  // The count of declarations run, in the module object
  std::vector<ModuleVariableName> variables;
};

enum class DebugNamesStatus : uint8_t {
  Loaded,
  Missing,     // There is no sidecar
  Mismatched,  // It names another build of the module
  Unreadable,  // It is not in the format this reader knows, or is damaged
};

// The names one program carries, by module index and function index, and the
// field names of the types it declares.
class DebugNames {
public:
  // Read the sidecar beside a module, for the module at that load index, whose
  // loaded bytes have this SHA-256 in lower-case hexadecimal. Anything but
  // Loaded leaves the names as they were.
  DebugNamesStatus load(uint32_t moduleIndex, const std::string& modulePath,
                        std::string_view moduleDigest);

  static std::string sidecarPath(const std::string& modulePath);

  bool hasModule(uint32_t moduleIndex) const { return modules.contains(moduleIndex); }

  // The record of one of the module's own functions; null for a function it has
  // none of, which one stamped from a generic body is.
  const FunctionNames* function(uint32_t moduleIndex, uint32_t functionIndex) const;

  // A generic body's, by the function's name and the source offset its code
  // starts at: a stamped function's index means nothing to the compiler.
  const FunctionNames* genericFunction(uint32_t moduleIndex, const std::string& name,
                                       uint32_t sourceStart) const;

  // The top-level variables of one source file of the module, by the document
  // path the module was compiled with; null for a file that has none.
  const ModuleFileNames* moduleFile(uint32_t moduleIndex, const std::string& path) const;

  // The name of one field of a type, by the name the machine reports for that
  // type and the ordinal its layout gives the field. A generic type is named
  // once, by its definition, so a request for `Std.Map`2<string, i32>` finds
  // the fields declared on `Std.Map`2`.
  const std::string* field(const std::string& typeName, uint32_t ordinal) const;

  // Every field of that type; null for a type no sidecar names.
  const TypeFields* fields(const std::string& typeName) const;

  bool empty() const { return modules.empty(); }

private:
  struct ModuleNames {
    std::map<uint32_t, FunctionNames> functions;
    std::map<std::pair<std::string, uint32_t>, FunctionNames> generics;
    std::map<std::string, ModuleFileNames> files;
    // Type display name -> its fields' names, by ordinal.
    std::map<std::string, TypeFields> types;
  };
  static bool parse(std::istream& input, std::string_view moduleDigest, ModuleNames& names,
                    bool& mismatched);

  std::map<uint32_t, ModuleNames> modules;
};

}  // namespace caldril::host
