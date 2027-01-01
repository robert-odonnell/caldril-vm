#include "runtime/vm/module_loader.h"
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "runtime/vm/module_format.h"
#include "runtime/vm/error_codes.h"
#include "common/base/trap_code.h"
#include "runtime/vm/vm_disasm.h"
#include "tools/tool_support.h"

namespace {

uint16_t readU16(const std::vector<uint8_t>& bytes, std::size_t offset) {
  return static_cast<uint16_t>(bytes[offset]) |
         static_cast<uint16_t>(static_cast<uint16_t>(bytes[offset + 1]) << 8U);
}

uint32_t readU32(const std::vector<uint8_t>& bytes, std::size_t offset) {
  return static_cast<uint32_t>(bytes[offset]) |
         (static_cast<uint32_t>(bytes[offset + 1]) << 8U) |
         (static_cast<uint32_t>(bytes[offset + 2]) << 16U) |
         (static_cast<uint32_t>(bytes[offset + 3]) << 24U);
}

std::string_view sectionName(uint32_t value) {
  using caldril::vm::SectionKind;
  switch (static_cast<SectionKind>(value)) {
    case SectionKind::STRINGS: return "STRINGS";
    case SectionKind::TYPES: return "TYPES";
    case SectionKind::CONSTS: return "CONSTS (DO NOT USE)";
    case SectionKind::CODE: return "CODE";
    case SectionKind::FUNCTIONS: return "FUNCTIONS";
    case SectionKind::RUNTIME: return "RUNTIME";
    case SectionKind::EXPORTS: return "EXPORTS";
    case SectionKind::DEBUG: return "DEBUG (DO NOT USE)";
    case SectionKind::TEMPLATES: return "TEMPLATES";
    case SectionKind::INSTANTIATIONS: return "INSTANTIATIONS";
    case SectionKind::CLASSES: return "CLASSES";
    case SectionKind::INTERFACES: return "INTERFACES (DO NOT USE)";
    case SectionKind::VTABLES: return "VTABLES";
    case SectionKind::ITABLES: return "ITABLES";
    case SectionKind::IMPORTS: return "IMPORTS";
    case SectionKind::GLOBALS: return "GLOBALS (DO NOT USE)";
    case SectionKind::TOKENS: return "TOKENS";
    case SectionKind::CLOSURES: return "CLOSURES";
    case SectionKind::SIGNATURES: return "SIGNATURES (DO NOT USE)";
    case SectionKind::MODULE_REFERENCES: return "MODULE_REFERENCES";
    case SectionKind::MODULE_INTERFACE: return "MODULE_INTERFACE (DO NOT USE)";
    case SectionKind::CUSTOM_SECTIONS: return "CUSTOM_SECTIONS (retired)";
    case SectionKind::SOURCE_ENTRIES: return "SOURCE_ENTRIES (retired)";
    case SectionKind::GENERIC_DISPATCH: return "GENERIC_DISPATCH";
    case SectionKind::MODULE_INIT: return "MODULE_INIT";
    case SectionKind::PROVISIONS: return "PROVISIONS";
    case SectionKind::SITES: return "SITES";
    case SectionKind::ORIGINS: return "ORIGINS";
    case SectionKind::DECLARATIONS: return "DECLARATIONS";
    case SectionKind::EXTENSIONS: return "EXTENSIONS (retired)";
    case SectionKind::EXPORT_CONFORMANCE: return "EXPORT_CONFORMANCE";
    case SectionKind::DEPENDENCY_DIGESTS: return "DEPENDENCY_DIGESTS";
    case SectionKind::NATIVE_TYPES: return "NATIVE_TYPES";
    case SectionKind::ERROR_CODES: return "ERROR_CODES";
  }
  return "UNKNOWN";
}

bool printHeaderAndSections(const std::vector<uint8_t>& bytes, std::string& error) {
  constexpr std::size_t headerSize = 16;
  constexpr std::size_t directoryEntrySize = 12;
  if (bytes.size() < headerSize) {
    error = "file is shorter than the RMOD header";
    return false;
  }

  const uint32_t magic = readU32(bytes, 0);
  const uint16_t version = readU16(bytes, 4);
  const uint16_t flags = readU16(bytes, 6);
  const uint32_t sectionCount = readU32(bytes, 8);
  const uint32_t directoryOffset = readU32(bytes, 12);
  const uint64_t directoryEnd = static_cast<uint64_t>(directoryOffset) +
                                static_cast<uint64_t>(sectionCount) * directoryEntrySize;
  if (directoryEnd > bytes.size()) {
    error = "section directory is outside the file";
    return false;
  }

  std::cout << "RMOD header\n"
            << "  magic: 0x" << std::hex << std::setw(8) << std::setfill('0')
            << magic << std::dec << '\n'
            << "  version: " << version << '\n'
            << "  flags: 0x" << std::hex << std::setw(4) << flags << std::dec << '\n'
            << "  sections: " << sectionCount << '\n'
            << "  directory-offset: " << directoryOffset << '\n'
            << "  file-size: " << bytes.size() << "\nsections\n";

  for (uint32_t index = 0; index < sectionCount; ++index) {
    const std::size_t offset = static_cast<std::size_t>(directoryOffset) +
                               static_cast<std::size_t>(index) * directoryEntrySize;
    const uint32_t kind = readU32(bytes, offset);
    const uint32_t payloadOffset = readU32(bytes, offset + 4);
    const uint32_t payloadSize = readU32(bytes, offset + 8);
    const uint64_t payloadEnd = static_cast<uint64_t>(payloadOffset) + payloadSize;
    if (payloadEnd > bytes.size()) {
      error = "section payload is outside the file";
      return false;
    }
    std::cout << "  [" << index << "] " << sectionName(kind)
              << " (" << kind << ") offset=" << payloadOffset
              << " size=" << payloadSize << '\n';
  }
  return true;
}

void printUsage() {
  std::cerr << "usage: caldril-disassemble <module.rmod>\n";
}

} // namespace

// spec: VM-DIAG-009(5)
int main(int argc, char** argv) {
  if (argc != 2) {
    printUsage();
    return 2;
  }

  const std::filesystem::path path(argv[1]);
  std::vector<uint8_t> bytes;
  std::string error;
  if (!caldril::tools::readFileBytes(path, bytes, error)) {
    std::cerr << "error: " << error << '\n';
    return 1;
  }
  if (!printHeaderAndSections(bytes, error)) {
    std::cerr << "error: " << error << '\n';
    return 1;
  }

  caldril::vm::ModuleImage image;
  if (!caldril::vm::readModuleFile(bytes, image, &error)) {
    std::cerr << "error: " << error << '\n';
    return 1;
  }

  std::string_view moduleName = "<unnamed>";
  if (image.moduleNameSid < image.stringPool.size())
    moduleName = image.stringPool[image.moduleNameSid];
  const auto importCount = image.rmodImports.size();
  const auto exportCount = image.rmodExportedTypes.size() +
      image.rmodExportedCallables.size() +
      image.rmodExportedTokens.size();
  std::cout << "module " << moduleName
            << " functions=" << image.functions.size()
            << " templates=" << image.rmodTemplates.size()
            << " imports=" << importCount
            << " exports=" << exportCount << '\n';
  // Host natives: what the module needs from its host, and
  // the type witnesses it carries for it.
  auto typeName = [&](uint32_t index) -> std::string {
    if (index >= image.rmodTypes.size())
      return "?";
    const auto& type = image.rmodTypes[index];
    if (type.kind != caldril::vm::RmodTypeKind::Nominal)
      return "#" + std::to_string(index);
    return image.scopedName(type.moduleIdentitySid, type.namespacePath, type.nameSid, '.');
  };
  for (const auto& layout : image.rmodTypeLayouts)
    for (const auto& field : layout.fields)
      if (field.outputNameSid != UINT32_MAX) {
        std::cout << (field.lookupOnly ? (layout.access & 7 ? "lookup " : "order ") : "output ") << typeName(layout.typeIndex)
                  << " offset=" << field.offset << " name=" << image.stringPool[field.outputNameSid]
                  << " type=" << field.typeIndex;
        if (field.presenceMask)
          std::cout << " presence=" << field.presenceField << " mask=0x" << std::hex
                    << field.presenceMask << std::dec;
        else std::cout << " presence=always";
        if (field.writePrefix) std::cout << " write-prefix=" << field.writePrefix;
        std::cout << "\n";
      }
  for (std::size_t index = 0; index < image.rmodImports.size(); ++index) {
    const auto& import = image.rmodImports[index];
    if (import.kind != caldril::vm::RmodImportKind::Native)
      continue;
    const auto& native = import.native;
    std::cout << "native #" << index << " " << native.library << "@" << native.version << " "
              << (native.isCreate ? "create<" + native.interfaceName + ">"
                                  : native.interfaceName + " " + native.symbol)
              << (native.isStatic ? " static" : "")
              << " arity=" << (import.signature.parameters.size() + native.receiverCount())
              << " rights=[";
    for (std::size_t right = 0; right < native.rights.size(); ++right)
      std::cout << (right ? "," : "") << native.rights[right];
    std::cout << "]\n";
  }
  for (const auto& witness : image.rmodNativeTypes) {
    std::cout << "native type " << typeName(witness.typeIndex) << " (";
    for (std::size_t field = 0; field < witness.fields.size(); ++field)
      std::cout << (field ? ", " : "") << witness.fields[field].name;
    std::cout << ")\n";
  }
  // The module's error codes, as THROW and handlers name them.
  for (std::size_t index = 0; index < image.rmodErrorCodes.size(); ++index) {
    const auto& entry = image.rmodErrorCodes[index];
    const auto operand = static_cast<uint16_t>(caldril::vm::kFirstProgramCodeOperand + index);
    std::cout << "error code #" << index << " "
              << caldril::vm::codeOperandText(image, operand);
    if (entry.kind == caldril::vm::RmodErrorCodeEntryKind::Import) {
      std::cout << " import #" << entry.importOrdinal;
      const auto& import = image.rmodImports[entry.importOrdinal];
      if (import.expectedPayloadType)
        std::cout << " payload=" << typeName(import.expectedPayloadType->typeIndex);
    } else {
      std::cout << (entry.exported ? " exported" : "");
      if (entry.payloadType)
        std::cout << " payload=" << typeName(entry.payloadType->typeIndex);
    }
    std::cout << "\n";
  }
  std::cout << caldril::vm::disasm(image);
  for (size_t i = 0; i < image.functions.size(); ++i)
    std::cout << caldril::vm::disasmRmodFunction(image, i);
  return 0;
}
