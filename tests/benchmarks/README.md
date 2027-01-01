# VM benchmarks

Use `measure.py run` with `--compiler` pointing to `caldril-compile` and `--runner` to
`caldril-run`. It compiles the programs in `programs` and the supplied project corpora,
counts their instruction units and times them. Use `measure.py compare` to compare
two sets of results. The sections below record two earlier measurements.

# Heap handle dereference cost (review F2)

`heap_handle_bench.cpp` performs 50 million reads of an object field through
`GcMemoryManager::tryGetObject`, with a store registry attached. It reports
nanoseconds per read and checksums the field values. It measures the heap
resolution path, not whole-program VM throughput.

Build the VM Release targets first, then from the repository root:

```sh
g++-15 -std=c++20 -O3 -DNDEBUG -ffp-contract=off -fno-fast-math \
  -Icomponents/caldril-vm/src -Icomponents/caldril-vm/include components/caldril-vm/tests/benchmarks/heap_handle_bench.cpp \
  components/caldril-vm/out/build/linux-gcc/Release/librill_vm.a \
  components/caldril-vm/out/build/linux-gcc/Release/librill_ieee754.a -pthread -o /tmp/heap-handle-bench
taskset -c 2 /tmp/heap-handle-bench
```

2026-10-01: both versions were built in this worktree with GCC 13.3, CMake's
`linux-gcc-release` preset, `-O3 -DNDEBUG`, without LTO. The baseline was
`4d5ef15`. Before changing the code, its executable was saved as
`/tmp/f2-bench-before`; the changed version was saved as `/tmp/f2-bench-after`.
Seven alternating pairs were pinned to CPU 2 on the same machine. Each
printed `checksum=2100000000`.

| Run | Before (ns/read) | After (ns/read) |
|---|---:|---:|
| 1 | 5.31540 | 4.45412 |
| 2 | 4.46848 | 4.32440 |
| 3 | 4.74443 | 4.37380 |
| 4 | 4.74006 | 5.31035 |
| 5 | 4.38989 | 4.30604 |
| 6 | 4.36551 | 4.43019 |
| 7 | 4.31216 | 4.26092 |
| Median | 4.46848 | 4.37380 |

The median difference is -2.1%, smaller than the observed run-to-run spread;
this cheap measurement shows no observed dereference regression and does not
establish a speedup. Each heap slot now carries a `uint16_t` generation;
structure padding can add further storage. Retired slots keep their metadata
but release their payloads. The finite bounds are 512 allocations per slot
and 1,048,575 physical slots per heap; exhaustion traps `InvalidHandle`.

The handle bit interpretation changes, while cell widths, Host ABI 1.5 C
signatures and RMOD v6 section schemas remain unchanged. Rebuild hosts against
this VM. Preserve all 32 reference bits and remove any code that decodes a
handle as a bare index or constructs one by hand.

## Full collection with slot recycling (F2 follow-up)

The lifetime bounds above describe the historical F2 implementation. Retired
slots now recycle after a full collection proves that no handle of any
generation names them. The physical limit remains 1,048,575 slots per heap;
there is no lifetime allocation bound when old identities are dropped.

`gc_recycle_bench.cpp` keeps 10,000 rooted strings and allocates 10,000 dead
strings before each of 200 full collections. Timing covers mark and sweep,
including the root walk and free-list maintenance, but excludes allocation.
It measures ordinary full-GC cost, not a whole VM workload or the cost of a
large debugger pin set. Every run prints `live=10000`.

```sh
cmake --preset linux-gcc # from components/caldril-vm
cmake --build --preset linux-gcc-release --target rill_vm_native_tests rill_native_tests -j 4
# From the repository root:
g++-15 -std=c++20 -O3 -DNDEBUG -ffp-contract=off -fno-fast-math \
  -Icomponents/caldril-vm/src -Icomponents/caldril-vm/include components/caldril-vm/tests/benchmarks/gc_recycle_bench.cpp \
  components/caldril-vm/out/build/linux-gcc/Release/librill_vm.a \
  components/caldril-vm/out/build/linux-gcc/Release/librill_ieee754.a -pthread -o /tmp/caldril-gc-after
# Compile/save the same source against baseline 89eca55 before editing the heap:
# /tmp/caldril-gc-before. Seven alternating pairs, pinned to CPU 2:
for i in {1..7}; do
  taskset -c 2 /tmp/caldril-gc-before
  taskset -c 2 /tmp/caldril-gc-after
done
```

2026-10-01, GCC 13.3 Release, without LTO, on the same machine:

| Run | Before (ns/full GC) | After (ns/full GC) |
|---|---:|---:|
| 1 | 92621.5 | 86005.7 |
| 2 | 91826.1 | 85353.9 |
| 3 | 94035.4 | 89488.9 |
| 4 | 106069 | 92838.6 |
| 5 | 93915.1 | 88853.5 |
| 6 | 102527 | 101074 |
| 7 | 98239.7 | 87354.5 |
| Median | 94035.4 | 88853.5 |

Median difference: -5.5%, within substantial run-to-run noise. No observed
full-GC regression in this workload; this does not establish a speedup.
Recycling adds per-slot retirement/reference metadata and scans externally
pinned identities on each collection. Pin count and retired-slot population
can affect workloads unlike this one.

Invisible identities audited: native callback cells are borrowed only during
calls, which cannot collect. `rill_machine_result` exports host IDs and type
witnesses; a retained host object is an external object, not a VM handle.
Debugger raw slot/element/field exports conservatively pin named heap slots
until session destruction. Transport/GenericAbi frame cells, untyped fiber
results and suspended exception payloads conservatively pin identities at
collection; typed completed reference results are roots. Constants, aggregate
staging buffers, live address owners and typed heap fields/elements are traced.
Promotion, barriers and bootstrap transfer records exist only between GC
safepoints; transfers serialize a graph and allocate fresh destination handles.
The host-object lookup cache is weak and removed on finalization.

Rebuild native hosts against this VM. Host ABI
1.5 and handle encoding are unchanged. Existing C ABI hosts need no new pin or
release calls: obey the existing callback borrowing and host-object ownership
rules. Any C++ embedding code retaining VM handles with an independently live
heap outside its root set must balance `IMemoryManager::pinHandle` and
`unpinHandle`, then collect after the final release to enable recycling. Pins
protect allocation identity, not payload liveness; use a traced root if the
payload must survive. Debugger pins end with the session. No consumer repository
was edited.
