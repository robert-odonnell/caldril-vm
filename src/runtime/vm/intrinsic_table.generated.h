// Generated from caldril-contracts/intrinsics.json by `rl run intrinsics.generate`.
// Do not edit: change the table and regenerate (`rl run intrinsics.check` holds them equal).
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "runtime/vm/grants.h"

namespace caldril::vm {

// Stable RMOD v6 intrinsic identifiers consumed by CALL_INTRINSIC.
enum class IntrinsicId : uint16_t {
  None = 0,
  PrintI32 = 1, // retired
  Assert = 2,
  Exit = 3, // retired
  PrintBool = 4, // retired
  PrintString = 5, // retired
  StringLength = 6, // retired
  StringConcat = 7,
  Substring = 8, // retired
  StringCompare = 9,
  ArrayNewLegacy = 10, // retired
  ArrayGet = 11,
  ArraySet = 12,
  ArrayLength = 13,
  GcCollect = 14, // retired
  IteratorGet = 15, // retired
  IteratorMoveNext = 16, // retired
  IteratorCurrent = 17, // retired
  IteratorDispose = 18, // retired
  IteratorDisposeCount = 19, // retired
  FiberSpawn = 20,
  FiberYield = 21,
  FiberJoin = 22, // retired
  ArrayNew = 23,
  ConsoleWrite = 24, // retired
  ConsoleWriteLine = 25, // retired
  ConsoleReadLine = 26, // retired
  FileOpen = 27, // retired
  FileClose = 28, // retired
  FileRead = 29, // retired
  FileWrite = 30, // retired
  FileSeek = 31, // retired
  TimeNowMilliseconds = 32, // retired
  TimeSleepMilliseconds = 33, // retired
  ArgumentsCount = 34, // retired
  ArgumentsGet = 35, // retired
  StringToUtf8 = 36,
  StringFromUtf8 = 37,
  ParseI32 = 38, // retired
  I32ToString = 39, // retired
  BoolToString = 40,
  StringStartsWith = 41, // retired
  ConsoleCanRead = 42, // retired
  ConsoleTryReadCharacter = 43, // retired
  ConsoleWriteByte = 44, // retired
  StringByteLength = 45,
  StringByteAt = 46,
  StringStartsWithAt = 47,
  FiberCancelSourceNew = 48,
  FiberCancel = 49,
  FiberIsCancelled = 50,
  FiberSpawnWithCancel = 51,
  BoxI32 = 52, // retired
  UnboxI32 = 53, // retired
  BoxBool = 54,
  UnboxBool = 55, // retired
  ArraySlice = 56,
  ArrayResize = 57, // retired
  ArrayPush = 58, // retired
  ArrayPop = 59, // retired
  Ok = 60, // retired
  Fail = 61, // retired
  ResultOk = 62,
  ResultError = 63,
  ResultGet = 64, // retired
  Console = 65, // retired
  FileSystem = 66, // retired
  Time = 67, // retired
  ResultGetOr = 68, // retired
  OkTyped = 69, // retired
  ResultGetTyped = 70,
  ResultGetOrTyped = 71, // retired
  TokenGetTypeId = 72, // retired
  TokenGetId = 73, // retired
  TokenGetName = 74, // retired
  OkWithToken = 75, // retired
  ResultGetWithToken = 76, // retired
  ResultGetOrWithToken = 77, // retired
  PortCreate = 78, // retired
  PortSend = 79, // retired
  PortTryReceive = 80, // retired
  PortReceive = 81, // retired
  IsolateSpawn = 82, // retired
  IsolateJoin = 83,
  IsolateCancel = 84,
  Cast = 85,
  TypeTest = 86,
  Promote = 87, // retired
  IsolateSpawnClosure = 88, // retired
  MailboxCreate = 89,
  MailboxSend = 90,
  MailboxTryReceive = 91, // retired
  MailboxReceive = 92,
  MailboxClose = 93,
  MailboxAttenuate = 94,
  MailboxSendWith = 95,
  MailboxTakeCaps = 96,
  IsolateSpawnGranted = 97,
  GrantRights = 98,
  GrantLookup = 99,
  ServiceRequest = 100,
  F32ToString = 101, // retired
  I64ToString = 102, // retired
  F64ToString = 103, // retired
  StringParseI32 = 104, // retired
  StringParseU8 = 105, // retired
  StringParseI64 = 106, // retired
  StringParseF32 = 107, // retired
  StringParseF64 = 108, // retired
  BoxU8 = 109, // retired
  UnboxU8 = 110, // retired
  BoxF32 = 111, // retired
  UnboxF32 = 112, // retired
  BoxI64 = 113, // retired
  UnboxI64 = 114, // retired
  BoxF64 = 115,
  UnboxF64 = 116, // retired
  F64Sqrt = 117,
  F64Floor = 118,
  F64Ceil = 119,
  F64Round = 120, // retired
  F64Trunc = 121,
  F64Pow = 122,
  F64Exp = 123,
  F64Log = 124,
  F64Sin = 125,
  F64Cos = 126,
  F64Atan2 = 127,
  EqualsBuiltin = 128,
  HashBuiltin = 129,
  InterfaceOf = 130, // retired
  ToObject = 131,
  FormatBuiltin = 132,
  F32ToBits = 133, // retired
  F32FromBits = 134, // retired
  F64ToBits = 135, // retired
  F64FromBits = 136, // retired
  ServiceBind = 137,
  TrapSetMessage = 138,
  TrapMessage = 139,
  F64Remainder = 140,
  ModuleConstantAcquire = 141, // retired
  ModuleConstantPublish = 142, // retired
  ModuleConstantAbort = 143, // retired
  ArrayAppend = 144,
  SourceNumberToString = 145,
  F64Tan = 146,
  F64Asin = 147,
  ArrayTruncate = 148,
  F64Acos = 149,
  F64Atan = 150,
  F64Sinh = 151,
  F64Cosh = 152,
  F64Tanh = 153,
  F64Asinh = 154,
  F64Acosh = 155,
  F64Atanh = 156,
  F64Log2 = 157,
  F64Log10 = 158,
  F64Log1p = 159,
  F64Expm1 = 160,
  F64Cbrt = 161,
  FiberCurrentId = 162,
  InstanceTypeIdentity = 163, // retired
  TrapRaise = 164,
  StringCodePoints = 165,
  StringAdvance = 166,
  StringIndexOf = 167,
  TrapSetPayload = 168,
  TrapPayload = 169,
  IsClosure = 170,
  ModuleState = 171,
  ModuleStatePublish = 172,
  StringCut = 179,
  FiberAwait = 188,
  StringParseF64OrNan = 195,
  ProviderCreate = 196,
  ProviderNotFound = 197,
  IsolateOutcome = 198,
  RequestsInbox = 199, // retired
  RequestsRequireReply = 200, // retired
  JsonParse = 201, // retired
  JsonWrite = 202, // retired
  WeakTableNew = 203,
  WeakTableGet = 204,
  WeakTableSet = 205,
  WeakTableHas = 206,
  WeakTableDelete = 207,
  BigIntFromI64 = 208, // retired
  BigIntFromU64 = 209, // retired
  BigIntFromF64 = 210,
  BigIntToI64 = 211, // retired
  BigIntToU64 = 212, // retired
  BigIntToF64 = 213,
  BigIntParse = 214,
  BigIntFormat = 215,
  BigIntUnary = 216,
  BigIntBinary = 217,
  BigIntCompare = 218,
  BigIntCompareNumber = 219,
  BigIntNarrow = 220,
  RegexCheck = 221,
  RegexMatch = 222,
  ByteStorageNew = 223,
  ByteStorageView = 224,
  ByteStorageMetadata = 225,
  ByteStorageBuffer = 226,
  ByteStorageReadNumber = 227,
  ByteStorageWriteNumber = 228,
  ByteStorageReadBigInt = 229,
  ByteStorageWriteBigInt = 230,
  ByteStorageRange = 231,
  ByteStorageSet = 232,
  ByteStorageFillNumber = 233,
  ByteStorageFillBigInt = 234,
  ByteStorageCopyWithin = 235,
  ByteStorageFromBytes = 236,
  ByteStorageToBytes = 237,
  ByteStorageReverse = 238,
  StringToUpperCase = 239,
  StringToLowerCase = 240,
  FiberStart = 241,
  FiberAwaitTurn = 242,
  FiberTurn = 243,
  TimerWait = 244,
  IsArray = 245,
  ArrayGetObject = 246,
  RandomNext = 250,
  StringUnitLength = 251,
  StringUnitAt = 252,
  StringUnitSlice = 253,
  StringUnitIndexOf = 254,
  StringUnitLastIndexOf = 255,
  StringUnitCompare = 256,
  StringFromUnit = 257,
  StringWellFormed = 258,
  RegexUnitCheck = 259,
  RegexUnitMatch = 260,
  WeakRefNew = 261,
  WeakRefDeref = 262,
  OutputMember = 263, // retired
  ReadJson = 264,
  RenderValue = 265,
  LayoutSupports = 266,
  LayoutRead = 267,
  LayoutHas = 268,
  LayoutWrite = 269,
};

constexpr uint16_t kLastIntrinsicId = 269;

// Retired identities stay reserved (INTRINSIC-005) and both verifiers refuse
// a call to one.
constexpr bool isRetiredIntrinsicId(uint16_t id) {
  switch (id) {
    case 1: // PrintI32
    case 3: // Exit
    case 4: // PrintBool
    case 5: // PrintString
    case 6: // StringLength
    case 8: // Substring
    case 10: // ArrayNewLegacy
    case 14: // GcCollect
    case 15: // IteratorGet
    case 16: // IteratorMoveNext
    case 17: // IteratorCurrent
    case 18: // IteratorDispose
    case 19: // IteratorDisposeCount
    case 22: // FiberJoin
    case 24: // ConsoleWrite
    case 25: // ConsoleWriteLine
    case 26: // ConsoleReadLine
    case 27: // FileOpen
    case 28: // FileClose
    case 29: // FileRead
    case 30: // FileWrite
    case 31: // FileSeek
    case 32: // TimeNowMilliseconds
    case 33: // TimeSleepMilliseconds
    case 34: // ArgumentsCount
    case 35: // ArgumentsGet
    case 38: // ParseI32
    case 39: // I32ToString
    case 41: // StringStartsWith
    case 42: // ConsoleCanRead
    case 43: // ConsoleTryReadCharacter
    case 44: // ConsoleWriteByte
    case 52: // BoxI32
    case 53: // UnboxI32
    case 55: // UnboxBool
    case 57: // ArrayResize
    case 58: // ArrayPush
    case 59: // ArrayPop
    case 60: // Ok
    case 61: // Fail
    case 64: // ResultGet
    case 65: // Console
    case 66: // FileSystem
    case 67: // Time
    case 68: // ResultGetOr
    case 69: // OkTyped
    case 71: // ResultGetOrTyped
    case 72: // TokenGetTypeId
    case 73: // TokenGetId
    case 74: // TokenGetName
    case 75: // OkWithToken
    case 76: // ResultGetWithToken
    case 77: // ResultGetOrWithToken
    case 78: // PortCreate
    case 79: // PortSend
    case 80: // PortTryReceive
    case 81: // PortReceive
    case 82: // IsolateSpawn
    case 87: // Promote
    case 88: // IsolateSpawnClosure
    case 91: // MailboxTryReceive
    case 101: // F32ToString
    case 102: // I64ToString
    case 103: // F64ToString
    case 104: // StringParseI32
    case 105: // StringParseU8
    case 106: // StringParseI64
    case 107: // StringParseF32
    case 108: // StringParseF64
    case 109: // BoxU8
    case 110: // UnboxU8
    case 111: // BoxF32
    case 112: // UnboxF32
    case 113: // BoxI64
    case 114: // UnboxI64
    case 116: // UnboxF64
    case 120: // F64Round
    case 130: // InterfaceOf
    case 133: // F32ToBits
    case 134: // F32FromBits
    case 135: // F64ToBits
    case 136: // F64FromBits
    case 141: // ModuleConstantAcquire
    case 142: // ModuleConstantPublish
    case 143: // ModuleConstantAbort
    case 163: // InstanceTypeIdentity
    case 199: // RequestsInbox
    case 200: // RequestsRequireReply
    case 201: // JsonParse
    case 202: // JsonWrite
    case 208: // BigIntFromI64
    case 209: // BigIntFromU64
    case 211: // BigIntToI64
    case 212: // BigIntToU64
    case 263: // OutputMember
      return true;
    default:
      return false;
  }
}

// Machine argument counts, indexed by IntrinsicId. Entry zero is invalid.
constexpr uint8_t kUnassignedArity = 0xff;
constexpr std::array<uint8_t, kLastIntrinsicId + 1> kIntrinsicArgumentCounts = {{
  0, // 0
  1, // 1 PrintI32
  1, // 2 Assert
  1, // 3 Exit
  1, // 4 PrintBool
  1, // 5 PrintString
  1, // 6 StringLength
  2, // 7 StringConcat
  3, // 8 Substring
  2, // 9 StringCompare
  1, // 10 ArrayNewLegacy
  2, // 11 ArrayGet
  3, // 12 ArraySet
  1, // 13 ArrayLength
  0, // 14 GcCollect
  1, // 15 IteratorGet
  1, // 16 IteratorMoveNext
  1, // 17 IteratorCurrent
  1, // 18 IteratorDispose
  0, // 19 IteratorDisposeCount
  1, // 20 FiberSpawn
  0, // 21 FiberYield
  1, // 22 FiberJoin
  3, // 23 ArrayNew
  1, // 24 ConsoleWrite
  1, // 25 ConsoleWriteLine
  0, // 26 ConsoleReadLine
  2, // 27 FileOpen
  1, // 28 FileClose
  4, // 29 FileRead
  4, // 30 FileWrite
  3, // 31 FileSeek
  0, // 32 TimeNowMilliseconds
  1, // 33 TimeSleepMilliseconds
  0, // 34 ArgumentsCount
  1, // 35 ArgumentsGet
  1, // 36 StringToUtf8
  1, // 37 StringFromUtf8
  1, // 38 ParseI32
  1, // 39 I32ToString
  1, // 40 BoolToString
  2, // 41 StringStartsWith
  0, // 42 ConsoleCanRead
  0, // 43 ConsoleTryReadCharacter
  1, // 44 ConsoleWriteByte
  1, // 45 StringByteLength
  2, // 46 StringByteAt
  3, // 47 StringStartsWithAt
  0, // 48 FiberCancelSourceNew
  1, // 49 FiberCancel
  1, // 50 FiberIsCancelled
  2, // 51 FiberSpawnWithCancel
  2, // 52 BoxI32
  1, // 53 UnboxI32
  2, // 54 BoxBool
  1, // 55 UnboxBool
  3, // 56 ArraySlice
  2, // 57 ArrayResize
  2, // 58 ArrayPush
  1, // 59 ArrayPop
  1, // 60 Ok
  1, // 61 Fail
  1, // 62 ResultOk
  1, // 63 ResultError
  1, // 64 ResultGet
  0, // 65 Console
  0, // 66 FileSystem
  0, // 67 Time
  2, // 68 ResultGetOr
  2, // 69 OkTyped
  2, // 70 ResultGetTyped
  3, // 71 ResultGetOrTyped
  1, // 72 TokenGetTypeId
  1, // 73 TokenGetId
  1, // 74 TokenGetName
  2, // 75 OkWithToken
  2, // 76 ResultGetWithToken
  3, // 77 ResultGetOrWithToken
  0, // 78 PortCreate
  2, // 79 PortSend
  1, // 80 PortTryReceive
  1, // 81 PortReceive
  2, // 82 IsolateSpawn
  1, // 83 IsolateJoin
  1, // 84 IsolateCancel
  2, // 85 Cast
  2, // 86 TypeTest
  2, // 87 Promote
  2, // 88 IsolateSpawnClosure
  1, // 89 MailboxCreate
  2, // 90 MailboxSend
  1, // 91 MailboxTryReceive
  1, // 92 MailboxReceive
  1, // 93 MailboxClose
  2, // 94 MailboxAttenuate
  3, // 95 MailboxSendWith
  1, // 96 MailboxTakeCaps
  3, // 97 IsolateSpawnGranted
  1, // 98 GrantRights
  1, // 99 GrantLookup
  4, // 100 ServiceRequest
  1, // 101 F32ToString
  1, // 102 I64ToString
  1, // 103 F64ToString
  2, // 104 StringParseI32
  2, // 105 StringParseU8
  2, // 106 StringParseI64
  2, // 107 StringParseF32
  2, // 108 StringParseF64
  2, // 109 BoxU8
  1, // 110 UnboxU8
  2, // 111 BoxF32
  1, // 112 UnboxF32
  2, // 113 BoxI64
  1, // 114 UnboxI64
  2, // 115 BoxF64
  1, // 116 UnboxF64
  1, // 117 F64Sqrt
  1, // 118 F64Floor
  1, // 119 F64Ceil
  1, // 120 F64Round
  1, // 121 F64Trunc
  2, // 122 F64Pow
  1, // 123 F64Exp
  1, // 124 F64Log
  1, // 125 F64Sin
  1, // 126 F64Cos
  2, // 127 F64Atan2
  3, // 128 EqualsBuiltin
  2, // 129 HashBuiltin
  3, // 130 InterfaceOf
  2, // 131 ToObject
  2, // 132 FormatBuiltin
  1, // 133 F32ToBits
  1, // 134 F32FromBits
  1, // 135 F64ToBits
  1, // 136 F64FromBits
  3, // 137 ServiceBind
  1, // 138 TrapSetMessage
  0, // 139 TrapMessage
  2, // 140 F64Remainder
  1, // 141 ModuleConstantAcquire
  2, // 142 ModuleConstantPublish
  1, // 143 ModuleConstantAbort
  2, // 144 ArrayAppend
  1, // 145 SourceNumberToString
  1, // 146 F64Tan
  1, // 147 F64Asin
  2, // 148 ArrayTruncate
  1, // 149 F64Acos
  1, // 150 F64Atan
  1, // 151 F64Sinh
  1, // 152 F64Cosh
  1, // 153 F64Tanh
  1, // 154 F64Asinh
  1, // 155 F64Acosh
  1, // 156 F64Atanh
  1, // 157 F64Log2
  1, // 158 F64Log10
  1, // 159 F64Log1p
  1, // 160 F64Expm1
  1, // 161 F64Cbrt
  0, // 162 FiberCurrentId
  1, // 163 InstanceTypeIdentity
  1, // 164 TrapRaise
  3, // 165 StringCodePoints
  3, // 166 StringAdvance
  3, // 167 StringIndexOf
  1, // 168 TrapSetPayload
  0, // 169 TrapPayload
  1, // 170 IsClosure
  0, // 171 ModuleState
  1, // 172 ModuleStatePublish
  kUnassignedArity, // 173
  kUnassignedArity, // 174
  kUnassignedArity, // 175
  kUnassignedArity, // 176
  kUnassignedArity, // 177
  kUnassignedArity, // 178
  3, // 179 StringCut
  kUnassignedArity, // 180
  kUnassignedArity, // 181
  kUnassignedArity, // 182
  kUnassignedArity, // 183
  kUnassignedArity, // 184
  kUnassignedArity, // 185
  kUnassignedArity, // 186
  kUnassignedArity, // 187
  1, // 188 FiberAwait
  kUnassignedArity, // 189
  kUnassignedArity, // 190
  kUnassignedArity, // 191
  kUnassignedArity, // 192
  kUnassignedArity, // 193
  kUnassignedArity, // 194
  1, // 195 StringParseF64OrNan
  2, // 196 ProviderCreate
  4, // 197 ProviderNotFound
  3, // 198 IsolateOutcome
  0, // 199 RequestsInbox
  1, // 200 RequestsRequireReply
  2, // 201 JsonParse
  2, // 202 JsonWrite
  0, // 203 WeakTableNew
  2, // 204 WeakTableGet
  3, // 205 WeakTableSet
  2, // 206 WeakTableHas
  2, // 207 WeakTableDelete
  1, // 208 BigIntFromI64
  1, // 209 BigIntFromU64
  1, // 210 BigIntFromF64
  1, // 211 BigIntToI64
  1, // 212 BigIntToU64
  1, // 213 BigIntToF64
  2, // 214 BigIntParse
  2, // 215 BigIntFormat
  2, // 216 BigIntUnary
  3, // 217 BigIntBinary
  2, // 218 BigIntCompare
  2, // 219 BigIntCompareNumber
  3, // 220 BigIntNarrow
  2, // 221 RegexCheck
  5, // 222 RegexMatch
  2, // 223 ByteStorageNew
  5, // 224 ByteStorageView
  2, // 225 ByteStorageMetadata
  1, // 226 ByteStorageBuffer
  4, // 227 ByteStorageReadNumber
  5, // 228 ByteStorageWriteNumber
  4, // 229 ByteStorageReadBigInt
  5, // 230 ByteStorageWriteBigInt
  4, // 231 ByteStorageRange
  3, // 232 ByteStorageSet
  4, // 233 ByteStorageFillNumber
  4, // 234 ByteStorageFillBigInt
  4, // 235 ByteStorageCopyWithin
  1, // 236 ByteStorageFromBytes
  1, // 237 ByteStorageToBytes
  1, // 238 ByteStorageReverse
  1, // 239 StringToUpperCase
  1, // 240 StringToLowerCase
  1, // 241 FiberStart
  1, // 242 FiberAwaitTurn
  0, // 243 FiberTurn
  1, // 244 TimerWait
  1, // 245 IsArray
  2, // 246 ArrayGetObject
  kUnassignedArity, // 247
  kUnassignedArity, // 248
  kUnassignedArity, // 249
  0, // 250 RandomNext
  1, // 251 StringUnitLength
  2, // 252 StringUnitAt
  3, // 253 StringUnitSlice
  3, // 254 StringUnitIndexOf
  3, // 255 StringUnitLastIndexOf
  2, // 256 StringUnitCompare
  1, // 257 StringFromUnit
  1, // 258 StringWellFormed
  2, // 259 RegexUnitCheck
  5, // 260 RegexUnitMatch
  1, // 261 WeakRefNew
  1, // 262 WeakRefDeref
  2, // 263 OutputMember
  3, // 264 ReadJson
  5, // 265 RenderValue
  2, // 266 LayoutSupports
  2, // 267 LayoutRead
  3, // 268 LayoutHas
  3, // 269 LayoutWrite
}};

// spec: INTRINSIC-003(1)
constexpr std::optional<uint8_t> intrinsicArgumentCountFromId(uint16_t id) {
  if (id == 0 || id > kLastIntrinsicId || kIntrinsicArgumentCounts[id] == kUnassignedArity)
    return std::nullopt;
  return kIntrinsicArgumentCounts[id];
}

// The name a diagnostic or a disassembly gives an intrinsic: its Prelude name
// when it has one, its table name otherwise; nullptr for an unassigned id.
constexpr const char* intrinsicName(uint16_t id) {
  switch (id) {
    case 1: return "PrintI32";
    case 2: return "assert";
    case 3: return "Exit";
    case 4: return "PrintBool";
    case 5: return "PrintString";
    case 6: return "StringLength";
    case 7: return "string_concat";
    case 8: return "Substring";
    case 9: return "string_compare";
    case 10: return "ArrayNewLegacy";
    case 11: return "array_get";
    case 12: return "array_set";
    case 13: return "array_length";
    case 14: return "GcCollect";
    case 15: return "IteratorGet";
    case 16: return "IteratorMoveNext";
    case 17: return "IteratorCurrent";
    case 18: return "IteratorDispose";
    case 19: return "IteratorDisposeCount";
    case 20: return "fiber_spawn";
    case 21: return "fiber_yield";
    case 22: return "FiberJoin";
    case 23: return "array_new";
    case 24: return "ConsoleWrite";
    case 25: return "ConsoleWriteLine";
    case 26: return "ConsoleReadLine";
    case 27: return "FileOpen";
    case 28: return "FileClose";
    case 29: return "FileRead";
    case 30: return "FileWrite";
    case 31: return "FileSeek";
    case 32: return "TimeNowMilliseconds";
    case 33: return "TimeSleepMilliseconds";
    case 34: return "ArgumentsCount";
    case 35: return "ArgumentsGet";
    case 36: return "string_to_bytes_utf8";
    case 37: return "string_from_bytes_utf8";
    case 38: return "ParseI32";
    case 39: return "I32ToString";
    case 40: return "bool_to_string";
    case 41: return "StringStartsWith";
    case 42: return "ConsoleCanRead";
    case 43: return "ConsoleTryReadCharacter";
    case 44: return "ConsoleWriteByte";
    case 45: return "string_byte_length";
    case 46: return "string_byte_at";
    case 47: return "string_starts_with_at";
    case 48: return "fiber_cancel_source_new";
    case 49: return "fiber_cancel";
    case 50: return "fiber_is_cancelled";
    case 51: return "fiber_spawn_with_cancel";
    case 52: return "BoxI32";
    case 53: return "UnboxI32";
    case 54: return "box_bool";
    case 55: return "UnboxBool";
    case 56: return "array_slice";
    case 57: return "ArrayResize";
    case 58: return "ArrayPush";
    case 59: return "ArrayPop";
    case 60: return "Ok";
    case 61: return "Fail";
    case 62: return "result_ok";
    case 63: return "result_error";
    case 64: return "ResultGet";
    case 65: return "Console";
    case 66: return "FileSystem";
    case 67: return "Time";
    case 68: return "ResultGetOr";
    case 69: return "OkTyped";
    case 70: return "result_get";
    case 71: return "ResultGetOrTyped";
    case 72: return "TokenGetTypeId";
    case 73: return "TokenGetId";
    case 74: return "TokenGetName";
    case 75: return "OkWithToken";
    case 76: return "ResultGetWithToken";
    case 77: return "ResultGetOrWithToken";
    case 78: return "PortCreate";
    case 79: return "PortSend";
    case 80: return "PortTryReceive";
    case 81: return "PortReceive";
    case 82: return "IsolateSpawn";
    case 83: return "isolate_join";
    case 84: return "isolate_cancel";
    case 85: return "cast";
    case 86: return "type_test";
    case 87: return "Promote";
    case 88: return "IsolateSpawnClosure";
    case 89: return "mailbox_create";
    case 90: return "mailbox_send";
    case 91: return "MailboxTryReceive";
    case 92: return "mailbox_receive";
    case 93: return "mailbox_close";
    case 94: return "mailbox_attenuate";
    case 95: return "mailbox_send_with";
    case 96: return "mailbox_take_caps";
    case 97: return "isolate_spawn_granted";
    case 98: return "grant_rights";
    case 99: return "grant_lookup";
    case 100: return "service_request";
    case 101: return "F32ToString";
    case 102: return "I64ToString";
    case 103: return "F64ToString";
    case 104: return "StringParseI32";
    case 105: return "StringParseU8";
    case 106: return "StringParseI64";
    case 107: return "StringParseF32";
    case 108: return "StringParseF64";
    case 109: return "BoxU8";
    case 110: return "UnboxU8";
    case 111: return "BoxF32";
    case 112: return "UnboxF32";
    case 113: return "BoxI64";
    case 114: return "UnboxI64";
    case 115: return "box_f64";
    case 116: return "UnboxF64";
    case 117: return "f64_sqrt";
    case 118: return "f64_floor";
    case 119: return "f64_ceil";
    case 120: return "F64Round";
    case 121: return "f64_trunc";
    case 122: return "f64_pow";
    case 123: return "f64_exp";
    case 124: return "f64_log";
    case 125: return "f64_sin";
    case 126: return "f64_cos";
    case 127: return "f64_atan2";
    case 128: return "equals_builtin";
    case 129: return "hash_builtin";
    case 130: return "InterfaceOf";
    case 131: return "to_object";
    case 132: return "format_builtin";
    case 133: return "F32ToBits";
    case 134: return "F32FromBits";
    case 135: return "F64ToBits";
    case 136: return "F64FromBits";
    case 137: return "service_bind";
    case 138: return "trap_set_message";
    case 139: return "trap_message";
    case 140: return "f64_remainder";
    case 141: return "ModuleConstantAcquire";
    case 142: return "ModuleConstantPublish";
    case 143: return "ModuleConstantAbort";
    case 144: return "array_append";
    case 145: return "source_number_to_string";
    case 146: return "f64_tan";
    case 147: return "f64_asin";
    case 148: return "array_truncate";
    case 149: return "f64_acos";
    case 150: return "f64_atan";
    case 151: return "f64_sinh";
    case 152: return "f64_cosh";
    case 153: return "f64_tanh";
    case 154: return "f64_asinh";
    case 155: return "f64_acosh";
    case 156: return "f64_atanh";
    case 157: return "f64_log2";
    case 158: return "f64_log10";
    case 159: return "f64_log1p";
    case 160: return "f64_expm1";
    case 161: return "f64_cbrt";
    case 162: return "fiber_current_id";
    case 163: return "InstanceTypeIdentity";
    case 164: return "trap_raise";
    case 165: return "string_code_points";
    case 166: return "string_advance";
    case 167: return "string_index_of";
    case 168: return "trap_set_payload";
    case 169: return "trap_payload";
    case 170: return "is_closure";
    case 171: return "ModuleState";
    case 172: return "ModuleStatePublish";
    case 179: return "string_cut";
    case 188: return "fiber_await";
    case 195: return "string_parse_f64_or_nan";
    case 196: return "provider_create";
    case 197: return "provider_not_found";
    case 198: return "isolate_outcome";
    case 199: return "RequestsInbox";
    case 200: return "RequestsRequireReply";
    case 201: return "JsonParse";
    case 202: return "JsonWrite";
    case 203: return "weak_table_new";
    case 204: return "weak_table_get";
    case 205: return "weak_table_set";
    case 206: return "weak_table_has";
    case 207: return "weak_table_delete";
    case 208: return "BigIntFromI64";
    case 209: return "BigIntFromU64";
    case 210: return "bigint_from_f64";
    case 211: return "BigIntToI64";
    case 212: return "BigIntToU64";
    case 213: return "bigint_to_f64";
    case 214: return "bigint_parse";
    case 215: return "bigint_format";
    case 216: return "bigint_unary";
    case 217: return "bigint_binary";
    case 218: return "bigint_compare";
    case 219: return "bigint_compare_number";
    case 220: return "bigint_narrow";
    case 221: return "regex_check";
    case 222: return "regex_match";
    case 223: return "byte_storage_new";
    case 224: return "byte_storage_view";
    case 225: return "byte_storage_metadata";
    case 226: return "byte_storage_buffer";
    case 227: return "byte_storage_read_number";
    case 228: return "byte_storage_write_number";
    case 229: return "byte_storage_read_big_int";
    case 230: return "byte_storage_write_big_int";
    case 231: return "byte_storage_range";
    case 232: return "byte_storage_set";
    case 233: return "byte_storage_fill_number";
    case 234: return "byte_storage_fill_big_int";
    case 235: return "byte_storage_copy_within";
    case 236: return "byte_storage_from_bytes";
    case 237: return "byte_storage_to_bytes";
    case 238: return "byte_storage_reverse";
    case 239: return "string_to_upper_case";
    case 240: return "string_to_lower_case";
    case 241: return "fiber_start";
    case 242: return "FiberAwaitTurn";
    case 243: return "fiber_turn";
    case 244: return "timer_wait_ms";
    case 245: return "is_array";
    case 246: return "array_get_object";
    case 250: return "random_next";
    case 251: return "string_unit_length";
    case 252: return "string_unit_at";
    case 253: return "string_unit_slice";
    case 254: return "string_unit_index_of";
    case 255: return "string_unit_last_index_of";
    case 256: return "string_unit_compare";
    case 257: return "string_from_unit";
    case 258: return "string_well_formed";
    case 259: return "regex_unit_check";
    case 260: return "regex_unit_match";
    case 261: return "weak_ref_new";
    case 262: return "weak_ref_deref";
    case 263: return "OutputMember";
    case 264: return "read_json";
    case 265: return "render_value";
    case 266: return "layout_supports";
    case 267: return "layout_read";
    case 268: return "layout_has";
    case 269: return "layout_write";
    default: return nullptr;
  }
}

// A fixed grant an intrinsic requires (the table's `grant`): the dispatch
// checks it before the handler runs and traps GrantMissing with `text`
// (INTRINSIC-004(3)). Intrinsics whose authority is a capability operand, or
// the service an operand names, have none here.
struct IntrinsicFixedGrant {
  ServiceKind service;
  uint32_t rights;
  const char* text;
};

constexpr std::optional<IntrinsicFixedGrant> intrinsicFixedGrant(uint16_t id) {
  switch (id) {
    case 244: return IntrinsicFixedGrant{ServiceKind::Clock, service_rights::kInvoke, "timer_wait_ms requires clock:invoke"};
    default: return std::nullopt;
  }
}

// The verifier's special cases, as the table's flags name them.
// spec: VM-VER-018(1): module state exists only for a module that carries MODULE_INIT.
constexpr bool intrinsicNeedsModuleInit(uint16_t id) {
  switch (id) {
    case 171: // ModuleState
    case 172: // ModuleStatePublish
      return true;
    default:
      return false;
  }
}

// spec: INTRINSIC-006(2): lowered to its own opcode; never an intrinsic call.
constexpr bool intrinsicIsOpcodeOnly(uint16_t id) {
  switch (id) {
    case 85: // Cast
    case 86: // TypeTest
    case 97: // IsolateSpawnGranted
    case 140: // F64Remainder
    case 196: // ProviderCreate
      return true;
    default:
      return false;
  }
}

// spec: VM-TRAP-012(2): the register that must hold a reference-typed value, if any.
constexpr std::optional<uint16_t> intrinsicReferenceOperand(uint16_t id) {
  switch (id) {
    case 168: return 1;
    default: return std::nullopt;
  }
}

// The registers that must be declared Handle, as a bit set.
constexpr uint32_t intrinsicHandleRegisters(uint16_t) {
  return 0;
}

// VM-VER-009(3): the declared kinds of registers r0 to rN, for every public intrinsic CALL_INTRINSIC may name.
// o object, a array, s string, h any reference, c capability, t type witness, i i32, u u8,
// l i64, b bool, f f32, d f64; * is a type parameter, whose kind its witness decides when the call runs;
// - is a void result. The last two put no condition on their register.
constexpr const char* intrinsicRegisterSignature(uint16_t id) {
  switch (id) {
    case 2: return "-b";
    case 7: return "sss";
    case 9: return "iss";
    case 11: return "*ai";
    case 12: return "-ai*";
    case 13: return "ia";
    case 20: return "ih";
    case 21: return "-";
    case 23: return "atbi";
    case 36: return "as";
    case 37: return "sa";
    case 40: return "sb";
    case 45: return "is";
    case 46: return "usi";
    case 47: return "bssi";
    case 48: return "i";
    case 49: return "-i";
    case 50: return "bi";
    case 51: return "ihi";
    case 54: return "htb";
    case 56: return "aaii";
    case 62: return "bo";
    case 63: return "io";
    case 70: return "*to";
    case 83: return "ac";
    case 84: return "-c";
    case 89: return "ci";
    case 90: return "bca";
    case 92: return "ac";
    case 93: return "-c";
    case 94: return "cci";
    case 95: return "bcaa";
    case 96: return "at";
    case 98: return "ii";
    case 99: return "ci";
    case 100: return "ociai";
    case 115: return "htd";
    case 117: return "dd";
    case 118: return "dd";
    case 119: return "dd";
    case 121: return "dd";
    case 122: return "ddd";
    case 123: return "dd";
    case 124: return "dd";
    case 125: return "dd";
    case 126: return "dd";
    case 127: return "ddd";
    case 128: return "bt**";
    case 129: return "it*";
    case 131: return "ot*";
    case 132: return "st*";
    case 137: return "ccii";
    case 138: return "-s";
    case 139: return "s";
    case 144: return "iaa";
    case 145: return "sd";
    case 146: return "dd";
    case 147: return "dd";
    case 148: return "iai";
    case 149: return "dd";
    case 150: return "dd";
    case 151: return "dd";
    case 152: return "dd";
    case 153: return "dd";
    case 154: return "dd";
    case 155: return "dd";
    case 156: return "dd";
    case 157: return "dd";
    case 158: return "dd";
    case 159: return "dd";
    case 160: return "dd";
    case 161: return "dd";
    case 162: return "i";
    case 164: return "-i";
    case 165: return "isii";
    case 166: return "isii";
    case 167: return "issi";
    case 168: return "-o";
    case 169: return "o";
    case 170: return "bo";
    case 179: return "ssii";
    case 188: return "ii";
    case 195: return "ds";
    case 197: return "-asss";
    case 198: return "acaa";
    case 203: return "o";
    case 204: return "ooo";
    case 205: return "-ooo";
    case 206: return "boo";
    case 207: return "boo";
    case 210: return "od";
    case 213: return "do";
    case 214: return "osi";
    case 215: return "sod";
    case 216: return "ooi";
    case 217: return "oooi";
    case 218: return "ioo";
    case 219: return "iod";
    case 220: return "odob";
    case 221: return "lss";
    case 222: return "asssii";
    case 223: return "odi";
    case 224: return "ooddbi";
    case 225: return "doi";
    case 226: return "oo";
    case 227: return "dodib";
    case 228: return "-oddib";
    case 229: return "oodib";
    case 230: return "-odoib";
    case 231: return "ooddb";
    case 232: return "bood";
    case 233: return "-oddd";
    case 234: return "-oodd";
    case 235: return "-oddd";
    case 236: return "oa";
    case 237: return "ao";
    case 238: return "-o";
    case 239: return "ss";
    case 240: return "ss";
    case 241: return "-i";
    case 243: return "-";
    case 244: return "-i";
    case 245: return "bo";
    case 246: return "ooi";
    case 250: return "d";
    case 251: return "is";
    case 252: return "isi";
    case 253: return "ssii";
    case 254: return "issi";
    case 255: return "issi";
    case 256: return "iss";
    case 257: return "si";
    case 258: return "ss";
    case 259: return "lss";
    case 260: return "asssii";
    case 261: return "oo";
    case 262: return "oo";
    case 264: return "osoi";
    case 265: return "ooosid";
    case 266: return "boi";
    case 267: return "oos";
    case 268: return "bosb";
    case 269: return "-oio";
    default: return nullptr;
  }
}

} // namespace caldril::vm
