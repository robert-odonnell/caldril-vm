// VM Module Loader
//
// High-level API for loading serialized module files into the VM.
// 
// Workflow:
// 1. Deserialize module files from binary format
// 2. Link modules together (resolve imports/exports)
// 3. Verify bytecode and metadata
// 4. Return LoadedProgram ready for execution

#pragma once

#include "runtime/vm/module_image.h"
#include "runtime/vm/load_details.h"
#include <span>
#include <vector>
#include <string>
#include <string_view>

namespace caldril::vm {

// Result of loading modules
struct ModuleLoadResult {
  bool success = false;
  std::string error;
  LoadDetails details;
  LoadedProgram program;
  std::span<const ModuleImage> images; // View of program.ownedImages
};

std::string moduleFileContext(std::span<const ModuleImage> images);

// Standalone metadata reads check local layouts and dispatch signatures, refuse
// evidence requiring dependency verification, and execute no code.
bool loadModuleFromBytes(const std::vector<uint8_t>& data, ModuleImage& out, std::string* error = nullptr);

// Load a program from multiple serialized module files
// 
// Steps performed:
// 1. Deserialize all module files
// 2. Link modules (resolve imports to exports)
// 3. Verify all functions and bytecode
// 4. Return LoadedProgram ready for VM execution
//
// Parameters:
//   moduleFiles - Vector of serialized module binaries
//   result - Output containing either LoadedProgram or error
//   origins - Empty, or one diagnostic label per file
//
// Returns: true on success, false on error (check result.error)
bool loadModules(const std::vector<std::vector<uint8_t>>& moduleFiles, ModuleLoadResult& result,
                 const std::vector<std::string>& origins = {});
// Link and verify owned images already decoded with readModuleFile.
bool linkAndVerifyModules(std::vector<ModuleImage> images, ModuleLoadResult& result);

// Convenience: Load and verify a single module
// Useful for simple programs with no imports
bool loadSingleModule(const std::vector<uint8_t>& moduleFile, ModuleLoadResult& result);

} // namespace caldril::vm
