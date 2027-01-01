// Generated from caldril-contracts/intrinsics.json by `rl run intrinsics.generate`.
// Do not edit: change the table and regenerate (`rl run intrinsics.check` holds them equal).

#pragma once

#include <optional>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/intrinsics/intrinsic_handler.h"
#include "runtime/vm/intrinsics/grant_intrinsics.h"
#include "runtime/vm/intrinsics/string_intrinsics.h"
#include "runtime/vm/intrinsics/array_intrinsics.h"
#include "runtime/vm/intrinsics/fiber_intrinsics.h"
#include "runtime/vm/intrinsics/time_intrinsics.h"
#include "runtime/vm/intrinsics/box_intrinsics.h"
#include "runtime/vm/intrinsics/result_intrinsics.h"
#include "runtime/vm/intrinsics/module_state_intrinsics.h"
#include "runtime/vm/intrinsics/parse_intrinsics.h"
#include "runtime/vm/intrinsics/math_intrinsics.h"
#include "runtime/vm/intrinsics/protocol_intrinsics.h"
#include "runtime/vm/intrinsics/isolate_intrinsics.h"
#include "runtime/vm/intrinsics/service_intrinsics.h"
#include "runtime/vm/intrinsics/trap_intrinsics.h"
#include "runtime/vm/intrinsics/json_intrinsics.h"
#include "runtime/vm/intrinsics/bigint_intrinsics.h"
#include "runtime/vm/intrinsics/weak_table_intrinsics.h"
#include "runtime/vm/intrinsics/regex_intrinsics.h"
#include "runtime/vm/intrinsics/byte_view_intrinsics.h"

namespace caldril::vm::intrinsics {

// An intrinsic's fixed grant, checked before its handler runs
// (INTRINSIC-004(3)): one text for every intrinsic, from the table.
inline void requireIntrinsicGrant(ValueContext& v, ControlContext& c, ServiceKind service,
                                  uint32_t rights, const char* text) {
  if ((v.isolate.ambientRights(service) & rights) != rights)
    throw TrapException(c.instPc, TrapCode::GrantMissing, text);
}

// One case for every live intrinsic, and none for a retired one: the
// verifier refuses a call to a retired or unassigned id before it can run.
inline Step dispatchIntrinsic(IntrinsicId id, ValueContext& v, ControlContext& c) {
  switch (id) {
    case IntrinsicId::Assert:
      return AssertHandler(v, c).execute();
    case IntrinsicId::StringConcat:
      return StrCatHandler(v, c).execute();
    case IntrinsicId::StringCompare:
      return StrCmpHandler(v, c).execute();
    case IntrinsicId::ArrayGet:
      return ArrGetHandler(v, c).execute();
    case IntrinsicId::ArraySet:
      return ArrSetHandler(v, c).execute();
    case IntrinsicId::ArrayLength:
      return ArrLenHandler(v, c).execute();
    case IntrinsicId::FiberSpawn:
      return FiberSpawnHandler(v, c).execute();
    case IntrinsicId::FiberYield:
      return FiberYieldHandler(v, c).execute();
    case IntrinsicId::ArrayNew:
      return ArrayNewHandler(v, c).execute();
    case IntrinsicId::StringToUtf8:
      return StringToBytesUtf8Handler(v, c).execute();
    case IntrinsicId::StringFromUtf8:
      return StringFromBytesUtf8Handler(v, c).execute();
    case IntrinsicId::BoolToString:
      return BoolToStringHandler(v, c).execute();
    case IntrinsicId::StringByteLength:
      return StringByteLenHandler(v, c).execute();
    case IntrinsicId::StringByteAt:
      return StringByteAtHandler(v, c).execute();
    case IntrinsicId::StringStartsWithAt:
      return StringStartsWithAtHandler(v, c).execute();
    case IntrinsicId::FiberCancelSourceNew:
      return FiberCancelSourceNewHandler(v, c).execute();
    case IntrinsicId::FiberCancel:
      return FiberCancelHandler(v, c).execute();
    case IntrinsicId::FiberIsCancelled:
      return FiberIsCancelledHandler(v, c).execute();
    case IntrinsicId::FiberSpawnWithCancel:
      return FiberSpawnWithCancelHandler(v, c).execute();
    case IntrinsicId::BoxBool:
      return BoxBoolHandler(v, c).execute();
    case IntrinsicId::ArraySlice:
      return ArraySliceHandler(v, c).execute();
    case IntrinsicId::ResultOk:
      return ResultOkHandler(v, c).execute();
    case IntrinsicId::ResultError:
      return ResultErrHandler(v, c).execute();
    case IntrinsicId::ResultGetTyped:
      return ResultGetTypedHandler(v, c).execute();
    case IntrinsicId::IsolateJoin:
      return IsolateJoinHandler(v, c).execute();
    case IntrinsicId::IsolateCancel:
      return IsolateCancelHandler(v, c).execute();
    case IntrinsicId::MailboxCreate:
      return MailboxCreateHandler(v, c).execute();
    case IntrinsicId::MailboxSend:
      return MailboxSendHandler(v, c).execute();
    case IntrinsicId::MailboxReceive:
      return MailboxReceiveHandler(v, c).execute();
    case IntrinsicId::MailboxClose:
      return MailboxCloseHandler(v, c).execute();
    case IntrinsicId::MailboxAttenuate:
      return MailboxAttenuateHandler(v, c).execute();
    case IntrinsicId::MailboxSendWith:
      return MailboxSendWithHandler(v, c).execute();
    case IntrinsicId::MailboxTakeCaps:
      return MailboxTakeCapsHandler(v, c).execute();
    case IntrinsicId::GrantRights:
      return GrantRightsHandler(v, c).execute();
    case IntrinsicId::GrantLookup:
      return GrantLookupHandler(v, c).execute();
    case IntrinsicId::ServiceRequest:
      return ServiceRequestHandler(v, c).execute();
    case IntrinsicId::BoxF64:
      return BoxF64Handler(v, c).execute();
    case IntrinsicId::F64Sqrt:
      return F64SqrtHandler(v, c).execute();
    case IntrinsicId::F64Floor:
      return F64FloorHandler(v, c).execute();
    case IntrinsicId::F64Ceil:
      return F64CeilHandler(v, c).execute();
    case IntrinsicId::F64Trunc:
      return F64TruncHandler(v, c).execute();
    case IntrinsicId::F64Pow:
      return F64PowHandler(v, c).execute();
    case IntrinsicId::F64Exp:
      return F64ExpHandler(v, c).execute();
    case IntrinsicId::F64Log:
      return F64LogHandler(v, c).execute();
    case IntrinsicId::F64Sin:
      return F64SinHandler(v, c).execute();
    case IntrinsicId::F64Cos:
      return F64CosHandler(v, c).execute();
    case IntrinsicId::F64Atan2:
      return F64Atan2Handler(v, c).execute();
    case IntrinsicId::EqualsBuiltin:
      return EqualsBuiltinHandler(v, c).execute();
    case IntrinsicId::HashBuiltin:
      return HashBuiltinHandler(v, c).execute();
    case IntrinsicId::ToObject:
      return ToObjectHandler(v, c).execute();
    case IntrinsicId::FormatBuiltin:
      return FormatBuiltinHandler(v, c).execute();
    case IntrinsicId::ServiceBind:
      return ServiceBindHandler(v, c).execute();
    case IntrinsicId::TrapSetMessage:
      return TrapSetMessageHandler(v, c).execute();
    case IntrinsicId::TrapMessage:
      return TrapMessageHandler(v, c).execute();
    case IntrinsicId::ArrayAppend:
      return ArrayAppendHandler(v, c).execute();
    case IntrinsicId::SourceNumberToString:
      return SourceNumberToStringHandler(v, c).execute();
    case IntrinsicId::F64Tan:
      return F64TanHandler(v, c).execute();
    case IntrinsicId::F64Asin:
      return F64AsinHandler(v, c).execute();
    case IntrinsicId::ArrayTruncate:
      return ArrayTruncateHandler(v, c).execute();
    case IntrinsicId::F64Acos:
      return F64AcosHandler(v, c).execute();
    case IntrinsicId::F64Atan:
      return F64AtanHandler(v, c).execute();
    case IntrinsicId::F64Sinh:
      return F64SinhHandler(v, c).execute();
    case IntrinsicId::F64Cosh:
      return F64CoshHandler(v, c).execute();
    case IntrinsicId::F64Tanh:
      return F64TanhHandler(v, c).execute();
    case IntrinsicId::F64Asinh:
      return F64AsinhHandler(v, c).execute();
    case IntrinsicId::F64Acosh:
      return F64AcoshHandler(v, c).execute();
    case IntrinsicId::F64Atanh:
      return F64AtanhHandler(v, c).execute();
    case IntrinsicId::F64Log2:
      return F64Log2Handler(v, c).execute();
    case IntrinsicId::F64Log10:
      return F64Log10Handler(v, c).execute();
    case IntrinsicId::F64Log1p:
      return F64Log1pHandler(v, c).execute();
    case IntrinsicId::F64Expm1:
      return F64Expm1Handler(v, c).execute();
    case IntrinsicId::F64Cbrt:
      return F64CbrtHandler(v, c).execute();
    case IntrinsicId::FiberCurrentId:
      return FiberCurrentIdHandler(v, c).execute();
    case IntrinsicId::TrapRaise:
      return TrapRaiseHandler(v, c).execute();
    case IntrinsicId::StringCodePoints:
      return StringCodePointsHandler(v, c).execute();
    case IntrinsicId::StringAdvance:
      return StringAdvanceHandler(v, c).execute();
    case IntrinsicId::StringIndexOf:
      return StringIndexOfHandler(v, c).execute();
    case IntrinsicId::TrapSetPayload:
      return TrapSetPayloadHandler(v, c).execute();
    case IntrinsicId::TrapPayload:
      return TrapPayloadHandler(v, c).execute();
    case IntrinsicId::IsClosure:
      return IsClosureHandler(v, c).execute();
    case IntrinsicId::ModuleState:
      return ModuleStateHandler(v, c).execute();
    case IntrinsicId::ModuleStatePublish:
      return ModuleStatePublishHandler(v, c).execute();
    case IntrinsicId::StringCut:
      return StringCutHandler(v, c).execute();
    case IntrinsicId::FiberAwait:
      return FiberAwaitHandler(v, c).execute();
    case IntrinsicId::StringParseF64OrNan:
      return StringParseF64OrNanHandler(v, c).execute();
    case IntrinsicId::ProviderNotFound:
      return ProviderNotFoundHandler(v, c).execute();
    case IntrinsicId::IsolateOutcome:
      return IsolateJoinHandler(v, c).execute();
    case IntrinsicId::WeakTableNew:
      return WeakTableNewHandler(v, c).execute();
    case IntrinsicId::WeakTableGet:
      return WeakTableAccessHandler(v, c).execute();
    case IntrinsicId::WeakTableSet:
      return WeakTableAccessHandler(v, c).execute();
    case IntrinsicId::WeakTableHas:
      return WeakTableAccessHandler(v, c).execute();
    case IntrinsicId::WeakTableDelete:
      return WeakTableAccessHandler(v, c).execute();
    case IntrinsicId::BigIntFromF64:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntToF64:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntParse:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntFormat:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntUnary:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntBinary:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntCompare:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntCompareNumber:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::BigIntNarrow:
      return BigIntHandler(v, c).execute();
    case IntrinsicId::RegexCheck:
      return RegexHandler(v, c).execute();
    case IntrinsicId::RegexMatch:
      return RegexHandler(v, c).execute();
    case IntrinsicId::ByteStorageNew:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageView:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageMetadata:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageBuffer:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageReadNumber:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageWriteNumber:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageReadBigInt:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageWriteBigInt:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageRange:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageSet:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageFillNumber:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageFillBigInt:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageCopyWithin:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageFromBytes:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageToBytes:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::ByteStorageReverse:
      return ByteViewsHandler(v, c).execute();
    case IntrinsicId::StringToUpperCase:
      return StringToUpperCaseHandler(v, c).execute();
    case IntrinsicId::StringToLowerCase:
      return StringToLowerCaseHandler(v, c).execute();
    case IntrinsicId::FiberStart:
      return FiberStartHandler(v, c).execute();
    case IntrinsicId::FiberAwaitTurn:
      return FiberAwaitHandler(v, c).execute();
    case IntrinsicId::FiberTurn:
      return FiberTurnHandler(v, c).execute();
    case IntrinsicId::TimerWait:
      requireIntrinsicGrant(v, c, ServiceKind::Clock, service_rights::kInvoke,
                            "timer_wait_ms requires clock:invoke");
      return TimerWaitHandler(v, c).execute();
    case IntrinsicId::IsArray:
      return IsArrayHandler(v, c).execute();
    case IntrinsicId::ArrayGetObject:
      return ArrayGetObjectHandler(v, c).execute();
    case IntrinsicId::RandomNext:
      return RandomNextHandler(v, c).execute();
    case IntrinsicId::StringUnitLength:
      return StringUnitLengthHandler(v, c).execute();
    case IntrinsicId::StringUnitAt:
      return StringUnitAtHandler(v, c).execute();
    case IntrinsicId::StringUnitSlice:
      return StringUnitSliceHandler(v, c).execute();
    case IntrinsicId::StringUnitIndexOf:
      return StringUnitIndexOfHandler(v, c).execute();
    case IntrinsicId::StringUnitLastIndexOf:
      return StringUnitLastIndexOfHandler(v, c).execute();
    case IntrinsicId::StringUnitCompare:
      return StringUnitCompareHandler(v, c).execute();
    case IntrinsicId::StringFromUnit:
      return StringFromUnitHandler(v, c).execute();
    case IntrinsicId::StringWellFormed:
      return StringWellFormedHandler(v, c).execute();
    case IntrinsicId::RegexUnitCheck:
      return RegexHandler(v, c).execute();
    case IntrinsicId::RegexUnitMatch:
      return RegexHandler(v, c).execute();
    case IntrinsicId::WeakRefNew:
      return WeakTableAccessHandler(v, c).execute();
    case IntrinsicId::WeakRefDeref:
      return WeakTableAccessHandler(v, c).execute();
    case IntrinsicId::ReadJson:
      return ReadJsonHandler(v, c).execute();
    case IntrinsicId::RenderValue:
      return RenderValueHandler(v, c).execute();
    case IntrinsicId::LayoutSupports:
      return LayoutSupportsHandler(v, c).execute();
    case IntrinsicId::LayoutRead:
      return LayoutReadHandler(v, c).execute();
    case IntrinsicId::LayoutHas:
      return LayoutHasHandler(v, c).execute();
    case IntrinsicId::LayoutWrite:
      return LayoutWriteHandler(v, c).execute();
    default:
      throw TrapException(c.instPc, TrapCode::InvalidIntrinsic, "unknown intrinsic");
  }
}

} // namespace caldril::vm::intrinsics
