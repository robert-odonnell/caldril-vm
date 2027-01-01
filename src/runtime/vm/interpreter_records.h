#pragma once

// Native experiment only. RILL_VM_RECORD_FUNCTIONS is a pipe-separated list
// of exact function names. RILL_VM_RECORD_MODE selects compact or full.
// Neither the RMOD nor the host ABI carries a representation or cursor.
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string_view>

namespace caldril::vm {

struct InterpreterRecords {
  enum class Payload : uint8_t { Signed, Unsigned, Boolean, Wide, Branch };
  struct Compact {
    uint32_t pc, value;
    uint16_t a, b, c;
    Op op;
    Payload kind;
  };
  static_assert(sizeof(Compact) == 16);
  struct Wide {
    int64_t immediate;
    uint32_t value, message;
  };
  struct Stream {
    const VmFunction* fn{};
    size_t count{};
    std::unique_ptr<Compact[]> compact;
    std::unique_ptr<Wide[]> wide;
    std::unique_ptr<DecodedInst[]> full;

    uint32_t pc(size_t i) const {
      return full ? full[i].startPc : compact[i].pc;
    }

    // The sorted original PCs are also the reverse index. No byte-sized
    // slots for operand bytes. Only a discontinuity needs binary search.
    size_t find(uint32_t target) const {
      size_t lo = 0, hi = count;
      while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        if (pc(mid) < target)
          lo = mid + 1;
        else
          hi = mid;
      }
      return lo;
    }

    bool build(const VmFunction& function, bool control, size_t& remaining) {
      fn = &function;
      size_t wides = 0;
      DecodeError error{};
      for (uint32_t pos = 0; pos < fn->code.size();) {
        DecodedInst inst{};
        if (!decodeInst(fn->code, pos, inst, error))
          return false;
        ++count;
        if (inst.imm64 || inst.messageIndex)
          ++wides;
      }
      const uint64_t bytes = control ? uint64_t(count) * sizeof(DecodedInst)
          : (uint64_t(count) + 1) * sizeof(Compact) + uint64_t(wides) * sizeof(Wide);
      if (bytes > remaining)
        return false;
      remaining -= static_cast<size_t>(bytes);
      if (control) {
        full = std::make_unique<DecodedInst[]>(count);
      } else {
        compact = std::make_unique<Compact[]>(count + 1);
        compact[count].pc = static_cast<uint32_t>(fn->code.size());
        if (wides)
          wide = std::make_unique<Wide[]>(wides);
      }
      uint32_t pos = 0, nextWide = 0;
      for (size_t i = 0; i < count; ++i) {
        DecodedInst inst{};
        if (!decodeInst(fn->code, pos, inst, error))
          return false;
        if (control) {
          full[i] = inst;
          continue;
        }
        auto& r = compact[i];
        r = {inst.startPc, std::bit_cast<uint32_t>(inst.imm), inst.a, inst.b,
             inst.c, inst.op, Payload::Signed};
        if (inst.imm64 || inst.messageIndex) {
          r.kind = Payload::Wide;
          r.value = nextWide;
          wide[nextWide++] = {inst.imm64, inst.uimm, inst.messageIndex};
        } else if (inst.uimm) {
          r.kind = Payload::Unsigned;
          r.value = inst.uimm;
        } else if (inst.imm8) {
          r.kind = Payload::Boolean;
          r.value = inst.imm8;
        } else if (inst.op == Op::BR || inst.op == Op::BR_TRUE || inst.op == Op::BR_FALSE) {
          r.kind = Payload::Branch;
          r.value = pos + r.value;
        }
      }
      if (!control) {
        for (size_t i = 0; i < count; ++i) {
          auto& r = compact[i];
          if (r.kind != Payload::Branch)
            continue;
          const auto target = find(r.value);
          if (target == count || pc(target) != r.value)
            return false;
          r.value = static_cast<uint32_t>(target);
        }
      }
      return true;
    }
  };
  std::unique_ptr<Stream[]> streams;
  size_t count{};
};

struct RecordCursor {
  const InterpreterRecords::Stream* stream{};
  size_t next{}, branch{};

  void select(const LoadedProgram& program, const VmFunction* fn) {
    *this = {};
    if (const auto& records = program.records) {
      for (size_t i = 0; i < records->count; ++i)
        if (records->streams[i].fn == fn) {
          stream = &records->streams[i];
          break;
        }
    }
  }

  bool read(uint32_t& pc, DecodedInst& inst) {
    if (!stream)
      return false;
    if (next >= stream->count || stream->pc(next) != pc) {
      next = stream->pc(branch) == pc ? branch : stream->find(pc);
      if (next >= stream->count || stream->pc(next) != pc)
        return false;
    }
    if (stream->full) {
      inst = stream->full[next++];
    } else {
      const auto& r = stream->compact[next++];
      inst.op = r.op;
      inst.opByte = static_cast<uint8_t>(r.op);
      inst.hasOp = inst.opValid = true;
      inst.startPc = pc;
      inst.nextPc = stream->compact[next].pc;
      inst.a = r.a;
      inst.b = r.b;
      inst.c = r.c;
      using Payload = InterpreterRecords::Payload;
      switch (r.kind) {
        case Payload::Signed: inst.imm = std::bit_cast<int32_t>(r.value); break;
        case Payload::Unsigned: inst.uimm = r.value; break;
        case Payload::Boolean: inst.imm8 = static_cast<uint8_t>(r.value); break;
        case Payload::Branch:
          branch = r.value;
          inst.imm = std::bit_cast<int32_t>(stream->compact[branch].pc - inst.nextPc);
          break;
        case Payload::Wide:
          const auto& wide = stream->wide[r.value];
          inst.imm64 = wide.immediate;
          inst.uimm = wide.value;
          inst.messageIndex = wide.message;
          break;
      }
    }
    pc = inst.nextPc;
    return true;
  }
};

// VM-LOAD-001. Admit only complete streams after final verification.
// Charge the whole selected set including indices and sentinels or use raw.
inline void prepareInterpreterRecords(LoadedProgram& program) noexcept try {
  const auto* mode = std::getenv("RILL_VM_RECORD_MODE");
  const auto* names = std::getenv("RILL_VM_RECORD_FUNCTIONS");
  if (!mode || !names)
    return;
  const bool control = std::string_view(mode) == "full";
  if (!control && std::string_view(mode) != "compact")
    return;
  const auto start = std::chrono::steady_clock::now();
  auto selected = [names](const VmFunction& fn) {
    std::string_view list(names);
    while (!list.empty()) {
      const auto end = list.find('|');
      if (list.substr(0, end) == fn.name)
        return true;
      if (end == list.npos)
        break;
      list.remove_prefix(end + 1);
    }
    return false;
  };
  using Records = InterpreterRecords;
  size_t remaining = RILL_VM_RECORD_LIMIT;
  if (remaining < sizeof(Records))
    return;
  remaining -= sizeof(Records);
  size_t count = 0, code = 0;
  for (const auto& image : *program.ownedImages)
    for (const auto& fn : image.functions)
      if (selected(fn)) {
        if (remaining < sizeof(Records::Stream))
          return;
        remaining -= sizeof(Records::Stream);
        ++count;
        code += fn.code.size();
      }
  if (!count)
    return;
  auto result = std::make_shared<Records>();
  result->streams = std::make_unique<Records::Stream[]>(count);
  for (const auto& image : *program.ownedImages)
    for (const auto& fn : image.functions)
      if (selected(fn) && !result->streams[result->count++].build(fn, control, remaining))
        return;
  program.records = std::move(result);
  if (std::getenv("RILL_VM_RECORD_STATS")) {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::fprintf(stderr, "records %s %zu %zu %zu %lld\n", mode, count, code,
                 RILL_VM_RECORD_LIMIT - remaining,
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
  }
} catch (const std::bad_alloc&) {
  // Optional. Nothing partially built is published.
}

} // namespace caldril::vm
