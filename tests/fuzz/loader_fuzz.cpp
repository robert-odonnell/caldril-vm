// Deterministic mutation fuzzer for module loading
// (engineering/vm-loader-hardening.html).
//
// A module is untrusted input until the loader has verified it (VM-LOAD-001,
// VM-LOAD-019). This tool takes real modules as seeds, derives mutants from
// them with a seeded generator, and gives each one to a machine through the
// Host ABI, exactly as an embedder would: load, link and verify, inspect,
// then run under a small instruction budget. Every mutant
// must be refused with a diagnostic, or verified and then run without a
// host-level failure. A VM trap is a pass. A crash, a sanitizer report, a
// hang, an internal error, a refusal without a diagnostic or an allocation
// beyond the stated bound is a finding.
//
// Iteration `i` of seed `s` is always the same mutant: the generator is this
// file's own (no <random> distribution, whose results differ between standard
// libraries), and nothing depends on time or addresses. `--replay i` runs one
// iteration alone and can write its mutant to a file.
//
// The seeds are *.rmod files. A directory given with --seeds holds entry
// modules; the modules they reference are found by file name (Std.rmod for the
// module `Std`) in its `lib` subdirectory, in a `<seed>.refs` directory
// beside the seed (the layout RILL_TS_KEEP_DIR writes), or in a --lib
// directory. Libraries are seeds too.

#include "caldril/caldril_host.h"
#include "runtime/vm/intrinsic_table.generated.h"
#include "runtime/vm/module_format.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#define RILL_FUZZ_TRACKS_ALLOCATION 1
#else
#define RILL_FUZZ_TRACKS_ALLOCATION 0
#endif

#if defined(__SANITIZE_ADDRESS__)
extern "C" void __sanitizer_set_death_callback(void (*callback)(void));
#if defined(__linux__)
extern "C" int __lsan_do_recoverable_leak_check(void);
#define RILL_FUZZ_CHECKS_LEAKS 1
#endif
#endif
#if !defined(RILL_FUZZ_CHECKS_LEAKS)
#define RILL_FUZZ_CHECKS_LEAKS 0
#endif

// ---------------------------------------------------------------------------
// Allocation accounting. Every C++ allocation of the process, the runtime's
// included (a replaced global operator new serves the shared library too on
// ELF), is counted, so a mutant that makes the loader allocate without bound
// is a finding rather than an out-of-memory kill.
// ---------------------------------------------------------------------------

namespace {
std::atomic<uint64_t> g_liveBytes{0};
std::atomic<uint64_t> g_peakBytes{0};
std::atomic<uint64_t> g_largestRequest{0};

#if RILL_FUZZ_TRACKS_ALLOCATION
void noteAllocation(void* pointer, std::size_t requested) {
  const auto size = static_cast<uint64_t>(malloc_usable_size(pointer));
  const auto live = g_liveBytes.fetch_add(size, std::memory_order_relaxed) + size;
  auto peak = g_peakBytes.load(std::memory_order_relaxed);
  while (live > peak && !g_peakBytes.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {
  }
  auto largest = g_largestRequest.load(std::memory_order_relaxed);
  while (requested > largest &&
         !g_largestRequest.compare_exchange_weak(largest, requested, std::memory_order_relaxed)) {
  }
}

void noteRelease(void* pointer) {
  g_liveBytes.fetch_sub(static_cast<uint64_t>(malloc_usable_size(pointer)), std::memory_order_relaxed);
}

void* allocate(std::size_t size, std::size_t alignment, bool throws) {
  if (size == 0)
    size = 1;
  void* pointer = nullptr;
  if (alignment <= alignof(std::max_align_t)) {
    pointer = std::malloc(size);
  } else {
    const auto rounded = (size + alignment - 1) / alignment * alignment;
    pointer = std::aligned_alloc(alignment, rounded);
  }
  if (!pointer) {
    if (throws)
      throw std::bad_alloc();
    return nullptr;
  }
  noteAllocation(pointer, size);
  return pointer;
}

void release(void* pointer) noexcept {
  if (!pointer)
    return;
  noteRelease(pointer);
  std::free(pointer);
}
#endif
}  // namespace

#if RILL_FUZZ_TRACKS_ALLOCATION
void* operator new(std::size_t size) { return allocate(size, 1, true); }
void* operator new[](std::size_t size) { return allocate(size, 1, true); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return allocate(size, 1, false); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return allocate(size, 1, false); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return allocate(size, static_cast<std::size_t>(alignment), true);
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return allocate(size, static_cast<std::size_t>(alignment), true);
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  return allocate(size, static_cast<std::size_t>(alignment), false);
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  return allocate(size, static_cast<std::size_t>(alignment), false);
}
void operator delete(void* pointer) noexcept { release(pointer); }
void operator delete[](void* pointer) noexcept { release(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { release(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { release(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { release(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { release(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { release(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { release(pointer); }
void operator delete(void* pointer, const std::nothrow_t&) noexcept { release(pointer); }
void operator delete[](void* pointer, const std::nothrow_t&) noexcept { release(pointer); }
void operator delete(void* pointer, std::align_val_t, const std::nothrow_t&) noexcept { release(pointer); }
void operator delete[](void* pointer, std::align_val_t, const std::nothrow_t&) noexcept { release(pointer); }
#endif

namespace {

using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// The generator: SplitMix64. `below` rejects nothing and takes the high bits
// of a 64x64 product, so a value depends only on the state.
// ---------------------------------------------------------------------------

struct Rng {
  uint64_t state;

  uint64_t next() {
    state += 0x9E3779B97F4A7C15ull;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }

  // Uniform in [0, bound); 0 when bound is 0.
  uint64_t below(uint64_t bound) {
    if (bound == 0)
      return 0;
    const uint64_t value = next();
    const uint64_t high = value >> 32;
    const uint64_t low = value & 0xFFFFFFFFull;
    const uint64_t boundHigh = bound >> 32;
    const uint64_t boundLow = bound & 0xFFFFFFFFull;
    // The high 64 bits of value * bound, without a 128-bit type.
    const uint64_t lowLow = low * boundLow;
    const uint64_t highLow = high * boundLow;
    const uint64_t lowHigh = low * boundHigh;
    const uint64_t highHigh = high * boundHigh;
    const uint64_t carry = ((lowLow >> 32) + (highLow & 0xFFFFFFFFull) + (lowHigh & 0xFFFFFFFFull)) >> 32;
    return highHigh + (highLow >> 32) + (lowHigh >> 32) + carry;
  }

  bool chance(uint64_t numerator, uint64_t denominator) { return below(denominator) < numerator; }
};

Rng rngFor(uint64_t seed, uint64_t iteration) {
  Rng mixer{seed * 0xD6E8FEB86659FD93ull + 0x2545F4914F6CDD1Dull};
  mixer.next();
  Rng rng{mixer.next() ^ (iteration * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull)};
  rng.next();
  return rng;
}

// ---------------------------------------------------------------------------
// Little-endian and LEB128 access, tolerant of any offset.
// ---------------------------------------------------------------------------

uint32_t readU32(const Bytes& bytes, std::size_t at) {
  uint32_t value = 0;
  for (std::size_t index = 0; index < 4 && at + index < bytes.size(); ++index)
    value |= static_cast<uint32_t>(bytes[at + index]) << (8 * index);
  return value;
}

void writeU16(Bytes& bytes, std::size_t at, uint16_t value) {
  for (std::size_t index = 0; index < 2 && at + index < bytes.size(); ++index)
    bytes[at + index] = static_cast<uint8_t>(value >> (8 * index));
}

void writeU32(Bytes& bytes, std::size_t at, uint32_t value) {
  for (std::size_t index = 0; index < 4 && at + index < bytes.size(); ++index)
    bytes[at + index] = static_cast<uint8_t>(value >> (8 * index));
}

// The LEB128 unsigned value at `at`, and its encoded length (0 when there is
// none: the bytes run out, or the encoding passes ten bytes).
struct VarInt {
  uint64_t value = 0;
  std::size_t length = 0;
};

VarInt readVarInt(const Bytes& bytes, std::size_t at, std::size_t end) {
  VarInt result;
  for (std::size_t index = 0; index < 10 && at + index < end && at + index < bytes.size(); ++index) {
    const uint8_t byte = bytes[at + index];
    result.value |= static_cast<uint64_t>(byte & 0x7F) << (7 * index);
    if ((byte & 0x80) == 0) {
      result.length = index + 1;
      return result;
    }
  }
  return VarInt{};
}

Bytes encodeVarInt(uint64_t value) {
  Bytes out;
  do {
    uint8_t byte = static_cast<uint8_t>(value & 0x7F);
    value >>= 7;
    if (value != 0)
      byte |= 0x80;
    out.push_back(byte);
  } while (value != 0);
  return out;
}

// ---------------------------------------------------------------------------
// The container: the 16-byte header and the section directory
// (RMOD-ENVELOPE-001(1)). The mutator reads it tolerantly, so that a second mutation
// still finds what the first one left.
// ---------------------------------------------------------------------------

constexpr std::size_t kHeaderSize = 16;
constexpr std::size_t kEntrySize = 12;

// The section kinds the mutator names. Others are reached by number.
constexpr uint32_t kStrings = 1, kTypes = 2, kCode = 4, kFunctions = 5, kRuntime = 6, kExports = 7,
                   kTemplates = 9, kInstantiations = 10, kClasses = 11, kVtables = 13, kItables = 14,
                   kImports = 15, kTokens = 17, kClosures = 18, kModuleReferences = 20,
                   kNativeTypes = 22, kDependencyDigests = 23, kExportConformance = 24,
                   kCustomSections = 25, kExtensions = 26, kSourceEntries = 27, kErrorCodes = 28,
                   kGenericDispatch = 29, kModuleInit = 30, kDeclarations = 31;

struct Entry {
  uint32_t kind = 0;
  uint32_t offset = 0;
  uint32_t size = 0;
  std::size_t at = 0;  // where the directory entry itself is
};

struct Layout {
  bool valid = false;
  uint32_t directoryOffset = 0;
  std::vector<Entry> entries;

  const Entry* find(uint32_t kind) const {
    for (const auto& entry : entries) {
      if (entry.kind == kind)
        return &entry;
    }
    return nullptr;
  }
};

Layout parseLayout(const Bytes& bytes) {
  Layout layout;
  if (bytes.size() < kHeaderSize)
    return layout;
  const uint32_t count = readU32(bytes, 8);
  layout.directoryOffset = readU32(bytes, 12);
  if (count > 64 || static_cast<uint64_t>(layout.directoryOffset) + static_cast<uint64_t>(count) * kEntrySize > bytes.size())
    return layout;
  for (uint32_t index = 0; index < count; ++index) {
    Entry entry;
    entry.at = layout.directoryOffset + static_cast<std::size_t>(index) * kEntrySize;
    entry.kind = readU32(bytes, entry.at);
    entry.offset = readU32(bytes, entry.at + 4);
    entry.size = readU32(bytes, entry.at + 8);
    // Only a section that lies in the file can be edited in place.
    if (static_cast<uint64_t>(entry.offset) + entry.size <= bytes.size())
      layout.entries.push_back(entry);
  }
  layout.valid = !layout.entries.empty();
  return layout;
}

// Replaces [at, at + removed) inside `section` with `inserted`, then repairs
// the directory: that section's size, the offset of every section after it,
// and the directory's own offset. The rest of the module stays well formed,
// so the edit is read by the section's own reader rather than refused at the
// container.
void spliceInSection(Bytes& bytes, const Layout& layout, const Entry& section, std::size_t at,
                     std::size_t removed, const Bytes& inserted) {
  if (at < section.offset || at + removed > static_cast<std::size_t>(section.offset) + section.size)
    return;
  const auto delta = static_cast<int64_t>(inserted.size()) - static_cast<int64_t>(removed);
  bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(at),
              bytes.begin() + static_cast<std::ptrdiff_t>(at + removed));
  bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(at), inserted.begin(), inserted.end());
  if (delta == 0)
    return;
  const auto moved = [&](std::size_t position) {
    return position >= at + removed ? static_cast<std::size_t>(static_cast<int64_t>(position) + delta)
                                    : position;
  };
  if (layout.directoryOffset >= at + removed)
    writeU32(bytes, 12, static_cast<uint32_t>(static_cast<int64_t>(layout.directoryOffset) + delta));
  for (const auto& entry : layout.entries) {
    const auto entryAt = moved(entry.at);
    if (entry.at == section.at) {
      writeU32(bytes, entryAt + 8, static_cast<uint32_t>(static_cast<int64_t>(entry.size) + delta));
    } else if (entry.offset > section.offset ||
               (entry.offset == section.offset && entry.at > section.at && entry.size != 0)) {
      writeU32(bytes, entryAt + 4, static_cast<uint32_t>(static_cast<int64_t>(entry.offset) + delta));
    }
  }
}

// ---------------------------------------------------------------------------
// Values worth trying where a count, a length, an offset or an index is read.
// ---------------------------------------------------------------------------

uint32_t interestingU32(Rng& rng, uint32_t current, uint32_t extent) {
  switch (rng.below(16)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return current + 1;
    case 3: return current - 1;
    case 4: return 0x7F;
    case 5: return 0x80;
    case 6: return 0xFFFF;
    case 7: return 0x10000;
    case 8: return 0x7FFFFFFF;
    case 9: return 0x80000000u;
    case 10: return 0xFFFFFFFFu;
    case 11: return 0xFFFFFFFEu;
    case 12: return extent;
    case 13: return extent + 1;
    case 14: return 0x80000000u | static_cast<uint32_t>(rng.below(8));  // an imported-target tag
    default: return static_cast<uint32_t>(rng.below(64));  // a plausible small index
  }
}

uint64_t interestingVarInt(Rng& rng, uint64_t current) {
  switch (rng.below(14)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return current + 1;
    case 3: return current - 1;
    case 4: return current * 2;
    case 5: return 0x7F;
    case 6: return 0x80;
    case 7: return 0x3FFF;
    case 8: return 0x4000;
    case 9: return 0xFFFFFFFFull;
    case 10: return 0x100000000ull;
    case 11: return 0xFFFFFFFFFFFFFFFFull;
    case 12: return 0x7FFFFFFFFFFFFFFFull;
    default: return rng.below(32);
  }
}

uint8_t interestingByte(Rng& rng) {
  static constexpr uint8_t values[] = {0x00, 0x01, 0x02, 0x7F, 0x80, 0x81, 0xC0, 0xFE, 0xFF};
  if (rng.chance(1, 3))
    return static_cast<uint8_t>(rng.below(256));
  if (rng.chance(1, 2))
    return static_cast<uint8_t>(rng.below(16));  // a kind, a flag, a small count
  return values[rng.below(sizeof(values))];
}

// ---------------------------------------------------------------------------
// The mutations. Each takes the module and the generator and returns whether
// it changed anything it meant to (a module without the section it wants
// reports false, and another mutation is drawn).
// ---------------------------------------------------------------------------

struct MutationContext {
  Rng& rng;
  // Same-kind sections of the other seeds, for splicing.
  const std::vector<Bytes>* donors = nullptr;
};

// Sections the phase 3 records live in are drawn more often
// (-0037, -0038, -0053, -0063, -0067).
uint32_t sectionWeight(uint32_t kind) {
  switch (kind) {
    case kTypes: return 8;
    case kTemplates: case kInstantiations: return 8;
    case kErrorCodes: case kGenericDispatch: case kModuleInit: case kDeclarations: return 8;
    case kFunctions: return 8;
    case kCode: return 6;
    case kExports: case kImports: case kClosures: case kClasses: return 5;
    case kVtables: case kItables: case kRuntime: return 4;
    case kStrings: return 3;
    default: return 2;
  }
}

const Entry* pickSection(Rng& rng, const Layout& layout) {
  uint64_t total = 0;
  for (const auto& entry : layout.entries) {
    if (entry.size != 0)
      total += sectionWeight(entry.kind);
  }
  if (total == 0)
    return nullptr;
  uint64_t pick = rng.below(total);
  for (const auto& entry : layout.entries) {
    if (entry.size == 0)
      continue;
    const auto weight = sectionWeight(entry.kind);
    if (pick < weight)
      return &entry;
    pick -= weight;
  }
  return nullptr;
}

// An offset in a section, biased to its first bytes: the schema header and the
// record count are there.
std::size_t offsetIn(Rng& rng, const Entry& section) {
  if (section.size > 8 && rng.chance(1, 6))
    return section.offset + static_cast<std::size_t>(rng.below(8));
  return section.offset + static_cast<std::size_t>(rng.below(section.size));
}

bool mutateBitFlip(Bytes& bytes, MutationContext& context) {
  if (bytes.empty())
    return false;
  bytes[context.rng.below(bytes.size())] ^= static_cast<uint8_t>(1u << context.rng.below(8));
  return true;
}

bool mutateByteSet(Bytes& bytes, MutationContext& context) {
  if (bytes.empty())
    return false;
  bytes[context.rng.below(bytes.size())] = interestingByte(context.rng);
  return true;
}

bool mutateWordSet(Bytes& bytes, MutationContext& context) {
  if (bytes.size() < 4)
    return false;
  const auto at = static_cast<std::size_t>(context.rng.below(bytes.size() - 3));
  const auto value = interestingU32(context.rng, readU32(bytes, at), static_cast<uint32_t>(bytes.size()));
  if (context.rng.chance(1, 3))
    writeU16(bytes, at, static_cast<uint16_t>(value));
  else
    writeU32(bytes, at, value);
  return true;
}

bool mutateTruncate(Bytes& bytes, MutationContext& context) {
  if (bytes.empty())
    return false;
  bytes.resize(static_cast<std::size_t>(context.rng.below(bytes.size())));
  return true;
}

bool mutateInsertRaw(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto at = static_cast<std::size_t>(rng.below(bytes.size() + 1));
  const auto count = static_cast<std::size_t>(1 + rng.below(16));
  Bytes inserted(count);
  for (auto& byte : inserted)
    byte = interestingByte(rng);
  bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(at), inserted.begin(), inserted.end());
  return true;
}

bool mutateDeleteRaw(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  if (bytes.size() < 2)
    return false;
  const auto at = static_cast<std::size_t>(rng.below(bytes.size()));
  const auto count = static_cast<std::size_t>(1 + rng.below(std::min<uint64_t>(16, bytes.size() - at)));
  bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(at),
              bytes.begin() + static_cast<std::ptrdiff_t>(at + count));
  return true;
}

bool mutateHeader(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  if (bytes.size() < kHeaderSize)
    return false;
  switch (rng.below(6)) {
    case 0: bytes[rng.below(4)] ^= static_cast<uint8_t>(1u << rng.below(8)); break;                 // magic
    case 1: writeU16(bytes, 4, static_cast<uint16_t>(rng.below(12))); break;                        // version
    case 2: writeU16(bytes, 6, static_cast<uint16_t>(rng.below(16))); break;                        // flags
    case 3: writeU16(bytes, 6, static_cast<uint16_t>(readU32(bytes, 6) ^ 0x0004)); break;          // relocating stores
    case 4: writeU32(bytes, 8, interestingU32(rng, readU32(bytes, 8), 32)); break;                  // section count
    default: writeU32(bytes, 12, interestingU32(rng, readU32(bytes, 12), static_cast<uint32_t>(bytes.size()))); break;
  }
  return true;
}

bool mutateDirectoryKind(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  if (!layout.valid)
    return false;
  const auto& entry = layout.entries[rng.below(layout.entries.size())];
  uint32_t kind = 0;
  switch (rng.below(5)) {
    case 0: kind = static_cast<uint32_t>(rng.below(40)); break;                                   // any, reserved and unknown included
    case 1: kind = layout.entries[rng.below(layout.entries.size())].kind; break;                  // a duplicate
    case 2: kind = static_cast<uint32_t>(22 + rng.below(12)); break;                              // the newest kinds and one past them
    case 3: kind = interestingU32(rng, entry.kind, 31); break;
    default: {
      // Two sections exchange kinds: each payload is read by the other's reader.
      const auto& other = layout.entries[rng.below(layout.entries.size())];
      writeU32(bytes, other.at, entry.kind);
      kind = other.kind;
      break;
    }
  }
  writeU32(bytes, entry.at, kind);
  return true;
}

bool mutateDirectoryRange(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  if (!layout.valid)
    return false;
  const auto& entry = layout.entries[rng.below(layout.entries.size())];
  const auto fileSize = static_cast<uint32_t>(bytes.size());
  switch (rng.below(5)) {
    case 0: writeU32(bytes, entry.at + 4, interestingU32(rng, entry.offset, fileSize)); break;
    case 1: writeU32(bytes, entry.at + 8, interestingU32(rng, entry.size, fileSize)); break;
    case 2: writeU32(bytes, entry.at + 8, entry.size + static_cast<uint32_t>(1 + rng.below(8))); break;
    case 3: writeU32(bytes, entry.at + 8, entry.size - static_cast<uint32_t>(1 + rng.below(8))); break;
    default: {
      // Overlap another section, the header or the directory.
      const auto& other = layout.entries[rng.below(layout.entries.size())];
      const uint32_t targets[] = {other.offset, other.offset + other.size / 2, 0, layout.directoryOffset};
      writeU32(bytes, entry.at + 4, targets[rng.below(4)]);
      break;
    }
  }
  return true;
}

bool mutateSectionDrop(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const uint32_t count = bytes.size() >= kHeaderSize ? readU32(bytes, 8) : 0;
  if (!layout.valid || layout.entries.size() != count || count < 2)
    return false;
  // The directory is not a section, so it is edited directly: remove one
  // entry and repair what lies after the directory.
  const auto& entry = layout.entries[rng.below(layout.entries.size())];
  const auto directoryEnd = layout.directoryOffset + static_cast<std::size_t>(count) * kEntrySize;
  bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(entry.at),
              bytes.begin() + static_cast<std::ptrdiff_t>(entry.at + kEntrySize));
  writeU32(bytes, 8, count - 1);
  for (const auto& other : layout.entries) {
    if (other.at == entry.at || other.offset < directoryEnd)
      continue;
    const auto at = other.at > entry.at ? other.at - kEntrySize : other.at;
    writeU32(bytes, at + 4, other.offset - static_cast<uint32_t>(kEntrySize));
  }
  return true;
}

bool mutateSectionByte(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? pickSection(rng, layout) : nullptr;
  if (!section)
    return false;
  const auto at = offsetIn(rng, *section);
  if (rng.chance(1, 3))
    bytes[at] ^= static_cast<uint8_t>(1u << rng.below(8));
  else
    bytes[at] = interestingByte(rng);
  return true;
}

// An index: a u32 or a u16 in a section replaced by a value that is plausible
// where a string, type, function, template or module-reference index is read.
bool mutateSectionIndex(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? pickSection(rng, layout) : nullptr;
  if (!section || section->size < 4)
    return false;
  const auto at = section->offset + static_cast<std::size_t>(rng.below(section->size - 3));
  const auto current = readU32(bytes, at);
  if (rng.chance(1, 4)) {
    writeU16(bytes, at, static_cast<uint16_t>(interestingU32(rng, current & 0xFFFF, section->size)));
  } else if (rng.chance(1, 2)) {
    // A neighbouring index: the record still names something, but not its own.
    const auto delta = static_cast<uint32_t>(1 + rng.below(4));
    writeU32(bytes, at, rng.chance(1, 2) ? current + delta : current - delta);
  } else {
    writeU32(bytes, at, interestingU32(rng, current, section->size));
  }
  return true;
}

// A LEB128 count or length rewritten in place, the directory repaired when
// its encoded length changes.
bool mutateSectionVarInt(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? pickSection(rng, layout) : nullptr;
  if (!section)
    return false;
  const auto at = offsetIn(rng, *section);
  const auto end = static_cast<std::size_t>(section->offset) + section->size;
  const auto current = readVarInt(bytes, at, end);
  if (current.length == 0)
    return false;
  auto replacement = encodeVarInt(interestingVarInt(rng, current.value));
  switch (rng.below(8)) {
    case 0:  // an overlong encoding of the same value
      replacement = encodeVarInt(current.value);
      replacement.back() |= 0x80;
      replacement.push_back(0x00);
      break;
    case 1:  // a value past 64 bits
      replacement.assign(10, 0xFF);
      replacement.push_back(0x7F);
      break;
    case 2:  // unterminated
      replacement.assign(static_cast<std::size_t>(1 + rng.below(11)), 0x80);
      break;
    default:
      break;
  }
  spliceInSection(bytes, layout, *section, at, current.length, replacement);
  return true;
}

bool mutateSectionResize(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? pickSection(rng, layout) : nullptr;
  if (!section)
    return false;
  const auto at = offsetIn(rng, *section);
  const auto available = static_cast<std::size_t>(section->offset) + section->size - at;
  switch (rng.below(4)) {
    case 0: {  // insert
      Bytes inserted(static_cast<std::size_t>(1 + rng.below(12)));
      for (auto& byte : inserted)
        byte = interestingByte(rng);
      spliceInSection(bytes, layout, *section, at, 0, inserted);
      break;
    }
    case 1:  // delete
      spliceInSection(bytes, layout, *section, at, static_cast<std::size_t>(1 + rng.below(std::min<uint64_t>(12, available))), {});
      break;
    case 2:  // drop the tail: the last records are missing
      spliceInSection(bytes, layout, *section, at, available, {});
      break;
    default: {  // repeat a run of bytes: a record appears twice
      const auto length = static_cast<std::size_t>(1 + rng.below(std::min<uint64_t>(48, available)));
      const Bytes copy(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                       bytes.begin() + static_cast<std::ptrdiff_t>(at + length));
      spliceInSection(bytes, layout, *section, at, 0, copy);
      break;
    }
  }
  return true;
}

// A whole section replaced by the same kind's payload from another seed:
// every index in it now names this module's strings, types and templates.
bool mutateSectionSplice(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? pickSection(rng, layout) : nullptr;
  if (!section || !context.donors || context.donors->empty())
    return false;
  for (int attempt = 0; attempt < 4; ++attempt) {
    const auto& donor = (*context.donors)[rng.below(context.donors->size())];
    const auto donorLayout = parseLayout(donor);
    const auto* payload = donorLayout.valid ? donorLayout.find(section->kind) : nullptr;
    if (!payload || payload->size == 0 || payload->size > (1u << 20))
      continue;
    const Bytes copy(donor.begin() + payload->offset, donor.begin() + payload->offset + payload->size);
    if (copy.size() == section->size && std::equal(copy.begin(), copy.end(), bytes.begin() + section->offset))
      continue;
    spliceInSection(bytes, layout, *section, section->offset, section->size, copy);
    return true;
  }
  return false;
}

// STRINGS: a varu count, then per string a varu length and its bytes.
struct StringEntry {
  std::size_t lengthAt = 0;
  std::size_t lengthBytes = 0;
  std::size_t dataAt = 0;
  std::size_t length = 0;
};

std::vector<StringEntry> parseStrings(const Bytes& bytes, const Entry& section) {
  std::vector<StringEntry> strings;
  const auto end = static_cast<std::size_t>(section.offset) + section.size;
  const auto count = readVarInt(bytes, section.offset, end);
  if (count.length == 0)
    return strings;
  std::size_t at = section.offset + count.length;
  for (uint64_t index = 0; index < count.value && at < end; ++index) {
    const auto length = readVarInt(bytes, at, end);
    if (length.length == 0 || length.value > end - at - length.length)
      break;
    strings.push_back(StringEntry{at, length.length, at + length.length, static_cast<std::size_t>(length.value)});
    at += length.length + static_cast<std::size_t>(length.value);
  }
  return strings;
}

bool mutateStrings(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? layout.find(kStrings) : nullptr;
  if (!section || section->size == 0)
    return false;
  const auto strings = parseStrings(bytes, *section);
  if (strings.empty())
    return false;
  const auto& chosen = strings[rng.below(strings.size())];
  switch (rng.below(8)) {
    case 0: {  // the count
      const auto end = static_cast<std::size_t>(section->offset) + section->size;
      const auto count = readVarInt(bytes, section->offset, end);
      spliceInSection(bytes, layout, *section, section->offset, count.length,
                      encodeVarInt(interestingVarInt(rng, count.value)));
      break;
    }
    case 1:  // a length, the bytes left as they are
      spliceInSection(bytes, layout, *section, chosen.lengthAt, chosen.lengthBytes,
                      encodeVarInt(interestingVarInt(rng, chosen.length)));
      break;
    case 2: {  // bytes that are not UTF-8
      if (chosen.length == 0)
        return false;
      static constexpr uint8_t invalid[] = {0x80, 0xBF, 0xC0, 0xC1, 0xE0, 0xED, 0xF5, 0xFF, 0x00};
      bytes[chosen.dataAt + rng.below(chosen.length)] = invalid[rng.below(sizeof(invalid))];
      break;
    }
    case 3:  // emptied: a name, a reason or a module identity becomes ""
      spliceInSection(bytes, layout, *section, chosen.lengthAt, chosen.lengthBytes + chosen.length, Bytes{0});
      break;
    case 4: {  // a copy of another string: two names become one
      const auto& other = strings[rng.below(strings.size())];
      Bytes copy(bytes.begin() + static_cast<std::ptrdiff_t>(other.lengthAt),
                 bytes.begin() + static_cast<std::ptrdiff_t>(other.dataAt + other.length));
      spliceInSection(bytes, layout, *section, chosen.lengthAt, chosen.lengthBytes + chosen.length, copy);
      break;
    }
    case 5: {  // one byte changed: member and scope orders, and identities
      if (chosen.length == 0)
        return false;
      const auto at = chosen.dataAt + rng.below(chosen.length);
      bytes[at] = static_cast<uint8_t>('!' + rng.below(94));
      break;
    }
    case 6: {  // grown: display and fingerprint limits
      Bytes grown = encodeVarInt(chosen.length + 4096);
      grown.insert(grown.end(), bytes.begin() + static_cast<std::ptrdiff_t>(chosen.dataAt),
                   bytes.begin() + static_cast<std::ptrdiff_t>(chosen.dataAt + chosen.length));
      grown.insert(grown.end(), 4096, static_cast<uint8_t>('a' + rng.below(26)));
      spliceInSection(bytes, layout, *section, chosen.lengthAt, chosen.lengthBytes + chosen.length, grown);
      break;
    }
    default: {  // a string removed, the count kept
      spliceInSection(bytes, layout, *section, chosen.lengthAt, chosen.lengthBytes + chosen.length, {});
      break;
    }
  }
  return true;
}

// CODE is the functions' bodies end to end, so decoding from its start finds
// every instruction boundary of a well-formed seed.
struct Instruction {
  std::size_t at = 0;
  std::size_t length = 0;
  caldril::vm::Op op{};
};

std::vector<Instruction> decodeCode(const Bytes& bytes, const Entry& section) {
  std::vector<Instruction> instructions;
  const std::vector<uint8_t> code(bytes.begin() + section.offset, bytes.begin() + section.offset + section.size);
  uint32_t pc = 0;
  while (pc < code.size()) {
    caldril::vm::DecodedInst instruction;
    caldril::vm::DecodeError error = caldril::vm::DecodeError::None;
    const uint32_t start = pc;
    if (!caldril::vm::decodeInst(code, pc, instruction, error))
      break;
    instructions.push_back(Instruction{section.offset + start, pc - start, instruction.op});
  }
  return instructions;
}

std::size_t operandSize(caldril::vm::OperandLayout layout, std::size_t operand, std::size_t& offset) {
  using L = caldril::vm::OperandLayout;
  static constexpr std::size_t none[] = {0, 0, 0, 0};
  static constexpr std::size_t u16[] = {2, 0, 0, 0};
  static constexpr std::size_t u16u16[] = {2, 2, 0, 0};
  static constexpr std::size_t u16u16u16[] = {2, 2, 2, 0};
  static constexpr std::size_t u16i32[] = {2, 4, 0, 0};
  static constexpr std::size_t u16u8[] = {2, 1, 0, 0};
  static constexpr std::size_t i32[] = {4, 0, 0, 0};
  static constexpr std::size_t u16u16u16u32[] = {2, 2, 2, 4};
  static constexpr std::size_t u16u16u32[] = {2, 2, 4, 0};
  static constexpr std::size_t u16u16u32u32[] = {2, 2, 4, 4};
  static constexpr std::size_t u16i64[] = {2, 8, 0, 0};
  const std::size_t* sizes = none;
  switch (layout) {
    case L::Removed:
    case L::None: sizes = none; break;
    case L::U16: sizes = u16; break;
    case L::U16_U16: sizes = u16u16; break;
    case L::U16_U16_U16: sizes = u16u16u16; break;
    case L::U16_I32: sizes = u16i32; break;
    case L::U16_U8: sizes = u16u8; break;
    case L::U16_U32: sizes = u16i32; break;
    case L::I32: sizes = i32; break;
    case L::U16_U16_U16_U32: sizes = u16u16u16u32; break;
    case L::U16_U16_U32: sizes = u16u16u32; break;
    case L::U16_U16_U32_U32: sizes = u16u16u32u32; break;
    case L::U16_I64: sizes = u16i64; break;
  }
  offset = 1;
  for (std::size_t index = 0; index < operand; ++index)
    offset += sizes[index];
  return sizes[operand];
}

bool mutateCode(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  const auto* section = layout.valid ? layout.find(kCode) : nullptr;
  if (!section || section->size == 0)
    return false;
  const auto instructions = decodeCode(bytes, *section);
  if (instructions.empty())
    return false;
  const auto& chosen = instructions[rng.below(instructions.size())];
  const auto& info = caldril::vm::opInfo(chosen.op);
  const auto choice = rng.below(10);
  if (choice == 0) {
    // Another opcode with the same operand layout: the rest still decodes,
    // so the verifier, not the decoder, has to judge it.
    std::vector<uint8_t> same;
    for (std::size_t op = 0; op < caldril::vm::opCount(); ++op) {
      if (caldril::vm::kOpInfo[op].layout == info.layout && op != static_cast<std::size_t>(chosen.op))
        same.push_back(static_cast<uint8_t>(op));
    }
    if (same.empty())
      return false;
    bytes[chosen.at] = same[rng.below(same.size())];
    return true;
  }
  if (choice == 1) {
    // Any opcode byte, the invalid ones included.
    bytes[chosen.at] = static_cast<uint8_t>(rng.below(caldril::vm::opCount() + 8));
    return true;
  }
  if (choice == 2) {
    // One instruction overwritten by another of the same length.
    const auto& other = instructions[rng.below(instructions.size())];
    if (other.length != chosen.length || other.at == chosen.at)
      return false;
    std::copy(bytes.begin() + static_cast<std::ptrdiff_t>(other.at),
              bytes.begin() + static_cast<std::ptrdiff_t>(other.at + other.length),
              bytes.begin() + static_cast<std::ptrdiff_t>(chosen.at));
    return true;
  }
  if (info.operandCount == 0)
    return false;
  const auto operand = static_cast<std::size_t>(rng.below(info.operandCount));
  std::size_t offset = 0;
  const auto size = operandSize(info.layout, operand, offset);
  if (size == 0 || offset + size > chosen.length)
    return false;
  const auto at = chosen.at + offset;
  uint64_t current = 0;
  for (std::size_t index = 0; index < size; ++index)
    current |= static_cast<uint64_t>(bytes[at + index]) << (8 * index);
  uint64_t value = 0;
  using K = caldril::vm::OperandKind;
  switch (info.operands[operand]) {
    case K::Reg:
    case K::Local: {
      const uint64_t choices[] = {0, 1, current + 1, current - 1, 0xFFFF, 0xFFFE, 0x100, rng.below(24)};
      value = choices[rng.below(8)];
      break;
    }
    case K::Intrinsic:
      // Every id, the retired and the unassigned ones and a few past the last.
      value = rng.chance(1, 8) ? 0xFFFF : rng.below(caldril::vm::kLastIntrinsicId + 6);
      break;
    case K::BranchRel: {
      const uint64_t choices[] = {0, 1, static_cast<uint64_t>(-1), current + 1, current - 1, static_cast<uint64_t>(-static_cast<int64_t>(chosen.length)),
                                  static_cast<uint64_t>(-static_cast<int64_t>(chosen.at - section->offset)), 0x7FFFFFFF, 0x80000000ull,
                                  rng.below(64), static_cast<uint64_t>(-static_cast<int64_t>(rng.below(64)))};
      value = choices[rng.below(11)];
      break;
    }
    case K::ArgCount: {
      const uint64_t choices[] = {0, 1, current + 1, current - 1, 255, 256, 0xFFFF, rng.below(8)};
      value = choices[rng.below(8)];
      break;
    }
    case K::ImmU16:
    case K::FlagsU16: {
      // Field indices, flags and THROW's code operand: the catalogue, the
      // program-code range (0x8000 + an ERROR_CODES index) and what lies between.
      const uint64_t choices[] = {0, 1, 2, current + 1, current - 1, 30, 31, 32, 0x7FFF, 0x8000, 0x8001, 0xFFFF, rng.below(40), 0x8000 + rng.below(8)};
      value = choices[rng.below(14)];
      break;
    }
    case K::ImmU8:
      value = rng.below(4) == 0 ? 0xFF : rng.below(4);
      break;
    case K::ImmI64: {
      const uint64_t choices[] = {0, 1, static_cast<uint64_t>(-1), 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, 0x7FFFFFFF, 0x80000000ull, current + 1};
      value = choices[rng.below(8)];
      break;
    }
    default: {
      // Functions, imports, types, tokens, fields, slots, string ids and i32
      // immediates: in range, one past it, and the extremes.
      const uint64_t choices[] = {0, 1, current + 1, current - 1, 0x7FFFFFFF, 0x80000000ull, 0xFFFFFFFFull, 0xFFFF, rng.below(16), rng.below(256)};
      value = choices[rng.below(10)];
      break;
    }
  }
  for (std::size_t index = 0; index < size; ++index)
    bytes[at + index] = static_cast<uint8_t>(value >> (8 * index));
  return true;
}

// The phase 3 records: one field of TYPES (shape identities and their
// back-references), TEMPLATES and INSTANTIATIONS (template arguments),
// ERROR_CODES, GENERIC_DISPATCH, MODULE_INIT, DECLARATIONS, CLOSURES, or the
// EXPORTS obligation table, set to a value its reader has to range-check.
bool mutatePhase3Record(Bytes& bytes, MutationContext& context) {
  auto& rng = context.rng;
  const auto layout = parseLayout(bytes);
  if (!layout.valid)
    return false;
  static constexpr uint32_t kinds[] = {kTypes, kTemplates, kInstantiations, kErrorCodes, kGenericDispatch,
                                       kModuleInit, kDeclarations, kClosures, kExports, kImports};
  std::vector<const Entry*> present;
  for (const auto kind : kinds) {
    if (const auto* entry = layout.find(kind); entry && entry->size != 0)
      present.push_back(entry);
  }
  if (present.empty())
    return false;
  const auto& section = *present[rng.below(present.size())];
  const auto at = offsetIn(rng, section);
  const auto end = static_cast<std::size_t>(section.offset) + section.size;
  switch (rng.below(4)) {
    case 0:  // a kind, a flag, an effect, a nullability
      bytes[at] = static_cast<uint8_t>(rng.below(14));
      break;
    case 1:  // an index into STRINGS, TYPES, FUNCTIONS, TEMPLATES or MODULE_REFERENCES
      if (at + 4 > end)
        return false;
      writeU32(bytes, at, rng.chance(1, 4) ? interestingU32(rng, readU32(bytes, at), section.size)
                                           : static_cast<uint32_t>(rng.below(48)));
      break;
    case 2: {  // a count or a depth
      const auto current = readVarInt(bytes, at, end);
      if (current.length == 0)
        return false;
      spliceInSection(bytes, layout, section, at, current.length, encodeVarInt(interestingVarInt(rng, current.value)));
      break;
    }
    default:  // a schema version or a u16 code
      if (at + 2 > end)
        return false;
      writeU16(bytes, at, static_cast<uint16_t>(rng.chance(1, 2) ? rng.below(8) : interestingU32(rng, readU32(bytes, at) & 0xFFFF, 0x8000)));
      break;
  }
  return true;
}

struct Mutation {
  const char* name;
  bool (*apply)(Bytes&, MutationContext&);
  uint32_t weight;
};

constexpr Mutation kMutations[] = {
    {"bit-flip", mutateBitFlip, 4},
    {"byte-set", mutateByteSet, 4},
    {"word-set", mutateWordSet, 3},
    {"truncate", mutateTruncate, 1},
    {"insert-raw", mutateInsertRaw, 1},
    {"delete-raw", mutateDeleteRaw, 1},
    {"header", mutateHeader, 1},
    {"directory-kind", mutateDirectoryKind, 2},
    {"directory-range", mutateDirectoryRange, 2},
    {"section-drop", mutateSectionDrop, 2},
    {"section-byte", mutateSectionByte, 10},
    {"section-index", mutateSectionIndex, 12},
    {"section-count", mutateSectionVarInt, 8},
    {"section-resize", mutateSectionResize, 5},
    {"section-splice", mutateSectionSplice, 3},
    {"strings", mutateStrings, 6},
    {"code", mutateCode, 16},
    {"phase3-record", mutatePhase3Record, 14},
};
constexpr std::size_t kMutationCount = sizeof(kMutations) / sizeof(kMutations[0]);

std::size_t pickMutation(Rng& rng) {
  uint64_t total = 0;
  for (const auto& mutation : kMutations)
    total += mutation.weight;
  uint64_t pick = rng.below(total);
  for (std::size_t index = 0; index < kMutationCount; ++index) {
    if (pick < kMutations[index].weight)
      return index;
    pick -= kMutations[index].weight;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// The interpreter-directed mutator (W3, engineering/threat-model.html section 8).
//
// The mutations above change a module's bytes, and the reader refuses most of
// what they make: in the sanitizer run over the corpus, 10% of their mutants
// verified and fewer reached a changed instruction. These change code only,
// in place and at the same length, so the container, the directory and every
// other section stay as the compiler wrote them. They are guided by the seed's
// own frame tables (each register's and local's declared kind, its role and
// its storage) and by the instructions the unmutated seed executes, so that
// most mutants verify and the changed instruction runs. What they probe is
// what VM-VER-014(7) says memory safety and isolation rest on: the run-time
// checks of handles, fields, addresses, intrinsic operands, calls and
// capabilities, under values and orders no compiler emits.
//
// A mutant is a list of patches to its seed's bytes. Each patch is one
// instruction rewritten at its own length, so the patches are independent:
// `--drop` leaves some out, which is how a finding is minimised.
// ---------------------------------------------------------------------------

namespace vm = caldril::vm;

enum class Mutator : uint8_t { Loader, Interp };

struct FunctionModel {
  std::string name;
  std::size_t fileAt = 0;  // its first code byte in the module file
  uint32_t size = 0;
  uint16_t regCount = 0;
  uint16_t localCount = 0;
  uint16_t argCount = 0;
  std::vector<vm::VmValueType> regTypes;
  std::vector<uint8_t> regRoles;
  std::vector<vm::VmValueType> localTypes;
  std::vector<uint8_t> localRoles;
  std::size_t firstSite = 0;         // its instructions are sites [firstSite, firstSite + siteCount)
  std::size_t siteCount = 0;
};

// One instruction of the seed: where it is, and what it was.
struct Site {
  uint32_t function = 0;
  uint32_t pc = 0;
  std::size_t at = 0;  // in the module file
  uint32_t length = 0;
  vm::DecodedInst inst{};
};

struct CodeModel {
  bool valid = false;
  std::string why;  // when it is not
  std::string moduleName;
  std::vector<FunctionModel> functions;
  std::vector<Site> sites;
  std::vector<std::size_t> executed;  // the sites the unmutated seed runs
  std::vector<std::vector<std::size_t>> executedByOp;  // the same, one list for each opcode they hold
  std::map<std::string, std::vector<uint32_t>> functionsByName;
  uint32_t stringCount = 0;
  uint32_t tokenCount = 0;
  uint32_t importCount = 0;

  std::optional<std::size_t> siteAt(uint32_t function, uint32_t pc) const {
    if (function >= functions.size())
      return std::nullopt;
    const auto& model = functions[function];
    const auto begin = sites.begin() + static_cast<std::ptrdiff_t>(model.firstSite);
    const auto end = begin + static_cast<std::ptrdiff_t>(model.siteCount);
    const auto found = std::lower_bound(begin, end, pc, [](const Site& site, uint32_t value) { return site.pc < value; });
    if (found == end || found->pc != pc)
      return std::nullopt;
    return static_cast<std::size_t>(found - sites.begin());
  }
};

// The seed read by the VM's own reader for its frame tables, and its code
// decoded from the file's bytes, where CODE places each function's body.
CodeModel buildCodeModel(const Bytes& bytes) {
  CodeModel model;
  vm::ModuleImage image;
  std::string error;
  if (!vm::readModuleFile(bytes, image, &error)) {
    model.why = "the reader refuses it: " + error;
    return model;
  }
  const auto layout = parseLayout(bytes);
  const auto* code = layout.valid ? layout.find(kCode) : nullptr;
  if (!code || code->size == 0) {
    model.why = "it has no code";
    return model;
  }
  if (image.moduleNameSid < image.stringPool.size())
    model.moduleName = image.stringPool[image.moduleNameSid];
  model.stringCount = static_cast<uint32_t>(image.stringPool.size());
  model.tokenCount = static_cast<uint32_t>(image.tokens.empty() ? image.rmodTokens.size() : image.tokens.size());
  model.importCount = static_cast<uint32_t>(image.imports.size());
  std::size_t at = code->offset;
  const auto end = static_cast<std::size_t>(code->offset) + code->size;
  for (uint32_t index = 0; index < image.functions.size(); ++index) {
    const auto& function = image.functions[index];
    FunctionModel entry;
    entry.name = function.name;
    entry.fileAt = at;
    entry.size = static_cast<uint32_t>(function.code.size());
    entry.regCount = function.regCount;
    entry.localCount = function.localCount;
    entry.argCount = function.argCount;
    entry.regTypes = function.regTypes;
    entry.localTypes = function.localTypes;
    for (const auto role : function.regRoles)
      entry.regRoles.push_back(static_cast<uint8_t>(role));
    for (const auto role : function.localRoles)
      entry.localRoles.push_back(static_cast<uint8_t>(role));
    if (at + entry.size > end) {
      model.why = "FUNCTIONS and CODE disagree";
      return model;
    }
    // Decoded from the file, not from the image: the loader may patch code.
    const std::vector<uint8_t> body(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                                    bytes.begin() + static_cast<std::ptrdiff_t>(at + entry.size));
    entry.firstSite = model.sites.size();
    for (uint32_t pc = 0; pc < body.size();) {
      Site site;
      site.function = index;
      site.pc = pc;
      site.at = at + pc;
      vm::DecodeError decodeError = vm::DecodeError::None;
      if (!vm::decodeInst(body, pc, site.inst, decodeError)) {
        model.why = "function " + entry.name + " does not decode";
        return model;
      }
      site.length = pc - site.pc;
      model.sites.push_back(site);
    }
    entry.siteCount = model.sites.size() - entry.firstSite;
    at += entry.size;
    model.functionsByName[entry.name].push_back(index);
    model.functions.push_back(std::move(entry));
  }
  model.valid = !model.sites.empty();
  if (!model.valid)
    model.why = "it has no instructions";
  return model;
}

struct InterpMutation {
  const char* name;
  uint32_t weight;
};

enum InterpKind : uint8_t { kImm, kOpFamily, kBranch, kReg, kLocal, kField, kCall, kIntrinsic, kReplace, kSwap, kSkip, kThrow };

constexpr InterpMutation kInterpMutations[] = {
    {"imm", 6},        // a constant: i32, i64 or f64 bits by the register's kind, a bool byte, a string, type or token index
    {"op-family", 5},  // another opcode of the same operands: arithmetic, comparison, indirect width, field width, store enter/exit
    {"branch", 3},     // a conditional inverted, or a branch sent to another instruction of its function
    {"reg", 6},        // a register operand replaced by another register of the same declared kind and role
    {"local", 3},      // a local operand replaced by another local of the same kind, role and storage
    {"field", 6},      // a field index, a field address offset or a copy size moved
    {"call", 4},       // a callee of the same arity, another import, a slot, an argument count, a dispatch flag
    {"intrinsic", 5},  // another live intrinsic of the same arity, or of another arity with the count to match
    {"replace", 2},    // an instruction overwritten by another of its function at the same length
    {"swap", 2},       // two neighbouring instructions of the same length exchanged
    {"skip", 3},       // a five-byte instruction replaced by a branch to the next one
    {"throw", 3},      // THROW's code across the catalogue and the program range
};
constexpr std::size_t kInterpMutationCount = sizeof(kInterpMutations) / sizeof(kInterpMutations[0]);

struct Patch {
  std::size_t at = 0;
  Bytes bytes;
  uint8_t kind = 0;
  uint32_t function = 0;
  uint32_t pc = 0;
};

// Opcodes that read the same operands, so one can stand for another and the
// verifier still has to judge the result.
const std::vector<std::vector<vm::Op>>& opFamilies() {
  using O = vm::Op;
  static const std::vector<std::vector<O>> families = {
      {O::I32_ADD, O::I32_AND, O::I32_OR, O::I32_XOR, O::I32_SHL, O::I32_SHR},
      {O::I32_EQ, O::I32_NE, O::I32_LT, O::STR_EQ},
      {O::F64_ADD, O::F64_SUB, O::F64_MUL, O::F64_DIV},
      {O::F64_EQ, O::F64_NE, O::F64_LT, O::F64_LE, O::F64_GT, O::F64_GE},
      {O::MOV, O::BOOL_NOT, O::F64_NEG, O::U8_WRAP},
      {O::BOOL_AND, O::BOOL_OR},
      {O::BR_TRUE, O::BR_FALSE},
      {O::LD_FIELD, O::LD_FIELD64, O::LD_FIELD_WIDE},
      {O::ST_FIELD, O::ST_FIELD64, O::ST_FIELD_WIDE},
      {O::CALL_IFACE_WINDOW, O::CALL_VIRT_WINDOW},
      {O::BR, O::ENTER_FINALLY, O::RETHROW_HANDLER},
  };
  return families;
}

const std::vector<vm::Op>* familyOf(vm::Op op) {
  for (const auto& family : opFamilies()) {
    if (std::find(family.begin(), family.end(), op) != family.end())
      return &family;
  }
  return nullptr;
}

bool hasOperand(vm::Op op, vm::OperandKind kind) {
  const auto& info = vm::opInfo(op);
  for (std::size_t index = 0; index < info.operandCount; ++index) {
    if (info.operands[index] == kind)
      return true;
  }
  return false;
}

uint64_t operandValue(const Bytes& instruction, vm::OperandLayout layout, std::size_t operand) {
  std::size_t offset = 0;
  const auto size = operandSize(layout, operand, offset);
  uint64_t value = 0;
  for (std::size_t index = 0; index < size && offset + index < instruction.size(); ++index)
    value |= static_cast<uint64_t>(instruction[offset + index]) << (8 * index);
  return value;
}

void setOperand(Bytes& instruction, vm::OperandLayout layout, std::size_t operand, uint64_t value) {
  std::size_t offset = 0;
  const auto size = operandSize(layout, operand, offset);
  for (std::size_t index = 0; index < size && offset + index < instruction.size(); ++index)
    instruction[offset + index] = static_cast<uint8_t>(value >> (8 * index));
}

std::vector<std::size_t> operandsOfKind(vm::Op op, vm::OperandKind kind) {
  std::vector<std::size_t> found;
  const auto& info = vm::opInfo(op);
  for (std::size_t index = 0; index < info.operandCount; ++index) {
    if (info.operands[index] == kind)
      found.push_back(index);
  }
  return found;
}

std::vector<std::size_t> applicableKinds(const CodeModel& model, const Site& site) {
  using O = vm::Op;
  const auto op = site.inst.op;
  std::vector<std::size_t> kinds;
  switch (op) {
    case O::I32_CONST: case O::F64_CONST: case O::BOOL_CONST: case O::STRING_CONST:
    case O::CONST_TID: case O::NEW_OBJ: case O::PROVIDERS:
      kinds.push_back(kImm);
      break;
    default:
      break;
  }
  if (familyOf(op))
    kinds.push_back(kOpFamily);
  if (hasOperand(op, vm::OperandKind::BranchRel))
    kinds.push_back(kBranch);
  if (hasOperand(op, vm::OperandKind::Reg))
    kinds.push_back(kReg);
  if (hasOperand(op, vm::OperandKind::Local))
    kinds.push_back(kLocal);
  switch (op) {
    case O::LD_FIELD: case O::ST_FIELD: case O::LD_FIELD64: case O::ST_FIELD64: case O::LD_FIELD_WIDE:
    case O::ST_FIELD_WIDE:
      kinds.push_back(kField);
      break;
    case O::CALL: case O::CALL_WINDOW: case O::CALL_IMPORT_WINDOW: case O::CALL_CLOSURE_WINDOW:
    case O::CALL_VIRT_WINDOW: case O::CALL_IFACE_WINDOW: case O::CALL_NATIVE:
      kinds.push_back(kCall);
      break;
    case O::CALL_INTRINSIC:
      kinds.push_back(kIntrinsic);
      break;
    case O::THROW:
      kinds.push_back(kThrow);
      break;
    default:
      break;
  }
  kinds.push_back(kReplace);
  const auto& function = model.functions[site.function];
  const auto index = static_cast<std::size_t>(&site - model.sites.data());
  if (index + 1 < function.firstSite + function.siteCount) {
    if (site.length == 5)
      kinds.push_back(kSkip);
    if (model.sites[index + 1].length == site.length)
      kinds.push_back(kSwap);
  }
  return kinds;
}

// Writes `instruction` over the site's bytes and records the bytes that
// changed as one patch. Nothing changed is no mutation.
bool recordPatch(Bytes& bytes, const Site& site, const Bytes& instruction, uint8_t kind, std::vector<Patch>& patches) {
  std::size_t first = 0;
  while (first < instruction.size() && bytes[site.at + first] == instruction[first])
    ++first;
  if (first == instruction.size())
    return false;
  std::size_t last = instruction.size();
  while (last > first && bytes[site.at + last - 1] == instruction[last - 1])
    --last;
  Patch patch;
  patch.at = site.at + first;
  patch.bytes.assign(instruction.begin() + static_cast<std::ptrdiff_t>(first),
                     instruction.begin() + static_cast<std::ptrdiff_t>(last));
  patch.kind = kind;
  patch.function = site.function;
  patch.pc = site.pc;
  std::copy(patch.bytes.begin(), patch.bytes.end(), bytes.begin() + static_cast<std::ptrdiff_t>(patch.at));
  patches.push_back(std::move(patch));
  return true;
}

uint64_t interestingI32(Rng& rng, uint32_t current) {
  const uint64_t choices[] = {0, 1, 0xFFFFFFFFu, 2, 0x80000000u, 0x7FFFFFFFu, current + 1u, current - 1u, 0u - current,
                              0xFFFF, 0x10000, 255, 256, 31, 32, 63, 64, 1u << 24, 1u << 30, rng.below(16)};
  return choices[rng.below(sizeof(choices) / sizeof(choices[0]))] & 0xFFFFFFFFu;
}

uint64_t interestingF32Bits(Rng& rng, uint32_t current) {
  const uint64_t choices[] = {0x7FC00000u, 0xFFC00000u, 0x7F800000u, 0xFF800000u, 0x80000000u, 0x7F7FFFFFu, 0x00000001u,
                              0x00800000u, 0x4F000000u, 0xCF000000u, 0x3F800000u, 0x437F0000u, 0x43800000u,
                              current ^ (1u << rng.below(32))};
  return choices[rng.below(sizeof(choices) / sizeof(choices[0]))];
}

uint64_t interestingF64Bits(Rng& rng, uint64_t current) {
  const uint64_t choices[] = {0x7FF8000000000000ull, 0xFFF8000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
                              0x8000000000000000ull, 0x7FEFFFFFFFFFFFFFull, 0x0000000000000001ull, 0x0010000000000000ull,
                              0x4340000000000000ull, 0x43E0000000000000ull, 0xC3E0000000000000ull, 0x41E0000000000000ull,
                              0xC1E0000000200000ull, 0x41DFFFFFFFC00000ull, 0x3FF0000000000000ull, 0xBFF0000000000000ull,
                              0x3FE0000000000000ull, 0x406FE00000000000ull, current ^ (1ull << rng.below(64))};
  return choices[rng.below(sizeof(choices) / sizeof(choices[0]))];
}

// Another register (or local) of the same declared kind and role; with no
// declared kinds, any other in range.
std::optional<uint64_t> sameKindSlot(Rng& rng, uint16_t count, const std::vector<vm::VmValueType>& types,
                                     const std::vector<uint8_t>& roles, uint64_t current) {
  if (count < 2)
    return std::nullopt;
  std::vector<uint16_t> candidates;
  for (uint16_t slot = 0; slot < count; ++slot) {
    if (slot == current)
      continue;
    if (current < types.size() && slot < types.size() && types[slot] != types[current])
      continue;
    if (current < roles.size() && slot < roles.size() && roles[slot] != roles[current])
      continue;
    candidates.push_back(slot);
  }
  if (candidates.empty())
    return std::nullopt;
  return candidates[rng.below(candidates.size())];
}

bool mutateSite(Bytes& bytes, const CodeModel& model, const Site& site, std::size_t kind, Rng& rng,
                std::vector<Patch>& patches) {
  using O = vm::Op;
  using K = vm::OperandKind;
  const auto op = site.inst.op;
  const auto& info = vm::opInfo(op);
  const auto& function = model.functions[site.function];
  const auto siteIndex = static_cast<std::size_t>(&site - model.sites.data());
  Bytes instruction(bytes.begin() + static_cast<std::ptrdiff_t>(site.at),
                    bytes.begin() + static_cast<std::ptrdiff_t>(site.at + site.length));
  const auto regType = [&](uint64_t reg) -> std::optional<vm::VmValueType> {
    if (reg < function.regTypes.size())
      return function.regTypes[reg];
    return std::nullopt;
  };
  switch (kind) {
    case kImm: {
      const auto current = operandValue(instruction, info.layout, 1);
      uint64_t value = current;
      switch (op) {
        case O::I32_CONST:
          value = regType(site.inst.a) == vm::VmValueType::F32 ? interestingF32Bits(rng, static_cast<uint32_t>(current))
                                                               : interestingI32(rng, static_cast<uint32_t>(current));
          break;
        case O::F64_CONST:
          value = interestingF64Bits(rng, current);
          break;
        case O::BOOL_CONST: {
          const uint64_t choices[] = {0, 1, 2, 0x7F, 0x80, 0xFF};
          value = choices[rng.below(6)];
          break;
        }
        case O::STRING_CONST:
          value = rng.chance(7, 8) ? rng.below(std::max<uint32_t>(model.stringCount, 1)) : model.stringCount;
          break;
        case O::PROVIDERS:
          value = rng.chance(7, 8) ? rng.below(std::max<uint32_t>(model.tokenCount, 1)) : current + 1;
          break;
        default: {  // CONST_TID, NEW_OBJ: a neighbouring type, a small one
          const uint64_t choices[] = {current + 1, current - 1, current + 2, current - 2, 0, rng.below(64)};
          value = choices[rng.below(6)] & 0xFFFFFFFFu;
          break;
        }
      }
      setOperand(instruction, info.layout, 1, value);
      break;
    }
    case kOpFamily: {
      const auto* family = familyOf(op);
      if (!family || family->size() < 2)
        return false;
      auto replacement = (*family)[rng.below(family->size())];
      if (replacement == op)
        replacement = (*family)[(static_cast<std::size_t>(std::find(family->begin(), family->end(), op) - family->begin()) + 1) % family->size()];
      if (vm::opInfo(replacement).layout != info.layout)
        return false;
      instruction[0] = static_cast<uint8_t>(replacement);
      break;
    }
    case kBranch: {
      if ((op == O::BR_TRUE || op == O::BR_FALSE) && rng.chance(1, 3)) {
        instruction[0] = static_cast<uint8_t>(op == O::BR_TRUE ? O::BR_FALSE : O::BR_TRUE);
        break;
      }
      const auto operands = operandsOfKind(op, K::BranchRel);
      if (operands.empty() || function.siteCount < 2)
        return false;
      std::size_t target = 0;
      if (rng.chance(1, 2)) {
        // Nearby: a loop's head or the next block.
        const auto low = siteIndex >= function.firstSite + 8 ? siteIndex - 8 : function.firstSite;
        const auto high = std::min(siteIndex + 9, function.firstSite + function.siteCount);
        target = low + static_cast<std::size_t>(rng.below(high - low));
      } else {
        target = function.firstSite + static_cast<std::size_t>(rng.below(function.siteCount));
      }
      const auto offset = static_cast<int64_t>(model.sites[target].pc) - static_cast<int64_t>(site.pc + site.length);
      setOperand(instruction, info.layout, operands.front(), static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
      break;
    }
    case kReg: {
      const auto operands = operandsOfKind(op, K::Reg);
      if (operands.empty())
        return false;
      const auto operand = operands[rng.below(operands.size())];
      const auto current = operandValue(instruction, info.layout, operand);
      const auto replacement = sameKindSlot(rng, function.regCount, function.regTypes, function.regRoles, current);
      if (!replacement)
        return false;
      setOperand(instruction, info.layout, operand, *replacement);
      break;
    }
    case kLocal: {
      const auto operands = operandsOfKind(op, K::Local);
      if (operands.empty())
        return false;
      const auto current = operandValue(instruction, info.layout, operands.front());
      const auto replacement = sameKindSlot(rng, function.localCount, function.localTypes, function.localRoles, current);
      if (!replacement)
        return false;
      setOperand(instruction, info.layout, operands.front(), *replacement);
      break;
    }
    case kField: {
      // LD_FIELD* carry it third; ST_FIELD* second.
      const std::size_t operand = (op == O::ST_FIELD || op == O::ST_FIELD64 || op == O::ST_FIELD_WIDE) ? 1 : 2;
      const auto current = operandValue(instruction, info.layout, operand);
      // Another value the same opcode uses in this function is often a real
      // field of another class.
      std::vector<uint64_t> seen;
      for (std::size_t index = function.firstSite; index < function.firstSite + function.siteCount; ++index) {
        const auto& other = model.sites[index];
        if (other.inst.op == op) {
          const Bytes otherBytes(bytes.begin() + static_cast<std::ptrdiff_t>(other.at),
                                 bytes.begin() + static_cast<std::ptrdiff_t>(other.at + other.length));
          const auto value = operandValue(otherBytes, info.layout, operand);
          if (value != current)
            seen.push_back(value);
        }
      }
      const uint64_t choices[] = {current + 1, current - 1, 0, current * 2, current + 8, 0xFFFF,
                                  seen.empty() ? current + 4 : seen[rng.below(seen.size())]};
      setOperand(instruction, info.layout, operand, choices[rng.below(7)] & 0xFFFF);
      break;
    }
    case kCall: {
      switch (op) {
        case O::CALL:
        case O::CALL_WINDOW: {
          const auto current = site.inst.a;
          if (current >= model.functions.size())
            return false;
          std::vector<uint16_t> candidates;
          for (std::size_t index = 0; index < model.functions.size() && index <= 0xFFFF; ++index) {
            if (index != current && model.functions[index].argCount == model.functions[current].argCount)
              candidates.push_back(static_cast<uint16_t>(index));
          }
          if (candidates.empty())
            return false;
          setOperand(instruction, info.layout, 0, candidates[rng.below(candidates.size())]);
          break;
        }
        case O::CALL_IMPORT_WINDOW:
        case O::CALL_NATIVE:
          if (model.importCount < 2)
            return false;
          setOperand(instruction, info.layout, 0, rng.below(model.importCount));
          break;
        case O::CALL_CLOSURE_WINDOW:
          setOperand(instruction, info.layout, 0, rng.chance(1, 2) ? site.inst.a + 1u : site.inst.a - 1u);
          break;
        default: {  // CALL_VIRT_WINDOW, CALL_IFACE_WINDOW: base, result, flags, slot
          switch (rng.below(3)) {
            case 0: setOperand(instruction, info.layout, 0, rng.chance(1, 2) ? site.inst.a + 1u : site.inst.a - 1u); break;
            case 1: setOperand(instruction, info.layout, 2, site.inst.c ^ 1u); break;
            default: {
              const uint64_t choices[] = {site.inst.uimm + 1ull, site.inst.uimm - 1ull, 0, rng.below(8), 0xFFFFFFFFull};
              setOperand(instruction, info.layout, 3, choices[rng.below(5)] & 0xFFFFFFFFu);
              break;
            }
          }
          break;
        }
      }
      break;
    }
    case kIntrinsic: {
      // Operand kinds are checked by the handler at run time, not at load
      // (threat model, section 3, item 4): the same arity verifies.
      std::vector<uint16_t> same;
      std::vector<uint16_t> live;
      for (uint16_t id = 1; id <= vm::kLastIntrinsicId; ++id) {
        const auto arity = vm::intrinsicArgumentCountFromId(id);
        if (!arity || vm::isRetiredIntrinsicId(id) || id == site.inst.a)
          continue;
        live.push_back(id);
        if (*arity == site.inst.b)
          same.push_back(id);
      }
      if (!same.empty() && rng.chance(7, 8)) {
        setOperand(instruction, info.layout, 0, same[rng.below(same.size())]);
      } else if (!live.empty()) {
        const auto id = live[rng.below(live.size())];
        setOperand(instruction, info.layout, 0, id);
        setOperand(instruction, info.layout, 1, *vm::intrinsicArgumentCountFromId(id));
      } else {
        return false;
      }
      break;
    }
    case kReplace: {
      std::vector<std::size_t> candidates;
      for (std::size_t index = function.firstSite; index < function.firstSite + function.siteCount; ++index) {
        if (index != siteIndex && model.sites[index].length == site.length)
          candidates.push_back(index);
      }
      if (candidates.empty())
        return false;
      const auto& other = model.sites[candidates[rng.below(candidates.size())]];
      std::copy(bytes.begin() + static_cast<std::ptrdiff_t>(other.at),
                bytes.begin() + static_cast<std::ptrdiff_t>(other.at + other.length), instruction.begin());
      // A relative branch keeps its target, not its offset.
      const auto operands = operandsOfKind(other.inst.op, K::BranchRel);
      if (!operands.empty()) {
        const auto target = static_cast<int64_t>(other.pc + other.length) + other.inst.imm;
        const auto offset = target - static_cast<int64_t>(site.pc + site.length);
        setOperand(instruction, vm::opInfo(other.inst.op).layout, operands.front(), static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
      }
      break;
    }
    case kSwap: {
      if (siteIndex + 1 >= function.firstSite + function.siteCount)
        return false;
      const auto& next = model.sites[siteIndex + 1];
      if (next.length != site.length || hasOperand(op, K::BranchRel) || hasOperand(next.inst.op, K::BranchRel))
        return false;
      Bytes pair(bytes.begin() + static_cast<std::ptrdiff_t>(site.at),
                 bytes.begin() + static_cast<std::ptrdiff_t>(next.at + next.length));
      std::rotate(pair.begin(), pair.begin() + static_cast<std::ptrdiff_t>(site.length), pair.end());
      Site both = site;
      both.length = site.length + next.length;
      return recordPatch(bytes, both, pair, static_cast<uint8_t>(kind), patches);
    }
    case kSkip: {
      // BR is five bytes: an opcode and an offset from the next instruction.
      if (site.length != 5 || siteIndex + 1 >= function.firstSite + function.siteCount)
        return false;
      instruction.assign(5, 0);
      instruction[0] = static_cast<uint8_t>(O::BR);
      break;
    }
    case kThrow: {
      const uint64_t choices[] = {rng.below(32), 0, 31, 32, 0x7FFF, 0x8000 + rng.below(4), 0xFFFF};
      setOperand(instruction, info.layout, 0, choices[rng.below(7)]);
      break;
    }
    default:
      return false;
  }
  return recordPatch(bytes, site, instruction, static_cast<uint8_t>(kind), patches);
}

// One mutation of the seed's code: an instruction it runs (seven times in
// eight, when it runs any), and a change its opcode admits. Half the time the
// opcode is drawn first, so that a THROW or a field store is drawn as often
// as the moves that outnumber them.
bool mutateCodeModel(Bytes& bytes, const CodeModel& model, Rng& rng, std::vector<Patch>& patches) {
  std::size_t index = 0;
  if (model.executed.empty() || rng.chance(1, 8)) {
    index = static_cast<std::size_t>(rng.below(model.sites.size()));
  } else if (rng.chance(1, 2)) {
    index = model.executed[rng.below(model.executed.size())];
  } else {
    const auto& sameOp = model.executedByOp[rng.below(model.executedByOp.size())];
    index = sameOp[rng.below(sameOp.size())];
  }
  const Site& site = model.sites[index];
  const auto kinds = applicableKinds(model, site);
  uint64_t total = 0;
  for (const auto kind : kinds)
    total += kInterpMutations[kind].weight;
  uint64_t pick = rng.below(total);
  for (const auto kind : kinds) {
    if (pick < kInterpMutations[kind].weight)
      return mutateSite(bytes, model, site, kind, rng, patches);
    pick -= kInterpMutations[kind].weight;
  }
  return false;
}

// ---------------------------------------------------------------------------
// The trace: which opcodes run, whether a mutated instruction runs, and, for a
// seed's own run, every instruction of its module that runs.
// ---------------------------------------------------------------------------

struct TraceSink {
  std::string moduleName;
  std::vector<std::pair<std::string, uint32_t>> targets;  // function name, pc
  bool reached = false;
  std::set<std::pair<std::string, uint32_t>>* collect = nullptr;
  std::array<uint64_t, 256> opcodes{};
  std::unordered_map<const void*, uint8_t> opcodeByName;
};

void onTraceStep(void* userdata, const rill_trace_step* step) {
  auto& sink = *static_cast<TraceSink*>(userdata);
  auto found = sink.opcodeByName.find(step->opcode_name);
  if (found == sink.opcodeByName.end()) {
    uint8_t index = 255;
    for (std::size_t op = 0; op < vm::opCount(); ++op) {
      if (std::strcmp(vm::kOpInfo[op].name, step->opcode_name) == 0)
        index = static_cast<uint8_t>(op);
    }
    found = sink.opcodeByName.emplace(step->opcode_name, index).first;
  }
  ++sink.opcodes[found->second];
  if ((sink.reached || sink.targets.empty()) && !sink.collect)
    return;
  if (sink.moduleName != step->module_name)
    return;
  if (sink.collect)
    sink.collect->emplace(step->function_name, step->pc);
  for (const auto& [name, pc] : sink.targets) {
    if (pc == step->pc && name == step->function_name)
      sink.reached = true;
  }
}

// ---------------------------------------------------------------------------
// Seeds.
// ---------------------------------------------------------------------------

struct Seed {
  std::string name;   // the file's stem, which is its module name for a library
  std::string label;  // for reports
  Bytes bytes;
  bool isLibrary = false;
  // Libraries this seed's own directory supplies, before the shared ones.
  std::map<std::string, std::size_t> ownLibraries;
  uint64_t weight = 1;
};

bool readFile(const std::filesystem::path& path, Bytes& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return false;
  out.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  return !input.bad();
}

std::vector<std::filesystem::path> moduleFiles(const std::filesystem::path& directory) {
  std::vector<std::filesystem::path> files;
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
    if (it->is_regular_file(error) && it->path().extension() == ".rmod")
      files.push_back(it->path());
  }
  // Directory order is the file system's; the run must not depend on it.
  std::sort(files.begin(), files.end());
  return files;
}

// ---------------------------------------------------------------------------
// One mutant through a machine.
// ---------------------------------------------------------------------------

enum class Outcome : uint8_t {
  RefusedAtLoad,
  RefusedMissingModule,
  RefusedAtLink,
  NoEntry,
  Returned,
  Trapped,
  BudgetSpent,
  Parked,
  VerifiedOnly,  // the interpreter mutator's check before a case: verified, not run
  Finding,
  Count
};

constexpr const char* kOutcomeNames[] = {"refused-at-load", "refused-missing-module", "refused-at-link-or-verify",
                                         "no-entry", "ran-and-returned", "ran-and-trapped", "budget-spent",
                                         "parked", "verified-only", "finding"};

struct RunResult {
  Outcome outcome = Outcome::Finding;
  std::string detail;      // the diagnostic or the trap name
  std::string finding;     // why it is a finding, when it is one
  uint64_t instructions = 0;
};

struct RunOptions {
  uint64_t instructionBudget = 20000;
  bool verbose = false;
  bool verifyOnly = false;      // stop once the program is verified
  TraceSink* trace = nullptr;   // observe the root isolate's instructions
};

std::string textOf(const std::function<rill_status(char*, size_t, size_t*)>& read) {
  size_t length = 0;
  if (read(nullptr, 0, &length) != RILL_E_BUFFER_TOO_SMALL && length == 0)
    return {};
  std::string text(length, '\0');
  if (read(text.data(), text.size() + 1, &length) != RILL_OK)
    return {};
  text.resize(length);
  return text;
}

// A refusal's diagnostic that gives no reason: nothing at all, or only what
// the callers put before the loader's own text. The text may end with a name
// taken from the module (a mutant's names end with anything), so only the
// known prefixes are stripped, and only an empty remainder counts.
bool refusalSaysNothing(std::string_view text) {
  const auto strip = [&](std::string_view prefix) {
    if (text.substr(0, prefix.size()) != prefix)
      return false;
    text.remove_prefix(prefix.size());
    return true;
  };
  // "Failed to deserialize module <n>: " and "Verification failed for module
  // <n>, function <m> (<name>): " carry a number or a name before the colon.
  const auto stripThrough = [&](std::string_view prefix) {
    if (text.substr(0, prefix.size()) != prefix)
      return false;
    const auto colon = text.rfind(": ");
    if (colon == std::string_view::npos || colon + 2 != text.size())
      return false;
    text = {};
    return true;
  };
  while (strip("invalid module: ") || strip("Module linking failed: ") || strip("vm.load: ")) {
  }
  if (text.empty())
    return true;
  if (text.find(": ") == text.rfind(": ") &&
      (stripThrough("Failed to deserialize module ") || stripThrough("Verification failed for module ")))
    return true;
  return false;
}

// A console that accepts everything and prints nothing, so a mutant that
// still writes runs on instead of trapping at its first line.
void sinkRequest(void*, rill_request* request, const rill_request_info*) {
  rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, nullptr, 0);
}

// Every isolate a mutant spawns is advanced by the drive, on this thread:
// the run stays one thread and one order.
uint32_t deferContext(void*, uint32_t, void (*)(void*), void*) { return RILL_CONTEXT_DEFERRED; }
void reclaimContext(void*, uint32_t) {}

struct Libraries {
  const std::vector<Seed>* seeds = nullptr;
  std::map<std::string, std::size_t> shared;

  const Bytes* find(const Seed& seed, const std::string& name) const {
    if (const auto own = seed.ownLibraries.find(name); own != seed.ownLibraries.end())
      return &(*seeds)[own->second].bytes;
    if (const auto found = shared.find(name); found != shared.end())
      return &(*seeds)[found->second].bytes;
    return nullptr;
  }
};

struct MachineOwner {
  rill_machine* machine = nullptr;
  ~MachineOwner() { rill_machine_destroy(machine); }
};

// `entry` is the first module loaded. When `replacedName` is set, the module
// of that name is loaded from `replacement` instead of from the libraries: a
// mutated dependency under an untouched entry module.
RunResult runModule(const Bytes& entry, const Seed& seed, const Libraries& libraries,
                    const std::string* replacedName, const Bytes* replacement, const RunOptions& options,
                    std::vector<std::string>* loadedNames = nullptr, uint64_t* loadedBytes = nullptr) {
  RunResult result;
  const auto finding = [&](std::string why) {
    result.outcome = Outcome::Finding;
    result.finding = std::move(why);
    return result;
  };
  MachineOwner owner;
  if (rill_machine_create(nullptr, &owner.machine) != RILL_OK)
    return finding("rill_machine_create failed");
  auto* machine = owner.machine;
  const auto diagnostic = [&] {
    return textOf([&](char* buf, size_t cap, size_t* len) { return rill_machine_diagnostic(machine, buf, cap, len); });
  };
  const auto refused = [&](Outcome outcome, const char* verb) {
    result.outcome = outcome;
    result.detail = diagnostic();
    // "invalid module: " with nothing after it is a refusal that does not say why.
    if (refusalSaysNothing(result.detail))
      return finding(std::string(verb) + " refused the module without saying why: \"" + result.detail + "\"");
    return result;
  };

  auto status = rill_machine_load_module(machine, entry.data(), entry.size());
  if (status == RILL_E_MODULE)
    return refused(Outcome::RefusedAtLoad, "rill_machine_load_module");
  if (status != RILL_OK)
    return finding("rill_machine_load_module returned status " + std::to_string(status));

  for (int loaded = 0;; ++loaded) {
    size_t referrer = 0;
    const auto name = textOf([&](char* buf, size_t cap, size_t* len) {
      return rill_machine_unresolved_module(machine, &referrer, buf, cap, len);
    });
    if (name.empty())
      break;
    const Bytes* bytes = replacedName && name == *replacedName ? replacement : libraries.find(seed, name);
    if (!bytes || loaded >= 16) {
      result.outcome = Outcome::RefusedMissingModule;
      result.detail = "a referenced module is not among the libraries";
      return result;
    }
    status = rill_machine_load_module(machine, bytes->data(), bytes->size());
    if (status == RILL_E_MODULE)
      return refused(Outcome::RefusedAtLoad, "rill_machine_load_module");
    if (status != RILL_OK)
      return finding("rill_machine_load_module returned status " + std::to_string(status));
    if (loadedNames)
      loadedNames->push_back(name);
    if (loadedBytes)
      *loadedBytes += bytes->size();
  }

  status = rill_machine_select_entry(machine, nullptr);
  if (status == RILL_E_MODULE)
    return refused(Outcome::RefusedAtLink, "rill_machine_select_entry");
  if (status == RILL_E_NOT_FOUND) {
    // Linked and verified, but nothing to run: a library, or a mutant whose
    // `main` is gone.
    return refused(Outcome::NoEntry, "rill_machine_select_entry");
  }
  if (status != RILL_OK)
    return finding("rill_machine_select_entry returned status " + std::to_string(status));
  if (options.verifyOnly) {
    result.outcome = Outcome::VerifiedOnly;
    return result;
  }

  // The verified program describes itself: names, spans and disassembly are
  // read from what the loader accepted.
  size_t moduleCount = 0;
  if (rill_module_count(machine, &moduleCount) != RILL_OK)
    return finding("rill_module_count failed on a verified program");
  for (uint32_t module = 0; module < moduleCount && module < 4; ++module) {
    size_t functionCount = 0;
    if (rill_function_count(machine, module, &functionCount) != RILL_OK)
      return finding("rill_function_count failed on a verified program");
    textOf([&](char* buf, size_t cap, size_t* len) { return rill_module_name(machine, module, buf, cap, len); });
    // The entry module's functions all; a library's first few.
    const size_t limit = module == 0 ? std::min<size_t>(functionCount, 64) : std::min<size_t>(functionCount, 4);
    for (uint32_t function = 0; function < limit; ++function) {
      textOf([&](char* buf, size_t cap, size_t* len) { return rill_function_name(machine, module, function, buf, cap, len); });
      const auto text = textOf([&](char* buf, size_t cap, size_t* len) {
        return rill_function_disassembly(machine, module, function, buf, cap, len);
      });
      (void)text;
      size_t spans = 0;
      if (rill_function_span_count(machine, module, function, &spans) != RILL_OK)
        return finding("rill_function_span_count failed on a verified program");
      for (size_t span = 0; span < spans && span < 8; ++span) {
        rill_debug_span record{};
        record.struct_size = sizeof(record);
        if (rill_function_span(machine, module, function, span, &record) != RILL_OK)
          return finding("rill_function_span failed on a verified program");
        textOf([&](char* buf, size_t cap, size_t* len) {
          return rill_module_source_path(machine, module, record.source_id, buf, cap, len);
        });
      }
    }
  }

  rill_service_vtable console{};
  console.struct_size = sizeof(console);
  console.on_request = sinkRequest;
  rill_context_vtable contexts{};
  contexts.struct_size = sizeof(contexts);
  contexts.start = deferContext;
  contexts.reclaim = reclaimContext;
  rill_budget budget{};
  budget.struct_size = sizeof(budget);
  budget.isolates = 4;
  budget.fibers = 64;
  budget.queue_capacity = 256;
  budget.inflight_requests = 16;
  budget.max_call_depth = 256;
  budget.max_heap_bytes = 16u << 20;
  budget.max_single_allocation_bytes = 4u << 20;
  budget.max_live_allocations = 100000;
  budget.max_native_calls = 1000;
  if (rill_service_register(machine, RILL_SERVICE_CONSOLE, &console, nullptr) != RILL_OK ||
      rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_READ | RILL_RIGHT_WRITE) != RILL_OK ||
      rill_grant_root(machine, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE) != RILL_OK ||
      rill_machine_set_contexts(machine, &contexts, nullptr) != RILL_OK ||
      rill_machine_set_budget(machine, &budget) != RILL_OK) {
    return finding("the host could not prepare a verified program to run");
  }

  if (options.trace && rill_machine_set_trace(machine, onTraceStep, options.trace) != RILL_OK)
    return finding("rill_machine_set_trace refused a machine before its run");
  status = rill_machine_begin(machine);
  if (status != RILL_OK)
    return finding("rill_machine_begin returned status " + std::to_string(status));
  constexpr uint64_t slice = 4096;
  for (;;) {
    rill_drive_result drive{};
    drive.struct_size = sizeof(drive);
    const auto left = options.instructionBudget - result.instructions;
    status = rill_machine_step(machine, std::min(slice, left), &drive);
    if (status != RILL_OK)
      return finding("rill_machine_step returned status " + std::to_string(status));
    result.instructions += drive.steps_used;
    if (drive.state == RILL_DRIVE_EXITED)
      break;
    if (drive.state == RILL_DRIVE_IDLE || drive.state == RILL_DRIVE_BLOCKED) {
      // Waiting on time or on the host: nothing more to learn here.
      result.outcome = Outcome::Parked;
      rill_machine_request_shutdown(machine);
      return result;
    }
    if (result.instructions >= options.instructionBudget) {
      result.outcome = Outcome::BudgetSpent;
      rill_machine_request_shutdown(machine);
      return result;
    }
  }
  rill_exit_record exitRecord{};
  exitRecord.struct_size = sizeof(exitRecord);
  if (rill_machine_exit(machine, &exitRecord) != RILL_OK)
    return finding("rill_machine_exit failed after the drive reported an exit");
  if (exitRecord.status == RILL_EXIT_RETURNED) {
    result.outcome = Outcome::Returned;
    return result;
  }
  if (exitRecord.status != RILL_EXIT_TRAPPED) {
    result.outcome = Outcome::Parked;
    return result;
  }
  // A trap is a pass, and its report is read as a host would read it.
  result.outcome = Outcome::Trapped;
  result.detail = textOf([&](char* buf, size_t cap, size_t* len) { return rill_exit_trap_name(machine, buf, cap, len); });
  textOf([&](char* buf, size_t cap, size_t* len) { return rill_exit_message(machine, buf, cap, len); });
  textOf([&](char* buf, size_t cap, size_t* len) { return rill_exit_report(machine, buf, cap, len); });
  for (size_t index = 0; index < exitRecord.frame_count && index < 16; ++index) {
    rill_frame frame{};
    frame.struct_size = sizeof(frame);
    if (rill_exit_frame(machine, index, &frame) != RILL_OK)
      return finding("rill_exit_frame failed inside the reported frame count");
    textOf([&](char* buf, size_t cap, size_t* len) { return rill_exit_frame_function(machine, index, buf, cap, len); });
  }
  if (result.detail.empty())
    return finding("a trap has no name");
  return result;
}

// ---------------------------------------------------------------------------
// What a crash, a sanitizer report or a hang leaves behind: the iteration, so
// that --replay reproduces it, and the mutant itself.
// ---------------------------------------------------------------------------

struct CrashState {
  char line[512] = {0};
  char path[512] = {0};
  const uint8_t* bytes = nullptr;
  std::size_t size = 0;
};
CrashState g_crash;
std::atomic<bool> g_reported{false};

void reportDeath(const char* what) {
  if (g_reported.exchange(true))
    return;
  std::fprintf(stderr, "\nloader-fuzz: %s %s\n", what, g_crash.line);
  if (g_crash.path[0] != 0 && g_crash.bytes != nullptr) {
    if (std::FILE* file = std::fopen(g_crash.path, "wb")) {
      std::fwrite(g_crash.bytes, 1, g_crash.size, file);
      std::fclose(file);
      std::fprintf(stderr, "loader-fuzz: the mutant is in %s\n", g_crash.path);
    }
  }
  std::fflush(stderr);
}

void onSignal(int number) {
  reportDeath("FAILED (signal)");
  std::signal(number, SIG_DFL);
  std::raise(number);
}

[[maybe_unused]] void onSanitizerDeath() { reportDeath("FAILED (sanitizer report above)"); }

}  // namespace

#if defined(__SANITIZE_ADDRESS__) && defined(__GNUC__)
// UndefinedBehaviorSanitizer's runtime keeps its own death callbacks, so the
// one set above does not reach a report of undefined behaviour; it calls this
// hook for every report instead. With halt_on_error the report ends the run,
// so it is reported like a crash.
extern "C" void __ubsan_on_report(void) { reportDeath("FAILED (sanitizer report above)"); }
#endif

namespace {

// ---------------------------------------------------------------------------
// The run.
// ---------------------------------------------------------------------------

struct Options {
  std::vector<std::filesystem::path> seedDirectories;
  std::vector<std::filesystem::path> libraryDirectories;
  uint64_t seed = 1;
  uint64_t iterations = 1000;
  uint64_t first = 0;
  uint64_t instructionBudget = 20000;
  uint64_t timeoutSeconds = 60;
  uint64_t allocationLimitBytes = 1024ull << 20;
  uint64_t maxSeedBytes = 0;  // 0: no limit
  std::optional<uint64_t> replay;
  std::filesystem::path output = ".";
  std::filesystem::path dump;
  std::filesystem::path run;
  std::string reportTrap;
  uint64_t progress = 0;  // print a line every this many cases; 0: none
  uint64_t sweepBytes = 0;  // sweep seeds of at most this many bytes; 0: none
  bool allowStaleSeeds = false;
  bool quiet = false;
  Mutator mutator = Mutator::Loader;
  uint64_t timeLimitSeconds = 0;  // 0: run every iteration asked for
  uint64_t verifyAttempts = 4;    // the interpreter mutator's tries for a mutant that verifies
  std::set<std::size_t> drop;     // with --replay: mutations or patches left out
  std::filesystem::path campaignDirectory;  // supervise children there for --time-limit
  // --self-test-fault <iteration>:<kind>: that iteration's case faults on
  // purpose (signal, asan, ubsan or hang), so that the tool's and a campaign's
  // handling of each kind of finding can be tested without a defect in the VM.
  std::optional<uint64_t> faultIteration;
  std::string faultKind;
};

// A deliberate fault of the named kind (--self-test-fault).
[[maybe_unused]] void selfTestFault(const std::string& kind, uint64_t timeoutSeconds) {
  if (kind == "signal") {
    std::raise(SIGSEGV);
  } else if (kind == "asan") {
    std::vector<char> bytes(8);
    volatile char* data = bytes.data();
    data[bytes.size() + 8] = 1;  // heap-buffer-overflow
  } else if (kind == "ubsan") {
    volatile int value = 0x7FFFFFFF;
    value = value + 1;  // signed overflow
  } else if (kind == "hang") {
    std::this_thread::sleep_for(std::chrono::seconds(timeoutSeconds + 5));
  }
}

void usage() {
  std::fputs(
      "usage: rill_vm_loader_fuzz --seeds <directory> [options]\n"
      "  --seeds <directory>         entry modules (*.rmod); repeatable. Their references are found by\n"
      "                              file name in <directory>/lib, in <seed>.refs beside a seed, or in --lib\n"
      "  --lib <directory>           libraries (*.rmod, named after their module); repeatable\n"
      "  --seed <n>                  the generator's seed (default 1)\n"
      "  --iterations <n>            mutants to run (default 1000)\n"
      "  --first <n>                 the first iteration (default 0)\n"
      "  --budget <n>                instructions a verified mutant may run (default 20000)\n"
      "  --timeout <seconds>         one mutant taking longer is a hang (default 60)\n"
      "  --allocation-limit-mb <n>   live C++ bytes one mutant may reach (default 1024)\n"
      "  --max-seed-bytes <n>        leave out seeds larger than this, their libraries included\n"
      "  --allow-stale-seeds         leave out seeds this VM refuses instead of failing\n"
      "  --output <directory>        where a failing mutant is written (default .)\n"
      "  --sweep <bytes>             first, for every seed of at most this size: each byte set to each of a\n"
      "                              few values, and the module cut at every length (default 0: no sweep)\n"
      "  --replay <n>                run iteration n alone, verbosely\n"
      "  --run <file.rmod>           judge one module from a file, such as a failure's mutant\n"
      "  --report-trap <name>        print each case whose verified mutant trapped with this trap\n"
      "  --progress <n>              print a line every n cases\n"
      "  --dump <file>               with --replay: write the mutant\n"
      "  --quiet                     print only the summary\n"
      "  --mutator <loader|interp>   loader (default): bytes of any section, mostly refused by the reader;\n"
      "                              interp: code only, in place, by the seed's frame tables and the\n"
      "                              instructions its own run executes, so that most mutants verify and run\n"
      "  --time-limit <seconds>      start no iteration after this long (the summary names the last one)\n"
      "  --verify-attempts <n>       interp: mutants made until one verifies, the last judged anyway (default 4)\n"
      "  --drop <i,j,...>            with --replay: leave out these mutations (loader) or patches (interp),\n"
      "                              counted from 0, to minimise a finding\n"
      "  --self-test-fault <i>:<kind> iteration i faults on purpose: signal, asan, ubsan or hang (a test of\n"
      "                              the tool's own handling of findings)\n"
      "  --campaign-dir <directory>  supervise: run this tool in child processes for --time-limit seconds,\n"
      "                              from --first on, restarting after a crash or a hang; minimise each\n"
      "                              finding into <directory> with its replay command; print one summary line\n",
      stderr);
}

bool parseNumber(const char* text, uint64_t& out) {
  char* end = nullptr;
  out = std::strtoull(text, &end, 10);
  return end != text && *end == 0;
}

bool parseOptions(int argc, char** argv, Options& options) {
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    const auto value = [&]() -> const char* { return index + 1 < argc ? argv[++index] : nullptr; };
    uint64_t number = 0;
    const auto numeric = [&](uint64_t& target) {
      const char* text = value();
      if (!text || !parseNumber(text, number))
        return false;
      target = number;
      return true;
    };
    if (argument == "--seeds") {
      const char* text = value();
      if (!text) return false;
      options.seedDirectories.emplace_back(text);
    } else if (argument == "--lib") {
      const char* text = value();
      if (!text) return false;
      options.libraryDirectories.emplace_back(text);
    } else if (argument == "--seed") {
      if (!numeric(options.seed)) return false;
    } else if (argument == "--iterations") {
      if (!numeric(options.iterations)) return false;
    } else if (argument == "--first") {
      if (!numeric(options.first)) return false;
    } else if (argument == "--budget") {
      if (!numeric(options.instructionBudget)) return false;
    } else if (argument == "--timeout") {
      if (!numeric(options.timeoutSeconds)) return false;
    } else if (argument == "--allocation-limit-mb") {
      if (!numeric(number)) return false;
      options.allocationLimitBytes = number << 20;
    } else if (argument == "--max-seed-bytes") {
      if (!numeric(options.maxSeedBytes)) return false;
    } else if (argument == "--replay") {
      if (!numeric(number)) return false;
      options.replay = number;
    } else if (argument == "--output") {
      const char* text = value();
      if (!text) return false;
      options.output = text;
    } else if (argument == "--run") {
      const char* text = value();
      if (!text) return false;
      options.run = text;
    } else if (argument == "--progress") {
      if (!numeric(options.progress)) return false;
    } else if (argument == "--report-trap") {
      const char* text = value();
      if (!text) return false;
      options.reportTrap = text;
    } else if (argument == "--sweep") {
      if (!numeric(options.sweepBytes)) return false;
    } else if (argument == "--dump") {
      const char* text = value();
      if (!text) return false;
      options.dump = text;
    } else if (argument == "--allow-stale-seeds") {
      options.allowStaleSeeds = true;
    } else if (argument == "--quiet") {
      options.quiet = true;
    } else if (argument == "--mutator") {
      const char* text = value();
      if (!text) return false;
      if (std::string_view(text) == "loader")
        options.mutator = Mutator::Loader;
      else if (std::string_view(text) == "interp")
        options.mutator = Mutator::Interp;
      else
        return false;
    } else if (argument == "--self-test-fault") {
      const char* text = value();
      if (!text) return false;
      const std::string_view spec = text;
      const auto colon = spec.find(':');
      if (colon == std::string_view::npos || !parseNumber(std::string(spec.substr(0, colon)).c_str(), number))
        return false;
      options.faultIteration = number;
      options.faultKind = std::string(spec.substr(colon + 1));
    } else if (argument == "--campaign-dir") {
      const char* text = value();
      if (!text) return false;
      options.campaignDirectory = text;
    } else if (argument == "--time-limit") {
      if (!numeric(options.timeLimitSeconds)) return false;
    } else if (argument == "--verify-attempts") {
      if (!numeric(options.verifyAttempts) || options.verifyAttempts == 0) return false;
    } else if (argument == "--drop") {
      const char* text = value();
      if (!text) return false;
      std::string_view list = text;
      while (!list.empty()) {
        const auto comma = list.find(',');
        const std::string item(list.substr(0, comma));
        if (!parseNumber(item.c_str(), number)) return false;
        options.drop.insert(static_cast<std::size_t>(number));
        list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
      }
    } else {
      return false;
    }
  }
  return !options.seedDirectories.empty();
}

uint64_t fnv1a(uint64_t hash, std::string_view text) {
  for (const unsigned char byte : text) {
    hash ^= byte;
    hash *= 0x100000001B3ull;
  }
  return hash;
}

struct Mutant {
  std::size_t seedIndex = 0;
  bool asDependency = false;
  std::string dependencyName;
  Bytes bytes;
  std::vector<std::size_t> mutations;  // indices into kMutations, or kInterpMutations
  std::vector<Patch> patches;          // the interpreter mutator's, one per mutation
  uint64_t attempts = 0;               // the interpreter mutator's mutants made for this one
};

std::string mutationNames(const Mutant& mutant, Mutator mutator) {
  std::string names;
  for (const auto mutation : mutant.mutations) {
    if (!names.empty())
      names += ',';
    names += mutator == Mutator::Loader ? kMutations[mutation].name : kInterpMutations[mutation].name;
  }
  return names;
}

// ---------------------------------------------------------------------------
// The campaign (--campaign-dir): a supervisor that runs this tool in child
// processes until --time-limit is spent. A crash, a sanitizer report or a hang
// ends a child; the supervisor records it, minimises it and starts the next
// child at the iteration after it. Each finding is saved with the command that
// replays it. The children's command lines are built here, so a replay names
// the same options the campaign ran with.
// ---------------------------------------------------------------------------

std::string quoted(const std::string& text) { return "\"" + text + "\""; }

std::string readText(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::vector<std::string> linesOf(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string::npos)
      end = text.size();
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return lines;
}

// The value of `key=` in a line, up to the next space.
std::optional<std::string> fieldOf(const std::string& line, const std::string& key) {
  const auto pattern = " " + key + "=";
  auto at = line.find(pattern);
  if (at == std::string::npos) {
    if (line.rfind(key + "=", 0) != 0)
      return std::nullopt;
    at = 0;
  } else {
    at += 1;
  }
  at += key.size() + 1;
  const auto end = line.find(' ', at);
  return line.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

uint64_t numberOf(const std::optional<std::string>& text) {
  uint64_t value = 0;
  if (text)
    parseNumber(text->c_str(), value);
  return value;
}

std::filesystem::path selfPath(const char* argv0) {
  std::error_code error;
#if defined(__linux__)
  if (auto path = std::filesystem::canonical("/proc/self/exe", error); !error)
    return path;
#endif
  return std::filesystem::absolute(argv0, error);
}

// The child's options, from this run's: everything that decides what a mutant
// is and how it is judged.
std::string childArguments(const Options& options) {
  std::string arguments = options.mutator == Mutator::Interp ? " --mutator interp" : " --mutator loader";
  for (const auto& directory : options.seedDirectories)
    arguments += " --seeds " + quoted(directory.string());
  for (const auto& directory : options.libraryDirectories)
    arguments += " --lib " + quoted(directory.string());
  arguments += " --seed " + std::to_string(options.seed);
  arguments += " --budget " + std::to_string(options.instructionBudget);
  arguments += " --timeout " + std::to_string(options.timeoutSeconds);
  arguments += " --allocation-limit-mb " + std::to_string(options.allocationLimitBytes >> 20);
  arguments += " --verify-attempts " + std::to_string(options.verifyAttempts);
  if (options.maxSeedBytes != 0)
    arguments += " --max-seed-bytes " + std::to_string(options.maxSeedBytes);
  if (options.allowStaleSeeds)
    arguments += " --allow-stale-seeds";
  if (options.faultIteration)
    arguments += " --self-test-fault " + std::to_string(*options.faultIteration) + ":" + options.faultKind;
  return arguments;
}

// What a child's log says about how it ended.
struct ChildEnd {
  bool summary = false;  // it finished and printed its summary
  std::string summaryLine;
  std::string opcodeMask;
  std::vector<std::pair<uint64_t, std::string>> inProcess;  // iteration, finding text
  std::map<uint64_t, std::string> inProcessMutations;        // iteration, its mutations=...
  std::optional<uint64_t> crashIteration;
  bool crashBeforeCase = false;  // in the interpreter mutator's check before a case
  std::string crash;             // the FAILED line and the first sanitizer line
  std::string mutations;         // the crashed case's mutations=...
  bool leakAtExit = false;       // LeakSanitizer's report when a finished child exits
};

ChildEnd readChild(const std::string& log) {
  ChildEnd end;
  std::string sanitizer;
  for (const auto& line : linesOf(log)) {
    if (line.rfind("summary: ", 0) == 0) {
      end.summary = true;
      end.summaryLine = line;
    } else if (line.rfind("opcode-mask=", 0) == 0) {
      end.opcodeMask = line.substr(12);
    } else if (line.rfind("FINDING x", 0) == 0) {
      // "FINDING x<n>, first at [mutator=interp ]iteration=<i>: <text>"
      const auto iteration = fieldOf(line, "iteration");
      const auto colon = line.find(": ", line.find("first at"));
      if (iteration && colon != std::string::npos)
        end.inProcess.emplace_back(numberOf(std::optional<std::string>(iteration->substr(0, iteration->find(':')))),
                                   line.substr(colon + 2));
    } else if (line.rfind("loader-fuzz: FINDING seed=", 0) == 0) {
      // "loader-fuzz: FINDING seed=<s> [mutator=interp ]iteration=<i> ... mutations=<m>: <text>"
      const auto iteration = fieldOf(line, "iteration");
      auto mutations = fieldOf(line, "mutations");
      if (iteration && mutations) {
        if (!mutations->empty() && mutations->back() == ':')
          mutations->pop_back();
        end.inProcessMutations[numberOf(iteration)] = *mutations;
      }
    } else if (line.find("loader-fuzz: FAILED (") != std::string::npos && !end.crashIteration) {
      if (const auto iteration = fieldOf(line, "iteration"))
        end.crashIteration = numberOf(iteration);
      end.crashBeforeCase = line.find(" attempt=") != std::string::npos;
      end.crash = line.substr(line.find("FAILED ("));
      if (const auto mutations = fieldOf(line, "mutations"))
        end.mutations = *mutations;
    } else if (sanitizer.empty() && (line.find("ERROR: AddressSanitizer") != std::string::npos ||
                                     line.find("ERROR: LeakSanitizer") != std::string::npos ||
                                     line.find("runtime error:") != std::string::npos)) {
      sanitizer = line;
    }
  }
  if (end.summary && end.crash.empty() && sanitizer.find("LeakSanitizer") != std::string::npos) {
    end.leakAtExit = true;
    return end;
  }
  if (!sanitizer.empty())
    end.crash += " | " + sanitizer;
  return end;
}

// The kind of failure, for telling whether a smaller mutant still fails the
// same way: the FAILED reason and the sanitizer's own words, without addresses.
std::string signatureOf(const ChildEnd& end) {
  if (!end.crash.empty()) {
    std::string signature = end.crash.substr(0, end.crash.find(')') + 1);
    const auto bar = end.crash.find(" | ");
    if (bar != std::string::npos) {
      const auto& rest = end.crash.substr(bar + 3);
      for (const char* marker : {"AddressSanitizer: ", "LeakSanitizer: ", "runtime error: "}) {
        if (const auto at = rest.find(marker); at != std::string::npos) {
          const auto from = at + std::strlen(marker);
          signature += " " + rest.substr(from, rest.find(' ', from) - from);
        }
      }
    }
    return signature;
  }
  if (!end.inProcess.empty())
    return end.inProcess.front().second;
  return {};
}

int runChild(const std::filesystem::path& self, const std::string& arguments, const std::filesystem::path& log) {
  const auto command = quoted(self.string()) + arguments + " > " + quoted(log.string()) + " 2>&1";
  return std::system(command.c_str());
}

struct Campaign {
  uint64_t cases = 0, verified = 0, ran = 0, executed = 0, segments = 0;
  std::array<bool, 256> opcodes{};
  std::vector<std::string> findings;  // one line each
  std::string error;
};

// Replays a failing iteration with some of its mutations left out; keeps each
// one whose absence still fails the same way. Writes the result and its replay
// command into `where`.
void minimise(const std::filesystem::path& self, const Options& options, uint64_t iteration, const std::string& mutations,
              const std::string& signature, const std::filesystem::path& where, std::string& summary) {
  std::filesystem::create_directories(where);
  const auto base = childArguments(options) + " --output " + quoted((where / "scratch").string()) + " --replay " +
                    std::to_string(iteration);
  std::filesystem::create_directories(where / "scratch");
  std::size_t count = mutations.empty() ? 0 : 1 + static_cast<std::size_t>(std::count(mutations.begin(), mutations.end(), ','));
  std::set<std::size_t> dropped;
  const auto dropArgument = [](const std::set<std::size_t>& drop) {
    std::string text;
    for (const auto index : drop)
      text += (text.empty() ? "" : ",") + std::to_string(index);
    return text.empty() ? std::string() : " --drop " + text;
  };
  const auto failsTheSameWay = [&](const std::set<std::size_t>& drop, const std::filesystem::path& log) {
    runChild(self, base + dropArgument(drop), log);
    const auto end = readChild(readText(log));
    return !end.summary || !end.inProcess.empty() ? signatureOf(end) == signature : false;
  };
  const bool reproduced = failsTheSameWay(dropped, where / "replay.log");
  if (reproduced) {
    for (std::size_t index = 0; index < count && count > 1; ++index) {
      if (dropped.size() + 1 == count)
        break;
      auto trial = dropped;
      trial.insert(index);
      if (failsTheSameWay(trial, where / "trial.log"))
        dropped = trial;
    }
    std::filesystem::remove(where / "trial.log");
    // The minimised mutant as a file, and its verbose replay.
    runChild(self, base + dropArgument(dropped) + " --dump " + quoted((where / "mutant.rmod").string()), where / "minimised.log");
  }
  std::ofstream replay(where / "replay.txt");
  replay << "# " << signature << "\n";
  replay << "# reproduced alone: " << (reproduced ? "yes" : "no") << "; mutations " << count << ", left out by minimising "
         << dropped.size() << "\n";
  replay << "# from the repository root, with the sanitizer build the campaign ran:\n";
  replay << "rl run vm.fuzz -- --preset linux-gcc-asan --config release --no-build"
         << (options.mutator == Mutator::Interp ? " --mutator interp" : "") << " --seed " << options.seed
         << " --budget " << options.instructionBudget << " --replay " << iteration << dropArgument(dropped);
  for (const auto& directory : options.seedDirectories)
    replay << " --seeds " << quoted(directory.string());
  replay << "\n# or the binary itself:\n" << quoted(self.string()) << base << dropArgument(dropped) << "\n";
  summary = std::string(!reproduced ? "not reproduced alone"
                        : count == 0 ? "reproduced alone, no mutations to leave out"
                                     : "minimised to " + std::to_string(count - dropped.size()) + " of " +
                                           std::to_string(count) + " mutations") +
            ", " + where.string();
}

int runCampaign(const Options& options, const char* argv0) {
  const auto self = selfPath(argv0);
  const auto directory = options.campaignDirectory;
  std::filesystem::create_directories(directory);
  const std::string name = options.mutator == Mutator::Interp ? "interp" : "loader";
  const auto started = std::chrono::steady_clock::now();
  const auto elapsed = [&] {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count());
  };
  Campaign campaign;
  uint64_t first = options.first;
  std::set<std::string> signatures;
  std::size_t minimised = 0;
  // Each new kind of failure, up to ten, is replayed alone, minimised and
  // saved; one in the check before a case has no mutations to leave out.
  const auto record = [&](uint64_t iteration, const std::string& mutations, const std::string& signature,
                          const std::string& what, bool canMinimise) {
    std::string where = "the same failure is saved already";
    if (signatures.insert(signature).second && minimised < 10) {
      const auto findingDirectory = directory / (name + "-finding-" + std::to_string(++minimised));
      minimise(self, options, iteration, canMinimise ? mutations : std::string(), signature, findingDirectory, where);
    }
    campaign.findings.push_back(name + " iteration " + std::to_string(iteration) + ": " + what + " (" + where + ")");
    std::fprintf(stderr, "fuzz-campaign: FINDING %s\n", campaign.findings.back().c_str());
  };
  while (elapsed() + 5 < options.timeLimitSeconds) {
    const auto log = directory / (name + "-segment-" + std::to_string(++campaign.segments) + ".log");
    const auto arguments = childArguments(options) + " --quiet --output " + quoted((directory / (name + "-crashes")).string()) +
                           " --first " + std::to_string(first) + " --iterations 1000000000000 --time-limit " +
                           std::to_string(options.timeLimitSeconds - elapsed());
    std::filesystem::create_directories(directory / (name + "-crashes"));
    std::fprintf(stderr, "fuzz-campaign: %s segment %llu from iteration %llu\n", name.c_str(),
                 static_cast<unsigned long long>(campaign.segments), static_cast<unsigned long long>(first));
    runChild(self, arguments, log);
    const auto end = readChild(readText(log));
    for (const auto& [iteration, text] : end.inProcess) {
      const auto mutations = end.inProcessMutations.find(iteration);
      record(iteration, mutations == end.inProcessMutations.end() ? std::string() : mutations->second, text, text, true);
    }
    if (end.leakAtExit) {
      campaign.findings.push_back(name + ": LeakSanitizer reported a leak when a child exited; see " + log.string());
      std::fprintf(stderr, "fuzz-campaign: FINDING %s\n", campaign.findings.back().c_str());
    }
    if (end.summary) {
      campaign.cases += numberOf(fieldOf(end.summaryLine, "cases"));
      campaign.verified += numberOf(fieldOf(end.summaryLine, "verified"));
      campaign.ran += numberOf(fieldOf(end.summaryLine, "ran"));
      campaign.executed += numberOf(fieldOf(end.summaryLine, "executed-mutation"));
      for (std::size_t op = 0; op < end.opcodeMask.size() && op < campaign.opcodes.size(); ++op)
        campaign.opcodes[op] = campaign.opcodes[op] || end.opcodeMask[op] == '1';
      break;
    }
    if (!end.crashIteration) {
      campaign.error = "a child ended without a summary or a reported failure; see " + log.string();
      break;
    }
    // Every iteration before the crash was a case: no sweep runs here.
    campaign.cases += *end.crashIteration - first + 1;
    record(*end.crashIteration, end.mutations, signatureOf(end), end.crash, !end.crashBeforeCase);
    first = *end.crashIteration + 1;
  }
  std::size_t opcodes = 0;
  for (const auto executed : campaign.opcodes)
    opcodes += executed ? 1 : 0;
  std::printf("fuzz-campaign: mutator=%s seed=%llu minutes=%llu cases=%llu verified=%llu ran=%llu",
              name.c_str(), static_cast<unsigned long long>(options.seed),
              static_cast<unsigned long long>(elapsed() / 60), static_cast<unsigned long long>(campaign.cases),
              static_cast<unsigned long long>(campaign.verified), static_cast<unsigned long long>(campaign.ran));
  if (options.mutator == Mutator::Interp)
    std::printf(" executed-mutation=%llu opcodes=%zu/%zu", static_cast<unsigned long long>(campaign.executed), opcodes,
                vm::opCount());
  std::printf(" segments=%llu findings=%zu%s%s\n", static_cast<unsigned long long>(campaign.segments),
              campaign.findings.size(), campaign.error.empty() ? "" : " ERROR: ", campaign.error.c_str());
  for (const auto& finding : campaign.findings)
    std::printf("  FINDING %s\n", finding.c_str());
  if (!campaign.error.empty())
    return 2;
  return campaign.findings.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  if (!parseOptions(argc, argv, options)) {
    usage();
    return 2;
  }
  if (!options.campaignDirectory.empty()) {
    if (options.timeLimitSeconds == 0) {
      std::fputs("loader-fuzz: --campaign-dir needs --time-limit\n", stderr);
      return 2;
    }
    return runCampaign(options, argv[0]);
  }

  // Seeds: every entry module, then every library, each once, in name order.
  std::vector<Seed> seeds;
  Libraries libraries;
  const auto addLibrary = [&](const std::filesystem::path& path, std::map<std::string, std::size_t>& into) {
    const auto name = path.stem().string();
    if (into.count(name) != 0)
      return true;
    Seed library;
    library.name = name;
    library.label = path.filename().string();
    library.isLibrary = true;
    if (!readFile(path, library.bytes))
      return false;
    // One copy of identical bytes serves every seed that brings it.
    for (std::size_t index = 0; index < seeds.size(); ++index) {
      if (seeds[index].isLibrary && seeds[index].name == name && seeds[index].bytes == library.bytes) {
        into[name] = index;
        return true;
      }
    }
    into[name] = seeds.size();
    seeds.push_back(std::move(library));
    return true;
  };
  for (const auto& directory : options.seedDirectories) {
    for (const auto& path : moduleFiles(directory / "lib")) {
      if (!addLibrary(path, libraries.shared)) {
        std::fprintf(stderr, "loader-fuzz: cannot read %s\n", path.string().c_str());
        return 2;
      }
    }
  }
  for (const auto& directory : options.libraryDirectories) {
    for (const auto& path : moduleFiles(directory)) {
      if (!addLibrary(path, libraries.shared)) {
        std::fprintf(stderr, "loader-fuzz: cannot read %s\n", path.string().c_str());
        return 2;
      }
    }
  }
  for (const auto& directory : options.seedDirectories) {
    for (const auto& path : moduleFiles(directory)) {
      Seed seed;
      seed.name = path.stem().string();
      seed.label = path.filename().string();
      if (!readFile(path, seed.bytes)) {
        std::fprintf(stderr, "loader-fuzz: cannot read %s\n", path.string().c_str());
        return 2;
      }
      auto references = path;
      references.replace_extension(".refs");
      std::map<std::string, std::size_t> own;
      for (const auto& library : moduleFiles(references)) {
        if (!addLibrary(library, own)) {
          std::fprintf(stderr, "loader-fuzz: cannot read %s\n", library.string().c_str());
          return 2;
        }
      }
      seed.ownLibraries = std::move(own);
      seeds.push_back(std::move(seed));
    }
  }
  libraries.seeds = &seeds;
  if (seeds.empty()) {
    std::fputs("loader-fuzz: no seed modules found\n", stderr);
    return 2;
  }

  // Every seed must be a module this VM accepts: a mutation of a module the
  // loader already refuses tests one check. A stale seed fails the run, so a
  // format change cannot quietly turn the fuzzer into a no-op.
  RunOptions runOptions;
  runOptions.instructionBudget = options.instructionBudget;
  // What each seed loads besides itself is noted on the way, for its weight
  // and for the mutated dependency role.
  std::vector<std::size_t> usable;
  std::vector<std::vector<std::string>> dependencies(seeds.size());
  std::vector<uint64_t> loadBytes(seeds.size(), 0);
  std::size_t stale = 0;
  // For the interpreter mutator, each entry seed's own run is traced: the
  // instructions of its module that execute are where its mutations go.
  const bool interp = options.mutator == Mutator::Interp;
  std::vector<std::set<std::pair<std::string, uint32_t>>> executedBySeed(seeds.size());
  std::vector<RunResult> seedRuns(seeds.size());
  std::vector<CodeModel> models(seeds.size());
  for (std::size_t index = 0; index < seeds.size(); ++index) {
    auto& seed = seeds[index];
    loadBytes[index] = seed.bytes.size();
    TraceSink sink;
    auto seedOptions = runOptions;
    if (interp && !seed.isLibrary) {
      // The module's name and its functions' names are the reader's, which
      // are the trace's.
      models[index] = buildCodeModel(seed.bytes);
      sink.moduleName = models[index].moduleName;
      sink.collect = &executedBySeed[index];
      seedOptions.trace = &sink;
    }
    const auto result = runModule(seed.bytes, seed, libraries, nullptr, nullptr, seedOptions, &dependencies[index],
                                  &loadBytes[index]);
    seedRuns[index] = result;
    const bool accepted = result.outcome != Outcome::RefusedAtLoad && result.outcome != Outcome::RefusedAtLink &&
                          result.outcome != Outcome::RefusedMissingModule && result.outcome != Outcome::Finding;
    if (!accepted) {
      ++stale;
      std::fprintf(stderr, "loader-fuzz: seed %s is not accepted by this VM (%s): %s%s\n", seed.label.c_str(),
                   kOutcomeNames[static_cast<std::size_t>(result.outcome)], result.detail.c_str(), result.finding.c_str());
      continue;
    }
    usable.push_back(index);
  }
  if (stale != 0 && !options.allowStaleSeeds) {
    std::fprintf(stderr,
                 "loader-fuzz: %zu stale seed(s). Regenerate them (rl run vm.fuzz-seeds; "
                 "engineering/vm-loader-hardening.html), or pass --allow-stale-seeds to leave them out.\n",
                 stale);
    return 2;
  }

  std::vector<std::size_t> pool;
  uint64_t totalWeight = 0;
  for (const auto index : usable) {
    if (options.maxSeedBytes != 0 && loadBytes[index] > options.maxSeedBytes)
      continue;
    // Small programs are cheap, so they are drawn more often; a seed that
    // loads the standard library costs a few milliseconds each time.
    seeds[index].weight = std::clamp<uint64_t>(262144 / std::max<uint64_t>(loadBytes[index], 1), 1, 8);
    totalWeight += seeds[index].weight;
    pool.push_back(index);
  }
  if (pool.empty()) {
    std::fputs("loader-fuzz: no usable seed modules\n", stderr);
    return 2;
  }
  std::vector<Bytes> donors;
  for (const auto index : pool)
    donors.push_back(seeds[index].bytes);

  // The interpreter mutator's seeds: entry modules whose code the VM's own
  // reader describes. A seed whose run executes none of its own code is
  // still used, at random sites.
  std::vector<std::size_t> interpPool;
  uint64_t interpWeight = 0;
  if (interp) {
    for (const auto index : pool) {
      if (seeds[index].isLibrary)
        continue;
      auto& model = models[index];
      if (!model.valid) {
        std::fprintf(stderr, "loader-fuzz: seed %s has no code model (%s); the interpreter mutator leaves it out\n",
                     seeds[index].label.c_str(), model.why.c_str());
        continue;
      }
      // The trace's names are the reader's: a function is found by its name,
      // and an instruction by its pc.
      std::set<std::size_t> executed;
      for (const auto& [name, pc] : executedBySeed[index]) {
        const auto found = model.functionsByName.find(name);
        if (found == model.functionsByName.end())
          continue;
        for (const auto function : found->second) {
          if (const auto site = model.siteAt(function, pc))
            executed.insert(*site);
        }
      }
      model.executed.assign(executed.begin(), executed.end());
      std::map<uint8_t, std::vector<std::size_t>> byOp;
      for (const auto site : model.executed)
        byOp[static_cast<uint8_t>(model.sites[site].inst.op)].push_back(site);
      for (auto& [op, sites] : byOp)
        model.executedByOp.push_back(std::move(sites));
      interpPool.push_back(index);
      interpWeight += seeds[index].weight;
      if (!options.quiet) {
        const auto& run = seedRuns[index];
        std::printf("interp seed %s: %zu functions, %zu instructions, %zu of them executed by its own run "
                    "(%s, %llu instructions)\n",
                    seeds[index].label.c_str(), model.functions.size(), model.sites.size(), model.executed.size(),
                    kOutcomeNames[static_cast<std::size_t>(run.outcome)],
                    static_cast<unsigned long long>(run.instructions));
      }
    }
    if (interpPool.empty()) {
      std::fputs("loader-fuzz: no seed has code the interpreter mutator can change\n", stderr);
      return 2;
    }
  }

  const auto makeMutant = [&](uint64_t iteration) {
    auto rng = rngFor(options.seed, iteration);
    Mutant mutant;
    uint64_t pick = rng.below(totalWeight);
    for (const auto index : pool) {
      if (pick < seeds[index].weight) {
        mutant.seedIndex = index;
        break;
      }
      pick -= seeds[index].weight;
    }
    const auto& seed = seeds[mutant.seedIndex];
    // One time in twelve, a seed with dependencies keeps its entry module
    // and has one dependency mutated instead.
    const auto& needs = dependencies[mutant.seedIndex];
    if (!needs.empty() && rng.chance(1, 12)) {
      mutant.asDependency = true;
      mutant.dependencyName = needs[rng.below(needs.size())];
      mutant.bytes = *libraries.find(seed, mutant.dependencyName);
    } else {
      mutant.bytes = seed.bytes;
    }
    MutationContext context{rng, &donors};
    // One mutation two times in three: a single wrong field under an
    // otherwise sound module is what reaches the deepest checks. The rest
    // stack up to five.
    std::size_t wanted = 1;
    while (wanted < 5 && rng.chance(1, 3))
      ++wanted;
    for (int attempt = 0; attempt < 64 && mutant.mutations.size() < wanted; ++attempt) {
      const auto mutation = pickMutation(rng);
      // A dropped mutation draws from the generator as it did, on a copy, so
      // the ones after it are drawn as before (--drop, minimising).
      if (options.drop.count(mutant.mutations.size()) != 0) {
        auto scratch = mutant.bytes;
        if (kMutations[mutation].apply(scratch, context))
          mutant.mutations.push_back(mutation);
        continue;
      }
      if (kMutations[mutation].apply(mutant.bytes, context))
        mutant.mutations.push_back(mutation);
    }
    return mutant;
  };

  std::signal(SIGSEGV, onSignal);
  std::signal(SIGABRT, onSignal);
  std::signal(SIGFPE, onSignal);
  std::signal(SIGILL, onSignal);
#if defined(SIGBUS)
  std::signal(SIGBUS, onSignal);
#endif
#if defined(__SANITIZE_ADDRESS__)
  __sanitizer_set_death_callback(onSanitizerDeath);
#endif

  // The watchdog: one mutant that outlasts the timeout is a hang. Time decides
  // only whether the run fails, never what a mutant is or how it is judged.
  std::atomic<uint64_t> startedAt{0};
  std::atomic<bool> finished{false};
  const auto now = [] {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
  };
  std::thread watchdog([&] {
    while (!finished.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      const auto started = startedAt.load();
      if (started != 0 && now() - started > options.timeoutSeconds * 1000) {
        reportDeath("FAILED (hang: one mutant outlasted the timeout)");
        std::_Exit(3);
      }
    }
  });

  std::vector<uint64_t> outcomes(static_cast<std::size_t>(Outcome::Count), 0);
  const auto kindCount = interp ? kInterpMutationCount : kMutationCount;
  std::vector<uint64_t> mutationUses(kindCount, 0);
  std::vector<uint64_t> mutationVerified(kindCount, 0);
  std::vector<uint64_t> mutationReached(kindCount, 0);
  // The interpreter mutator's measures: mutants that verified, that ran at
  // least one instruction, and whose changed instruction executed; the
  // opcodes the root isolate executed across the run; and the mutants made
  // that did not verify before the one judged.
  uint64_t verifiedCases = 0, ranCases = 0, reachedCases = 0, discarded = 0;
  std::array<uint64_t, 256> opcodeCounts{};
  std::map<std::string, uint64_t> traps;
  std::map<std::string, std::pair<uint64_t, std::string>> findings;  // text -> (count, first case)
  uint64_t digest = 0xCBF29CE484222325ull;
  uint64_t peakBytes = 0, slowestMs = 0, instructions = 0, cases = 0;
  std::string peakCase, slowestCase;
  const bool single = options.replay.has_value() || !options.run.empty();
  runOptions.verbose = single;

  // One mutant, judged. `id` names it in reports and in the file a failure
  // leaves; `mutations` is empty for the sweeps.
  std::optional<uint64_t> currentIteration;
  const auto judge = [&](const std::string& id, const std::string& what, const Mutant& mutant) {
    const auto& seed = seeds[mutant.seedIndex];
    std::snprintf(g_crash.line, sizeof(g_crash.line), "seed=%llu %s module=%s%s%s %s",
                  static_cast<unsigned long long>(options.seed), id.c_str(), seed.label.c_str(),
                  mutant.asDependency ? " dependency=" : "", mutant.asDependency ? mutant.dependencyName.c_str() : "",
                  what.c_str());
    auto fileId = id;
    std::replace(fileId.begin(), fileId.end(), '=', '-');
    std::replace(fileId.begin(), fileId.end(), ' ', '-');
    const auto path = (options.output / ("loader-fuzz-seed" + std::to_string(options.seed) + "-" + fileId + ".rmod")).string();
    std::snprintf(g_crash.path, sizeof(g_crash.path), "%s", path.c_str());
    g_crash.bytes = mutant.bytes.data();
    g_crash.size = mutant.bytes.size();

    const auto liveBefore = g_liveBytes.load();
    g_peakBytes.store(liveBefore);
    g_largestRequest.store(0);
    const auto began = now();
    startedAt.store(began == 0 ? 1 : began);
    TraceSink sink;
    auto caseOptions = runOptions;
    if (interp) {
      sink.moduleName = models[mutant.seedIndex].moduleName;
      for (std::size_t index = 0; index < mutant.patches.size(); ++index) {
        if (options.drop.count(index) == 0) {
          const auto& patch = mutant.patches[index];
          sink.targets.emplace_back(models[mutant.seedIndex].functions[patch.function].name, patch.pc);
        }
      }
      caseOptions.trace = &sink;
    }
    auto result = mutant.asDependency
        ? runModule(seed.bytes, seed, libraries, &mutant.dependencyName, &mutant.bytes, caseOptions)
        : runModule(mutant.bytes, seed, libraries, nullptr, nullptr, caseOptions);
    if (options.faultIteration && currentIteration == options.faultIteration)
      selfTestFault(options.faultKind, options.timeoutSeconds);
    startedAt.store(0);
    const auto elapsed = now() - began;
    const auto peak = g_peakBytes.load() - std::min(g_peakBytes.load(), liveBefore);
    if (result.outcome != Outcome::Finding && peak > options.allocationLimitBytes) {
      result.outcome = Outcome::Finding;
      result.finding = "one mutant made the process allocate past the limit";
    }
    if (peak > peakBytes) {
      peakBytes = peak;
      peakCase = id;
    }
    if (elapsed > slowestMs) {
      slowestMs = elapsed;
      slowestCase = id;
    }

    ++cases;
    ++outcomes[static_cast<std::size_t>(result.outcome)];
    instructions += result.instructions;
    const bool verified = result.outcome == Outcome::NoEntry || result.outcome == Outcome::Returned ||
                          result.outcome == Outcome::Trapped || result.outcome == Outcome::BudgetSpent ||
                          result.outcome == Outcome::Parked;
    const bool reached = interp && verified && sink.reached;
    for (const auto mutation : mutant.mutations) {
      ++mutationUses[mutation];
      if (verified)
        ++mutationVerified[mutation];
      if (reached)
        ++mutationReached[mutation];
    }
    if (verified)
      ++verifiedCases;
    if (result.instructions != 0)
      ++ranCases;
    if (reached)
      ++reachedCases;
    if (interp) {
      for (std::size_t op = 0; op < opcodeCounts.size(); ++op)
        opcodeCounts[op] += sink.opcodes[op];
    }
    if (result.outcome == Outcome::Trapped) {
      ++traps[result.detail];
      if (result.detail == options.reportTrap)
        std::printf("trap %s: %s\n", result.detail.c_str(), g_crash.line);
    }
    digest = fnv1a(digest, kOutcomeNames[static_cast<std::size_t>(result.outcome)]);
    digest = fnv1a(digest, result.detail);
    digest = fnv1a(digest, std::to_string(result.instructions));
    if (result.outcome == Outcome::Finding) {
      auto& entry = findings[result.finding];
      if (entry.first++ == 0) {
        entry.second = id;
        std::fprintf(stderr, "loader-fuzz: FINDING %s: %s\n", g_crash.line, result.finding.c_str());
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(mutant.bytes.data()), static_cast<std::streamsize>(mutant.bytes.size()));
        std::fprintf(stderr, "loader-fuzz: the mutant is in %s\n", path.c_str());
      }
    }
    if (options.progress != 0 && cases % options.progress == 0) {
      std::fprintf(stderr, "loader-fuzz: %llu cases, %zu distinct findings, at %s\n",
                   static_cast<unsigned long long>(cases), findings.size(), id.c_str());
    }
#if RILL_FUZZ_CHECKS_LEAKS
    // A leak is a finding too. LeakSanitizer is asked every few hundred
    // cases, so that a leak is tied to the cases since the last check rather
    // than reported once, at exit, for the whole run.
    if (cases % 512 == 0 && __lsan_do_recoverable_leak_check() != 0) {
      auto& entry = findings["LeakSanitizer reported a leak in one of the 512 cases up to this one"];
      if (entry.first++ == 0) {
        entry.second = id;
        std::fprintf(stderr, "loader-fuzz: FINDING %s: a leak in one of the 512 cases up to this one\n", g_crash.line);
      }
    }
#endif
    if (single) {
      std::printf("%s\n  outcome: %s\n  detail: %s\n  instructions: %llu\n  bytes: %zu\n"
                  "  peak allocation: %llu bytes, largest request %llu\n",
                  g_crash.line, kOutcomeNames[static_cast<std::size_t>(result.outcome)],
                  result.outcome == Outcome::Finding ? result.finding.c_str() : result.detail.c_str(),
                  static_cast<unsigned long long>(result.instructions), mutant.bytes.size(),
                  static_cast<unsigned long long>(peak), static_cast<unsigned long long>(g_largestRequest.load()));
      if (interp) {
        std::printf("  mutants made: %llu\n  mutated instruction executed: %s\n",
                    static_cast<unsigned long long>(mutant.attempts), sink.reached ? "yes" : "no");
        for (std::size_t index = 0; index < mutant.patches.size(); ++index) {
          const auto& patch = mutant.patches[index];
          std::printf("  patch %zu: %s at %s pc %u (file offset %zu):", index, kInterpMutations[patch.kind].name,
                      models[mutant.seedIndex].functions[patch.function].name.c_str(), patch.pc, patch.at);
          for (const auto byte : patch.bytes)
            std::printf(" %02x", byte);
          std::printf("%s\n", options.drop.count(index) != 0 ? " (dropped)" : "");
        }
      }
    }
    g_crash.bytes = nullptr;
  };

  // The interpreter mutator's mutant for an iteration: patches to a seed's
  // code, made again until a mutant verifies or --verify-attempts are spent;
  // the last is judged either way. The check before a case is a load, a link
  // and a verification, under the watchdog and the crash report like a case.
  const auto makeInterpMutant = [&](uint64_t iteration) {
    // Its own stream: iteration i of the two mutators are unrelated.
    auto rng = rngFor(options.seed ^ 0x696E746572700000ull, iteration);
    Mutant mutant;
    uint64_t pick = rng.below(interpWeight);
    for (const auto index : interpPool) {
      if (pick < seeds[index].weight) {
        mutant.seedIndex = index;
        break;
      }
      pick -= seeds[index].weight;
    }
    const auto& seed = seeds[mutant.seedIndex];
    const auto& model = models[mutant.seedIndex];
    auto verifyOptions = runOptions;
    verifyOptions.verifyOnly = true;
    for (uint64_t attempt = 0; attempt < options.verifyAttempts; ++attempt) {
      mutant.bytes = seed.bytes;
      mutant.patches.clear();
      mutant.mutations.clear();
      // One patch about half the time; up to four.
      std::size_t wanted = 1;
      while (wanted < 4 && rng.chance(2, 5))
        ++wanted;
      for (int tries = 0; tries < 64 && mutant.patches.size() < wanted; ++tries)
        mutateCodeModel(mutant.bytes, model, rng, mutant.patches);
      for (const auto& patch : mutant.patches)
        mutant.mutations.push_back(patch.kind);
      mutant.attempts = attempt + 1;
      if (attempt + 1 == options.verifyAttempts)
        break;
      std::snprintf(g_crash.line, sizeof(g_crash.line), "seed=%llu mutator=interp iteration=%llu attempt=%llu module=%s (before the case: load and verify)",
                    static_cast<unsigned long long>(options.seed), static_cast<unsigned long long>(iteration),
                    static_cast<unsigned long long>(attempt), seed.label.c_str());
      const auto path = (options.output / ("interp-fuzz-seed" + std::to_string(options.seed) + "-iteration-" +
                                           std::to_string(iteration) + "-attempt-" + std::to_string(attempt) + ".rmod"))
                            .string();
      std::snprintf(g_crash.path, sizeof(g_crash.path), "%s", path.c_str());
      g_crash.bytes = mutant.bytes.data();
      g_crash.size = mutant.bytes.size();
      const auto began = now();
      startedAt.store(began == 0 ? 1 : began);
      const auto check = runModule(mutant.bytes, seed, libraries, nullptr, nullptr, verifyOptions);
      startedAt.store(0);
      g_crash.bytes = nullptr;
      // A finding here is judged as the case, where it is reported.
      if (check.outcome == Outcome::VerifiedOnly || check.outcome == Outcome::Finding)
        break;
      ++discarded;
    }
    if (!options.drop.empty()) {
      // Minimising: the same mutant without some of its patches.
      mutant.bytes = seed.bytes;
      for (std::size_t index = 0; index < mutant.patches.size(); ++index) {
        if (options.drop.count(index) == 0) {
          const auto& patch = mutant.patches[index];
          std::copy(patch.bytes.begin(), patch.bytes.end(), mutant.bytes.begin() + static_cast<std::ptrdiff_t>(patch.at));
        }
      }
    }
    return mutant;
  };
  const auto make = [&](uint64_t iteration) { return interp ? makeInterpMutant(iteration) : makeMutant(iteration); };
  const auto caseId = [&](uint64_t iteration) {
    return std::string(interp ? "mutator=interp " : "") + "iteration=" + std::to_string(iteration);
  };
  std::string dropText;
  for (const auto index : options.drop)
    dropText += (dropText.empty() ? " drop=" : ",") + std::to_string(index);

  uint64_t sweepCases = 0;
  uint64_t iterationsRun = 0;
  std::optional<uint64_t> lastIteration;
  const auto runStarted = now();
  if (!options.run.empty()) {
    // A module from a file, such as the mutant a failure left: judged as the
    // entry module, against the libraries of the first seed.
    Mutant mutant;
    mutant.seedIndex = pool.front();
    if (!readFile(options.run, mutant.bytes)) {
      std::fprintf(stderr, "loader-fuzz: cannot read %s\n", options.run.string().c_str());
      finished.store(true);
      watchdog.join();
      return 2;
    }
    judge("run", options.run.filename().string(), mutant);
  } else if (options.replay) {
    currentIteration = *options.replay;
    const auto mutant = make(*options.replay);
    if (!options.dump.empty()) {
      std::ofstream out(options.dump, std::ios::binary);
      out.write(reinterpret_cast<const char*>(mutant.bytes.data()), static_cast<std::streamsize>(mutant.bytes.size()));
    }
    judge(caseId(*options.replay), "mutations=" + mutationNames(mutant, options.mutator) + dropText, mutant);
  } else {
    // The sweeps: every seed of at most --sweep bytes, with each byte in turn
    // set to each of a few values, and cut short at every length. They have
    // no generator: the same seeds give the same cases.
    for (const auto index : pool) {
      const auto& seed = seeds[index];
      if (interp || seed.bytes.size() > options.sweepBytes)
        continue;
      Mutant mutant;
      mutant.seedIndex = index;
      for (std::size_t offset = 0; offset < seed.bytes.size(); ++offset) {
        const uint8_t original = seed.bytes[offset];
        const uint8_t values[] = {0x00, 0xFF, static_cast<uint8_t>(original ^ 0x01), static_cast<uint8_t>(original ^ 0x80),
                                  static_cast<uint8_t>(original + 1), static_cast<uint8_t>(original - 1)};
        for (std::size_t choice = 0; choice < sizeof(values); ++choice) {
          bool repeated = values[choice] == original;
          for (std::size_t earlier = 0; earlier < choice; ++earlier)
            repeated = repeated || values[earlier] == values[choice];
          if (repeated)
            continue;
          mutant.bytes = seed.bytes;
          mutant.bytes[offset] = values[choice];
          judge("sweep=" + seed.name + "@" + std::to_string(offset) + ":" + std::to_string(values[choice]), "byte sweep", mutant);
          ++sweepCases;
        }
        mutant.bytes.assign(seed.bytes.begin(), seed.bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        judge("cut=" + seed.name + "@" + std::to_string(offset), "truncation sweep", mutant);
        ++sweepCases;
      }
    }
    for (uint64_t iteration = options.first; iteration < options.first + options.iterations; ++iteration) {
      // Time decides only where the run stops, never what a mutant is.
      if (options.timeLimitSeconds != 0 && now() - runStarted >= options.timeLimitSeconds * 1000)
        break;
      currentIteration = iteration;
      const auto mutant = make(iteration);
      judge(caseId(iteration), "mutations=" + mutationNames(mutant, options.mutator), mutant);
      ++iterationsRun;
      lastIteration = iteration;
    }
  }
  g_crash.bytes = nullptr;
  finished.store(true);
  watchdog.join();

  std::printf("loader-fuzz: %sseed=%llu iterations=%llu first=%llu sweep-cases=%llu seeds=%zu (stale %zu) budget=%llu cases=%llu\n",
              interp ? "mutator=interp " : "", static_cast<unsigned long long>(options.seed),
              static_cast<unsigned long long>(single ? 0 : iterationsRun),
              static_cast<unsigned long long>(options.first), static_cast<unsigned long long>(sweepCases), pool.size(),
              stale, static_cast<unsigned long long>(options.instructionBudget), static_cast<unsigned long long>(cases));
  if (!options.quiet) {
    std::printf("outcomes:");
    for (std::size_t index = 0; index < outcomes.size(); ++index)
      std::printf(" %s=%llu", kOutcomeNames[index], static_cast<unsigned long long>(outcomes[index]));
    std::printf("\ntraps:");
    for (const auto& [name, count] : traps)
      std::printf(" %s=%llu", name.c_str(), static_cast<unsigned long long>(count));
    if (interp) {
      std::printf("\nmutations (used/verified/executed):");
      for (std::size_t index = 0; index < kInterpMutationCount; ++index)
        std::printf(" %s=%llu/%llu/%llu", kInterpMutations[index].name, static_cast<unsigned long long>(mutationUses[index]),
                    static_cast<unsigned long long>(mutationVerified[index]),
                    static_cast<unsigned long long>(mutationReached[index]));
    } else {
      std::printf("\nmutations (used/verified):");
      for (std::size_t index = 0; index < kMutationCount; ++index)
        std::printf(" %s=%llu/%llu", kMutations[index].name, static_cast<unsigned long long>(mutationUses[index]),
                    static_cast<unsigned long long>(mutationVerified[index]));
    }
    std::printf("\ninstructions run: %llu\n", static_cast<unsigned long long>(instructions));
    if (interp) {
      std::printf("opcodes not executed:");
      for (std::size_t op = 0; op < vm::opCount(); ++op) {
        if (opcodeCounts[op] == 0)
          std::printf(" %s", vm::kOpInfo[op].name);
      }
      std::printf("\nmutants made and refused before a judged one: %llu\n", static_cast<unsigned long long>(discarded));
    }
#if RILL_FUZZ_TRACKS_ALLOCATION
    std::printf("largest allocation by one mutant: %llu bytes (%s)\n", static_cast<unsigned long long>(peakBytes),
                peakCase.c_str());
#endif
    std::printf("slowest mutant: %llu ms (%s)\n", static_cast<unsigned long long>(slowestMs), slowestCase.c_str());
  }
  std::printf("digest=%016llx\n", static_cast<unsigned long long>(digest));
  uint64_t findingCount = 0;
  for (const auto& [text, entry] : findings) {
    findingCount += entry.first;
    std::printf("FINDING x%llu, first at %s: %s\n", static_cast<unsigned long long>(entry.first), entry.second.c_str(),
                text.c_str());
  }
  std::printf("findings=%llu distinct=%zu\n", static_cast<unsigned long long>(findingCount), findings.size());
  // One line for a report: what ran, how far it got, and what it found.
  std::size_t opcodesExecuted = 0;
  for (std::size_t op = 0; op < vm::opCount(); ++op)
    opcodesExecuted += opcodeCounts[op] != 0 ? 1 : 0;
  std::printf("summary: mutator=%s seed=%llu first=%llu last=%s cases=%llu verified=%llu ran=%llu",
              interp ? "interp" : "loader", static_cast<unsigned long long>(options.seed),
              static_cast<unsigned long long>(options.first),
              lastIteration ? std::to_string(*lastIteration).c_str() : "none", static_cast<unsigned long long>(cases),
              static_cast<unsigned long long>(verifiedCases), static_cast<unsigned long long>(ranCases));
  if (interp)
    std::printf(" executed-mutation=%llu opcodes=%zu/%zu", static_cast<unsigned long long>(reachedCases), opcodesExecuted,
                vm::opCount());
  std::printf(" findings=%zu seconds=%llu\n", findings.size(),
              static_cast<unsigned long long>((now() - runStarted) / 1000));
  if (interp) {
    // The opcodes executed, one digit each in opcode order, for a campaign to
    // add up across its children.
    std::string mask;
    for (std::size_t op = 0; op < vm::opCount(); ++op)
      mask += opcodeCounts[op] != 0 ? '1' : '0';
    std::printf("opcode-mask=%s\n", mask.c_str());
  }
  // A mutator that no longer reaches the interpreter tests nothing there: in
  // a run of a hundred cases or more, fewer than one in ten that execute a
  // changed instruction fails the run, as a stale seed does.
  if (interp && !single && cases >= 100 && reachedCases * 10 < cases) {
    std::fprintf(stderr,
                 "loader-fuzz: the interpreter mutator executed a changed instruction in %llu of %llu cases "
                 "(fewer than one in ten); its seeds or its model of the code are stale\n",
                 static_cast<unsigned long long>(reachedCases), static_cast<unsigned long long>(cases));
    return 2;
  }
  return findings.empty() ? 0 : 1;
}
