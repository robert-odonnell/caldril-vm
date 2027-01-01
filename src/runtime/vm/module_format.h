// Module File Format - Section-Based Serialization
//
// This file defines the section-based binary format for Caldril module files.
// 
// Layout:
// +-------------------+
// | FileHeader        |
// +-------------------+
// | SectionDirectory  |  (N entries)
// +-------------------+
// | Section Payloads  |  (blob data, referenced by directory offsets)
// +-------------------+
//
// All integers are little-endian
// Variable-length integers use LEB128 (varu = unsigned, vars = signed)

#pragma once

#include "runtime/vm/module_image.h"
#include <vector>
#include <cstdint>
#include <string>

namespace caldril::vm {

struct LoadDetails;

// Magic number for Caldril module files: "RMOD"
constexpr uint32_t kModuleMagic = 0x444F4D52;

// Current module format version
// spec: RMOD-ENVELOPE-001(1)
constexpr uint16_t kModuleFormatVersion = 10;

// File header flags
constexpr uint16_t kFlagLittleEndian = 0x0001;
constexpr uint16_t kFlagStructuredFormat = 0x0002;
constexpr uint16_t kModuleFlags = kFlagLittleEndian | kFlagStructuredFormat;

// Accepted RMOD v6 profile 6.4 bounds the directory independently of known tags.
constexpr uint32_t kMaxModuleSectionCount = 37;

// Section kinds
enum class SectionKind : uint32_t {
  STRINGS = 1,         // String pool
  TYPES = 2,           // Type definitions
  CONSTS = 3,          // Reserved: DO NOT USE
  CODE = 4,            // Bytecode
  FUNCTIONS = 5,       // Function metadata (includes namespace paths)
  RUNTIME = 6,         // Runtime metadata
  EXPORTS = 7,         // Exported symbols
  DEBUG = 8,           // Reserved: DO NOT USE; debug spans live in bodies
  TEMPLATES = 9,       // Template definitions
  INSTANTIATIONS = 10, // Template instantiations
  CLASSES = 11,        // Class layouts
  INTERFACES = 12,     // Reserved: DO NOT USE; use TYPES/EXPORTS/ITABLES
  VTABLES = 13,        // Virtual method tables
  ITABLES = 14,        // Interface method tables
  IMPORTS = 15,        // Import specifications
  GLOBALS = 16,        // Reserved: DO NOT USE
  TOKENS = 17,         // Dependency injection tokens
  CLOSURES = 18,       // Closure information
  SIGNATURES = 19,     // Reserved: DO NOT USE; signatures are embedded
  MODULE_REFERENCES = 20, // Module reference names
  MODULE_INTERFACE = 21, // Reserved: DO NOT USE; use IMPORTS/EXPORTS/TYPES
  EXPORT_CONFORMANCE = 24,
  CUSTOM_SECTIONS = 25, // Retired: refused by name
  EXTENSIONS = 26,     // Retired: refused by name
  SOURCE_ENTRIES = 27, // Retired: refused by name
  ERROR_CODES = 28,    // Module-defined error codes
  GENERIC_DISPATCH = 29,  // Classes' generic slots
  MODULE_INIT = 30,    // Module initializer and state
  DECLARATIONS = 31,  // A library's source-language declarations
  PROVISIONS = 32,
  SITES = 33,
  ORIGINS = 34,
  DEPENDENCY_DIGESTS = 23,
  NATIVE_TYPES = 22    // Type witnesses of the native boundary
};

// File header
struct FileHeader {
  uint32_t magic = kModuleMagic;
  uint16_t version = kModuleFormatVersion;
  uint16_t flags = kModuleFlags;
  uint32_t sectionCount = 0;
  uint32_t dirOffset = 0; // Offset to section directory (usually right after header)
};

// Section directory entry
struct SectionDirEntry {
  SectionKind kind;
  uint32_t offset; // Absolute file offset to payload
  uint32_t size;   // Payload byte length
};

// Read a ModuleImage from a section-based binary format.
bool readModuleFile(const std::vector<uint8_t>& data, ModuleImage& out, std::string* error = nullptr,
                    LoadDetails* details = nullptr);

} // namespace caldril::vm
