// World-service protocol constants.
//
// Generated from caldril-contracts/services/*.json by Caldril.ServiceGen
// (the ServiceContractTests golden test runs it; set
// RILL_UPDATE_GENERATED=1 to rewrite). Do not edit.
//
// Wire layout: request and response fields appear in contract order and
// are decoded in sequence; an i32 is four little-endian bytes and an i64
// eight, an f32 is its four IEEE 754 binary32 bytes and an f64 its eight
// binary64 bytes, all little-endian, and a string (UTF-8) or bytes field
// carries a four-byte little-endian length and then that many bytes. A
// decoder ignores trailing bytes. Under the same contract identity, fields
// may be appended only to the top-level response of an existing operation.
// Its request shape and all embedded record shapes are frozen.

#pragma once
#include <cstdint>

namespace caldril::services {

inline constexpr uint32_t kRightDelegate = 1u << 2;
inline constexpr uint32_t kRightInvoke = 1u << 4;
inline constexpr uint32_t kRightRead = 1u << 5;
inline constexpr uint32_t kRightWrite = 1u << 6;

namespace console {
inline constexpr uint8_t kKind = 1;
inline constexpr uint32_t kVersion = 3;
enum class Op : uint32_t {
  Write = 1,
  WriteLine = 2,
  WriteByte = 3,
  ReadLine = 4,
  CanRead = 5,
  TryReadChar = 6,
  WriteErrorLine = 7,
};
enum class Error : int32_t {
  IoFailed = 1,
  BadRequest = 2,
};
}  // namespace console

namespace fs {
inline constexpr uint8_t kKind = 2;
inline constexpr uint32_t kVersion = 2;
enum class Op : uint32_t {
  Open = 1,
  Close = 2,
  Read = 3,
  Write = 4,
  Seek = 5,
};
enum class Error : int32_t {
  OpenFailed = 1,
  Denied = 2,
  InvalidHandle = 3,
  IoFailed = 4,
  BadRequest = 5,
};
}  // namespace fs

namespace clock {
inline constexpr uint8_t kKind = 3;
inline constexpr uint32_t kVersion = 3;
enum class Op : uint32_t {
  NowMs = 1,
  WallMs = 2,
};
enum class Error : int32_t {
  BadRequest = 1,
};
}  // namespace clock

namespace args {
inline constexpr uint8_t kKind = 4;
inline constexpr uint32_t kVersion = 2;
enum class Op : uint32_t {
  Count = 1,
  Get = 2,
};
enum class Error : int32_t {
  BadRequest = 1,
};
}  // namespace args

// Admission table: the binding must hold at least one of anyOfRights.
// Other fibers run while a request to an operation that `waits` is
// parked; any other holds its fiber's turn (VM-FIBER-013).
struct OperationContract {
  uint8_t kind;
  uint32_t op;
  uint32_t anyOfRights;
  bool waits;
};

inline constexpr OperationContract kOperations[] = {
  {1, 1, kRightWrite, false},  // console.write
  {1, 2, kRightWrite, false},  // console.writeLine
  {1, 3, kRightWrite, false},  // console.writeByte
  {1, 4, kRightRead, true},  // console.readLine
  {1, 5, kRightRead, false},  // console.canRead
  {1, 6, kRightRead, false},  // console.tryReadChar
  {1, 7, kRightWrite, false},  // console.writeErrorLine
  {2, 1, kRightRead | kRightWrite, false},  // fs.open
  {2, 2, kRightRead | kRightWrite, false},  // fs.close
  {2, 3, kRightRead, false},  // fs.read
  {2, 4, kRightWrite, false},  // fs.write
  {2, 5, kRightRead | kRightWrite, false},  // fs.seek
  {3, 1, kRightInvoke, false},  // clock.nowMs
  {3, 2, kRightInvoke, false},  // clock.wallMs
  {4, 1, kRightInvoke, false},  // args.count
  {4, 2, kRightInvoke, false},  // args.get
};

// What each service promises, as a host registers it: the identity a
// client binds against, and every right a grant for it may carry.
struct ServiceContractInfo {
  uint8_t kind;
  uint32_t contractId;
  uint32_t version;
  uint32_t rightsDomain;
};

inline constexpr ServiceContractInfo kContracts[] = {
  {1, 1999118142u, 3u, kRightRead | kRightWrite | kRightDelegate},  // rill.service.console
  {2, 2512241866u, 2u, kRightRead | kRightWrite | kRightDelegate},  // rill.service.fs
  {3, 3494826937u, 3u, kRightInvoke | kRightDelegate},  // rill.service.clock
  {4, 1005082872u, 2u, kRightInvoke | kRightDelegate},  // rill.service.args
};

}  // namespace caldril::services
