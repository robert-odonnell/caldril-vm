# VM resource and authority limits

The 2026-11-23 hardening keeps the same C++ algorithms in GCC and Emscripten.
It changes no floating-point implementation or flags. The .NET host still uses
the C ABI and therefore the same VM.

## What these limits promise

The execution limits below are host-profile limits (spec
`60-contracts-and-host-profiles/03-opcode-contract.html`, OPCODE-005(3,4)): each host
profile chooses them, and they may differ between hosts. They are safety nets: they stop
a runaway program with a clean trap instead of exhausting the host. Caldril does not
guarantee where, or whether, a limit trips on different hosts or between runs near the
edge (owner, 2026-11-24). Bit-identical results are a
requirement for runs that complete, and real generators stay far below these defaults
(measurements below). Where this document reports identical traps across hosts for a
fixture, that is evidence for that fixture, not a contract.

## Defaults and accounting

| Limit | Default |
|---|---:|
| Call frames in one fiber (including its entry) | 4,096 |
| Live logical heap and frame bytes, including descendant isolates | 512 MiB |
| One allocation (including its logical overhead) | 64 MiB |
| Live objects, arrays and strings in one isolate | 1,024,000 |
| CALL_NATIVE dispatches in one run | 1,000,000 |
| Array byte extent, independent of host pointer width | 2,147,483,647 |
| Loader work per load: identity keys, and the passes that merge inheriting dispatch tables (VM-LOAD-019(3)) | 16,777,216 units |
| Type-fact recursion depth | 512 |
| Diagnostic type display length | 256 bytes |
| One expanded signature fingerprint | 1 MiB |

BudgetLimits supplies the five execution limits. Zero is a literal limit in
the C++ API. In the appended C ABI fields, zero or an absent field selects the
default, preserving callers with the original 20-byte rill_budget. The first
four spawn-manifest resource fields are unchanged; children inherit execution
limits, except for the child's heap quota, which the manifest states in an
optional fifth budget field (logical bytes). Without
it, or with -1, the child gets the default quota: an eighth of the spawner's
configured byte limit, so seven default children and the spawner's own eighth
fit at once (VM-CAP-008;
until 2026-11-27 it was half, so a second concurrent child trapped). Either
quota is reserved synchronously at spawn, and its size depends only on the
manifest and the configured limit, never on free memory or worker scheduling.
A quota above the spawner's limit traps CapabilityWidening; one that does not
fit in what the spawner has not reserved traps BudgetExhausted "child heap
quota exhausted". A child cannot consume a sibling's quota; quota refusal
happens in spawn order. Hosts constructing Budget nodes directly specify the
child's quota explicitly. The reserved quota returns when child storage is
torn down. Driven isolates run in ID order. `caldril-run --max-heap <bytes>` and the
.NET host's `SetBudget(maxHeapBytes:)` set the root's byte limit.

Logical accounting is intentionally independent of allocator layout:
strings/arrays charge payload bytes plus 32, objects charge four bytes per
field slot plus 32, and frames charge 256 plus eight per register/local. Collection,
truncation, frame destruction and isolate destruction return charges.
Allocation reservations precede mutation and charge the isolate quota.
This bounds VM-owned logical storage, not process RSS, allocator capacity,
module images or memory owned by host-native libraries. Array backing storage
also checks the single-allocation limit before constructing its vector.

Depth, heap and single-allocation failures are BudgetExhausted with respectively
"call depth budget exhausted", "heap byte budget exhausted", and
"single allocation byte budget exhausted". An impossible portable array extent
is "InvalidArray: array byte size exceeds portable limit". Loader work refusal
is "vm.load: loader work budget exhausted".

For measurement, a host reads what a run used through the Host ABI's accounting
verb, `rill_machine_accounting` (ABI 2.2): the steps the stepped drive took, the
root isolate's peak call depth, peak logical bytes, peak live allocations and
native calls, and the root subtree's peak isolates, fibers, queue capacity and
in-flight requests. `caldril-run --report-resources` prints them on one line,
"resources: steps=N peak-heap-bytes=N ...". The library itself writes nothing:
the `RILL_VM_PROFILE` environment variable, which made it write a line to
standard error, is gone.

The million-node linked-list regression uses 44,002,319 logical bytes, also
well within the defaults. Limits are finite even when a host grants services.

## Authority and value returns

`@timer_wait_ms` requires clock:invoke, even for zero milliseconds;
the intrinsic table declares it and the dispatch checks it. A missing
grant terminates the run with GrantMissing; child fibers cannot hide it.
Hosts deliberately granting a real clock permit timing-dependent behavior.

Generic browser RillRuntime.run() and its C entry point default to no
standard-service grants. Pass an explicit allow, such as console:write.
Demo callers must explicitly opt into the services they use.

Instance CALL_NATIVE verifies a live host-object receiver, its library and
its interface (including implemented base interfaces) before host dispatch.

An isolate is joined or cancelled only through a handle the caller holds
(VM-ISO-010). The handle is a capability in the
caller's authority table: spawn mints it for the spawner, and closure capture
or a message attachment re-mints it for another isolate. An isolate's number,
another isolate's bits and any other capability trap InvalidCapability.

A struct value is its box: no frame holds struct bytes, and a function whose frame
declares local or return memory is refused at load (VM-VER-004).

Hostile modules are the subject of `engineering/vm-loader-hardening.html`: the
sanitizer build (preset `linux-gcc-asan`), the loader's mutation fuzzer
(`rl run vm.fuzz`, and a short pass in `rl run vm.test`), and what they found.

## Verification and adoption

Shared portable tests exercise million-node collection and reclamation,
array extent refusal, compact type DAGs, loader work refusal, ungranted sleep,
depth/heap/single-allocation limits, ancestor heap charging, forged native
receivers and bounded struct return buffers. Build rill_vm_portable_tests
with GCC and Emscripten and run the wasm output under Node.

Run node --test components/caldril-vm/tests/browser/hardening-wasm.test.mjs for source proofs,
full native/wasm trap-report and output comparisons, and browser defaults.
It accepts CALDRIL_COMPILE_PATH, RILL_STD_PATH, and CALDRIL_RUN_PATH.
The existing compiler and standard library must be a matching pair.

Rebuild native and browser hosts against the updated VM. Older .NET host wrappers receive the defaults.
To expose custom limits, add the optional C ABI fields to the wrapper.

## Observed review proofs

| Proof | Before | After |
|---|---|---|
| Type DAG n40 | Failed under a 1.5 GiB process cap | Type facts loaded in 0.01 s; expected missing-provider refusal |
| Deep list | SIGSEGV natively; smaller wasm graph overflowed the host stack | Saved two-million-node modules reach a clean handle-slot-limit trap; one million nodes collect and reclaim on both hosts |
| Unbounded recursion | Generic run failure under the process cap | BudgetExhausted at 4,096 frames |
| Oversized i64 array | wasm wrapped its length to one | Identical InvalidArray refusal |
| Ungranted sleep race | Native printed 40310, 30339, 34987; wasm printed 6932, 12533, 15962 | Identical GrantMissing refusal in repeated runs |
| Struct t1 | InvalidLocal: stale stack address | Prints -1 on all three hosts |
| Forged native receivers | All four invalid receiver forms reached the callback | All four refused before dispatch; exact and derived interfaces pass |
| Browser default console access | Printed authority with no allow option | GrantMissing; explicit console:write prints authority |

The source harness also checks the default single-allocation trap. All seven
source outputs/trap reports match byte for byte between the GCC CLI and the
existing .NET wrapper; the eight browser tests cover those seven against wasm
plus default authority.

Validation logs are on the Ubuntu dev server in /tmp/caldril-vm-hardening.
The requested security.scan command and a second scan explicitly targeting
this worktree both passed with zero gating findings and zero scan errors.
Full docs/conformance checks have baseline failures outside VM chapters
(broken fixture links and six stale language/compiler/host-profile tables);
the VM conformance check passes with those baseline chapters excluded.

The review fuzz helper ran 415 deterministic-seed mutations under ASan/UBSan
without sanitizer reports or timeouts. Saved allocation-failure candidates
now produce the portable array trap; two saved ordinary exit-code candidates
still return 128/255 with no sanitizer report. One saved candidate is empty
and cannot be replayed.

Final GCC 13 Release and ASan/UBSan CTest runs passed 7/7. Leak detection
remained enabled and UBSan halted on errors. The initial sanitizer run exposed
a null registry in a driven-child fixture and retained fixture ownership
cycles; those tests now supply the registry and explicitly clean up. Existing
GCC optimized initializer-list array-bounds warnings remain visible with
-Wno-error=array-bounds in the sanitizer build.

The shared Emscripten portable suite passed 17/17 (1,000,314 assertions);
the native runtime suite passed 448 tests. Eight hardening browser cases
passed.

## Adoption

Deterministic generator profiles must deny the real clock on every host.
Registering a clock dispatcher does not itself grant access; granting clock
invoke (including through an all-services helper) does. Keep registration and
authority separate, and check both sleep and clock-read calls are denied.

Mailbox copies reserve their payload bytes before copying. Each owned ByteVec
carries its reservation through queueing, receive and rejection; an internal
copy reserves separately and a move transfers the reservation. Closing a port
also discards inbound messages for that route. Bootstrap encoding grows a
reservation before writing each segment; exit results retain a reservation
after child execution storage is destroyed. Child quota retirement returns
unused bytes immediately and keeps outstanding result/message bytes reserved
until their last owner releases them. Cross-thread charge returns are locked.


## Count budgets and measurements (2026-11-24)

`maxLiveAllocations` counts live GC objects, arrays and strings together.
Reserve a count before publishing a slot; a failed allocation rolls it back,
and collection or heap destruction returns it. Frames and serialized payloads
consume bytes but are not GC allocations. Each child inherits this count
limit; its fixed byte quota also bounds the storage it can own.

`maxNativeCalls` counts CALL_NATIVE dispatches before invoking the callback.
It is monotonic within one run and resets with the next run's execution
storage. A child invokes only the natives its spawn manifest grants
(VM-NATIVE-004). Invalid receivers and missing
authority are rejected before dispatch. The failure reasons are
"live allocation count budget exhausted" and "native call count budget
exhausted", both BudgetExhausted at the current instruction.

The C ABI appends `max_live_allocations` and `max_native_calls` to
`rill_budget`. Zero or an absent field selects the default independently.
The original 20-byte and byte-budget 32-byte prefixes remain supported,
including a caller resetting previously configured count limits. Old .NET
wrappers retain the defaults. Wrappers exposing customization must append
both unsigned 32-bit fields and update struct_size; C callers should
zero-initialize the entire structure before assigning its fields.

## Review validation (2026-11-24)

Release CTest and ASan/UBSan CTest pass 7/7. Leak detection stayed enabled;
UBSan halted on errors. The wasm portable suite passes 28 tests and 1,000,386
assertions. The hardening browser, demo-grant and harness-negative-control
suites pass 16/16. Native/.NET source status, stdout and stderr agree for
all seven prior proofs; the new nested generic struct return prints 42 on
native, wasm and .NET. A .NET P/Invoke probe additionally checks the live
count trap and default selection for zero, 20-byte and 32-byte budgets.

The requested security.scan and a scan explicitly targeting this worktree
both pass with zero gating findings and zero scan errors. Logs use the
`review-*` prefix in `/tmp/caldril-vm-hardening`. Nothing was pushed or deployed.

## Second review hardening (2026-11-24)

A static verification review by a different model found six memory-safety
and accounting defects, one of them introduced by this branch. Each was
first reproduced by a regression test, then fixed in its own commit.

| Defect | Before (regression) | Fix |
|---|---|---|
| Cancelled spawner's pending child read the spawner's destroyed VmHost | ASan heap-use-after-free in `IsolateExecution::prepare` | The child's config owns a shared reference to the service directory |
| Host finaliser re-entering allocation or collection during a sweep | ASan heap-use-after-free in `sweep` and `~GcMemoryManager`; a re-entrant collection finalised 10 times and wrapped the live count to 2^64-8 | Sweep and destruction reclaim first and queue finalisers; finalisers run in a finalising state in which allocation traps and collection is deferred; budget decrements abort on underflow |
| `rill_value_string` pointer moved by later `rill_new_string` | ASan heap-use-after-free, freed by `vector<StrSlot>` growth | The string heap is a deque, so slots never move |
| Capability attachments outside mailbox accounting | 3 attachments queued as 2 bytes (expected 50); 1,000 accepted under a 64-byte heap | 16 logical bytes per attachment, reserved before the vector is built and owned by the message |
| Uncounted bootstrap staging | 144,000,000-byte encoder staging for a 3 MB u8 capture; 288,000,000-byte decoder node table for a 23-byte forged message (ASan allocation-size-too-big at a 64 MiB cap) | Scalar arrays stream from the heap with no staging; other staging is reserved before it grows; decoded counts are bounded by the remaining message, then the message is re-read in a second pass |
| `std::bad_alloc` escaping `rill_native_fail` through the C ABI | the exception reached the host's frames | Contained, with an allocation-free "native failed" fallback |

Accounting added by these fixes, in the same logical units as above: each
delegated capability travelling with a message charges 16 bytes; bootstrap
staging charges 64 bytes per graph node, 32 bytes per staged slot (reference
and capability array elements, object fields, plus a byte of mask) and a
string's length; decoding charges 64 bytes per node and 5 bytes per slot of
the node being filled. A captured scalar array (u8, i32, f64 and similar)
is no longer staged at all. The bootstrap wire format is unchanged.
`String.fromBytesUtf8` checks the heap for its result before copying.

A host finaliser may not allocate in the heap that is finalising (the
allocation traps InvalidHandle, "heap allocation during host
finalization"), and a collection it requests is deferred to the next one.
The public C finaliser receives no call handle, so this restricts only
in-process C++ finalisers.

The fault-injection test for `rill_native_fail` is a separate native
executable, `rill_vm_abi_fault_tests` (CTest `host-abi-faults`), because it
replaces the global allocation functions.

### Verification

GCC 13 Release CTest and ASan/UBSan CTest (UBSAN_OPTIONS=halt_on_error=1,
leak detection on) pass 8/8. The ASan bootstrap tests also pass with
ASAN_OPTIONS=max_allocation_size_mb=64. The Emscripten portable suite passes
32 tests and 1,000,414 assertions under Node 24. The hardening, demo-grant
and harness-negative-control browser suites pass 16/16. Native and .NET
(C ABI wrapper) agree on status, stdout and stderr for all seven source
proofs.
