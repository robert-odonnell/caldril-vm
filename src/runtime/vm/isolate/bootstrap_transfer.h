#pragma once

#include "common/base/trap_code.h"
#include "runtime/vm/isolate/isolate_types.h"
#include <cstdint>
#include <string>

namespace caldril::vm {

class AuthorityTable;
class IMemoryManager;
struct LoadedProgram;

struct BootstrapTransferError {
  TrapCode code = TrapCode::None;
  std::string reason;
};

struct DecodedIsolateBootstrap {
  int32_t closureHandle = 0;
  int32_t argumentsHandle = 0;
  uint32_t closureTypeId = 0;
  uint16_t entryModuleIndex = 0;
  uint16_t entryFunctionIndex = 0;
};

// Captured capabilities are not copied as bits: the encoder resolves each one
// in the spawner's authority table (it must carry the delegate right), and the
// decoder mints a child-local binding without the receive or close rights.
bool encodeIsolateBootstrap(
    IMemoryManager& memory,
    const LoadedProgram& program,
    const AuthorityTable& authority,
    int32_t closureHandle,
    int32_t argumentsHandle,
    ByteVec& encoded,
    BootstrapTransferError& error);

bool decodeIsolateBootstrap(
    IMemoryManager& memory,
    const LoadedProgram& program,
    AuthorityTable& authority,
    const ByteVec& encoded,
    DecodedIsolateBootstrap& decoded,
    BootstrapTransferError& error);

}  // namespace caldril::vm
