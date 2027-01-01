// A bounded, offline view of one emitted program. Verifying never starts a VM.
#include "tools/tool_support.h"
#include "tools/host/json.h"
#include "runtime/vm/module_format.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/services/reserved_contracts.h"
#include "runtime/vm/services/world_service.h"
#include "stdhost/service_wire.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <span>

namespace {
using namespace caldril::vm;
using caldril::host::Json;
using std::to_string;

const char* kind(VmValueType t) {
  switch (t) {
    case VmValueType::I32: return "i32";
    case VmValueType::U8: return "u8";
    case VmValueType::Bool: return "bool";
    case VmValueType::String: return "string";
    case VmValueType::Handle: return "handle";
    case VmValueType::Object: return "object";
    case VmValueType::Array: return "array";
    case VmValueType::TypeId: return "typeid";
    case VmValueType::Cap: return "cap";
    case VmValueType::I64: return "i64";
    case VmValueType::F64: return "f64";
    case VmValueType::F32: return "f32";
  }
  return "unknown";
}

std::string argument(const DecodedInst& inst, unsigned i, OperandKind operand) {
  const uint32_t fields[] = {inst.a, inst.b, inst.c, inst.uimm};
  const auto layout = opInfo(inst.op).layout;
  uint32_t word = fields[i];
  if ((layout == OperandLayout::U16_U32 && i == 1) ||
      ((layout == OperandLayout::U16_U16_U32 || layout == OperandLayout::U16_U16_U32_U32) && i == 2))
    word = inst.uimm;
  if (layout == OperandLayout::U16_U16_U32_U32 && i == 3) word = inst.messageIndex;
  switch (operand) {
    case OperandKind::Reg: return "r" + to_string(word);
    case OperandKind::WindowBase: return "args r" + to_string(word);
    case OperandKind::ResultRegister: return word == kNoCallResult ? "discard" : "out r" + to_string(word);
    case OperandKind::Local: return "l" + to_string(word);
    case OperandKind::BranchRel: return "pc " + to_string(static_cast<int64_t>(inst.nextPc) + inst.imm);
    case OperandKind::ImmI32: return to_string(inst.imm);
    case OperandKind::ImmI64: return to_string(inst.imm64);
    case OperandKind::ImmU8: return to_string(inst.imm8);
    case OperandKind::Func: return "fn " + to_string(word);
    case OperandKind::TypeId: return "type " + to_string(word);
    case OperandKind::Intrinsic: return "intrinsic " + to_string(word);
    case OperandKind::FieldIndex: return "field " + to_string(word);
    default: return to_string(word);
  }
}

// spec: VM-VER-004(1), VM-VER-010(4), VM-VER-015(1)
void describe(const ModuleImage& image, uint32_t module, Json& functions, uint32_t& remaining) {
  uint32_t id = 0;
  for (const auto& fn : image.functions) {
    if (!remaining) break;
    --remaining;
    auto item = Json::object();
    item.set("module", module);
    item.set("id", id++);
    item.set("name", fn.name);
    auto regs = Json::array(), locals = Json::array();
    for (auto t : fn.regTypes) regs.push(Json::string(kind(t)));
    for (auto t : fn.localTypes) locals.push(Json::string(kind(t)));
    item.set("regs", std::move(regs));
    item.set("locals", std::move(locals));
    item.set("args", static_cast<uint32_t>(fn.argCount));
    VerificationNotes notes;
    std::string why;
    const bool passed = explainFunction(image, fn, &why, notes);
    if (!passed) item.set("error", why);
    item.set("limited", notes.truncated);
    std::map<uint32_t,Json> checks;
    for (const auto& check : notes.checks) {
      auto& list = checks.try_emplace(check.pc, Json::array()).first->second;
      list.push(Json::string("r" + to_string(check.reg) + " · " + check.expected));
    }
    auto code = Json::array();
    for (uint32_t pc = 0; remaining && pc < fn.code.size();) {
      --remaining;
      const auto start = pc;
      auto row = Json::object();
      row.set("pc", start);
      DecodedInst d{};
      DecodeError error{};
      if (!decodeInst(fn.code, pc, d, error)) {
        row.set("op", "DECODE ERROR");
        code.push(std::move(row));
        break;
      }
      const auto& info = opInfo(d.op);
      row.set("op", info.name);
      std::string operands;
      for (unsigned i = 0; i < info.operandCount; ++i) {
        if (i) operands += ", ";
        operands += argument(d, i, info.operands[i]);
        if (info.operands[i] == OperandKind::BranchRel)
          row.set("target", static_cast<int64_t>(pc) + d.imm);
      }
      row.set("args", operands);
      row.set("checked", std::binary_search(notes.accepted.begin(), notes.accepted.end(), start));
      if (auto it = checks.find(start); it != checks.end()) row.set("checks", std::move(it->second));
      if (const auto* span = lookupSpan(fn, start); span && span->source &&
          span->source.raw() <= image.stringPool.size()) {
        row.set("file", image.stringPool[span->source.raw()-1]);
        row.set("start", span->start);
        row.set("end", span->end);
      }
      std::string bytes;
      constexpr char digits[] = "0123456789abcdef";
      for (uint32_t i = start; i < pc; ++i) {
        if (i > start) bytes += ' ';
        bytes += digits[fn.code[i] >> 4];
        bytes += digits[fn.code[i] & 15];
      }
      row.set("bytes", bytes);
      code.push(std::move(row));
    }
    auto handlers = Json::array();
    for (const auto& handler : fn.handlers) handlers.push(Json::integer(handler.handlerPc));
    item.set("handlers", std::move(handlers));
    item.set("code", std::move(code));
    functions.push(std::move(item));
  }
}

class Console final : public WorldService {
public:
  std::string pending;
  void onRequest(std::shared_ptr<ServiceCall> call) override {
    using Op = caldril::services::console::Op;
    const auto& request = call->request();
    caldril::host::wire::Reader input(request.bytes);
    std::string text;
    const auto op = static_cast<Op>(request.op);
    if (op == Op::WriteByte) {
      int32_t value = 0;
      if (!input.i32(value)) return;
      text = "byte " + to_string(value & 255);
    } else {
      if (!input.text(text)) return;
      if (op == Op::WriteErrorLine) text = "stderr · " + text;
      if (op != Op::Write) text += '\n';
    }
    pending.append(text, 0, 4096);
    call->respond({});
  }
};

using State = std::map<std::string,std::string>;
Json delta(const State& old, const State& now) {
  auto result = Json::object();
  for (const auto& [key, value] : now) {
    const auto it = old.find(key);
    if (it == old.end() || it->second != value) result.set(key, value);
  }
  for (const auto& [key, value] : old)
    if (!now.contains(key)) result.set(key, Json{});
  return result;
}

struct Recorder {
  // A transport cell is declared a handle and holds whatever a call passes or
  // returns. Only the move that fills it says what that is.
  struct Staged { int64_t bits; VmValueType type; };
  VmSession* session = nullptr;
  std::span<const ModuleImage> images;
  std::map<std::pair<int32_t,size_t>,std::map<uint32_t,Staged>> staged;
  std::map<int32_t,uint32_t> identities;
  std::set<int32_t> seen;
  std::set<uint32_t> retired;
  State before, previous;
  Json event;
  uint32_t count = 0, captured = 0, bytes = 0;
  bool recording = false, clipped = false;
  VmSession::HeapProgress progress{};
  std::string filter;

  std::string value(VmSlotValue v, State& state, unsigned depth = 0) {
    if (!v.hasType) return "untyped";
    const auto narrow = static_cast<int32_t>(v.bits);
    if (isRefValueType(v.type)) {
      if (!narrow) return "null";
      VmValueInfo info{};
      if (!session->valueInfo(narrow, info) || !info.alive) return "unavailable";
      const auto id = identities.try_emplace(narrow, static_cast<uint32_t>(identities.size()+1)).first->second;
      const auto name = "@" + to_string(id);
      if (info.kind == VmRefKind::String) {
        std::string text;
        uint32_t length = 0;
        session->stringBytes(narrow, 0, 128, text, length);
        return name + " \"" + text + (length > text.size() ? "…\"" : "\"");
      }
      const auto type = info.typeName.empty() ? std::string(kind(v.type)) : info.typeName.substr(0,120);
      if (depth < 2 && seen.size() < 16 && seen.insert(narrow).second) {
        const bool array = info.kind == VmRefKind::Array;
        std::string body = type + (array ? "[" + to_string(info.length) + "]" : "") + " { ";
        for (uint32_t i=0; i<std::min(8u, info.length); ++i) {
          VmFieldValue field{};
          if (!(array ? session->arrayElement(narrow,i,field.value) : session->objectField(narrow,i,field))) break;
          if (i) body += ", ";
          body += (field.name.empty() ? to_string(i) : field.name) + " = " + value(field.value,state,depth+1);
        }
        state[name] = body + (info.length > 8 ? ", … }" : " }");
      }
      return name + " " + type + " · type " + to_string(info.typeId);
    }
    if (v.type == VmValueType::Cap) return "capability";
    if (v.type == VmValueType::Bool) return narrow ? "true" : "false";
    if (v.type == VmValueType::F32 || v.type == VmValueType::F64) {
      char buffer[64];
      auto end = v.type == VmValueType::F32
        ? std::to_chars(buffer,buffer+64,std::bit_cast<float>(narrow))
        : std::to_chars(buffer,buffer+64,std::bit_cast<double>(v.bits));
      return std::string(buffer,end.ptr);
    }
    return to_string(v.type == VmValueType::I64 ? v.bits : narrow);
  }

  bool transport(uint32_t module, uint32_t fn, uint32_t reg) const {
    if (module >= images.size() || fn >= images[module].rmodFunctions.size()) return false;
    const auto& registers = images[module].rmodFunctions[fn].frame.registers;
    return reg < registers.size() && registers[reg].role == RmodValueSlotRole::Transport;
  }

  std::string cell(int32_t fiber, size_t depth, uint32_t reg, VmSlotValue slot, State& state) {
    if (!slot.bits) return "null";
    const auto frame = staged.find({fiber,depth});
    if (frame != staged.end())
      if (const auto it = frame->second.find(reg); it != frame->second.end() && it->second.bits == slot.bits) {
        slot.type = it->second.type;
        return value(slot,state);
      }
    return "in transit";
  }

  // What the instruction left in the transport cells of its frame.
  void stage(const VmStepInfo& s) {
    const auto frames = session->inspectFiber(s.fiberId) ? session->frameCount() : 0;
    staged.erase(staged.upper_bound({s.fiberId,frames}),staged.lower_bound({s.fiberId+1,0}));
    if (s.moduleIndex >= images.size() || s.funcId >= images[s.moduleIndex].functions.size()) return;
    const auto& fn = images[s.moduleIndex].functions[s.funcId];
    uint32_t pc = s.pc;
    DecodedInst inst{};
    DecodeError error{};
    if (!decodeInst(fn.code,pc,inst,error)) return;
    // A frame that returned leaves its result in the one below.
    if (frames < s.frameDepth) staged[{s.fiberId,frames}].erase(0);
    auto& cells = staged[{s.fiberId,s.frameDepth}];
    // A call has used what was staged, and its result is not known yet.
    if (frames > s.frameDepth || std::string_view(opInfo(inst.op).name).starts_with("CALL")) cells.clear();
    if (frames != s.frameDepth) return;
    const bool load = inst.op == Op::LD_LOCAL;
    if (inst.op != Op::MOV && !load) return;
    cells.erase(inst.a);
    VmSlotValue slot{};
    if (!transport(s.moduleIndex,s.funcId,inst.a) || !session->slot(0,VmSlotKind::Register,inst.a,slot)) return;
    const auto& types = load ? fn.localTypes : fn.regTypes;
    if (inst.b >= types.size()) return;
    auto type = types[inst.b];
    if (!load && transport(s.moduleIndex,s.funcId,inst.b)) {
      const auto from = cells.find(inst.b);
      if (from == cells.end() || from->second.bits != slot.bits) return;
      type = from->second.type;
    }
    cells[inst.a] = {slot.bits,type};
  }

  State snapshot(int32_t fiber) {
    State state;
    if (!session->inspectFiber(fiber)) return state;
    seen.clear();
    const auto frames = session->frameCount();
    for (size_t i = 0; i < std::min<size_t>(16,frames); ++i) {
      VmStackFrame f{};
      if (session->frame(i,f)) state["frame " + to_string(frames-i)] = f.funcName;
    }
    if (frames > 16) clipped = true;
    VmStackFrame top{};
    if (frames) session->frame(0,top);
    for (auto file : {VmSlotKind::Register, VmSlotKind::Local}) {
      uint32_t n = 0;
      session->slotCount(0,file,n);
      if (n > 96) clipped = true;
      for (uint32_t i=0; i<std::min(n,96u); ++i) {
        VmSlotValue slot{};
        if (session->slot(0,file,i,slot))
          state[(file == VmSlotKind::Register ? "r" : "l") + to_string(i)] =
            std::string(kind(slot.type)) + " · " +
            (file == VmSlotKind::Register && frames && transport(top.moduleIndex,top.funcId,i)
              ? cell(fiber,frames,i,slot,state) : value(slot,state));
      }
    }
    int32_t waiter = -1;
    if (session->awaitingFiber(fiber,waiter) && waiter >= 0) state["awaited by"] = "fiber " + to_string(waiter);
    return state;
  }

  // spec: VM-DIAG-001(1), VM-DIAG-011(1). The trace callback observes
  // pre-dispatch slots. The one-step drive returns after dispatch.
  void begin(const VmStepInfo& s) {
    ++count;
    if (!filter.empty()) {
      VmStackFrame frame{};
      if (!session->inspectFiber(s.fiberId) || !session->frame(0,frame) ||
          frame.funcName.find(filter) == std::string::npos) return;
    }
    recording = true;
    progress = session->heapProgress();
    event = Json::object();
    event.set("n",count);
    event.set("module",static_cast<uint32_t>(s.moduleIndex));
    event.set("fn",static_cast<uint32_t>(s.funcId));
    event.set("pc",s.pc);
    event.set("fiber",static_cast<int64_t>(s.fiberId));
    event.set("depth",s.frameDepth);
    before = snapshot(s.fiberId);
    if (captured % 64 == 0) {
      previous.clear();
      event.set("snapshot",true);
    }
    event.set("before",delta(previous,before));
  }

  void end(const VmStepInfo& s, VmStepKind result, Json& events) {
    recording = false;
    stage(s);
    auto after = snapshot(s.fiberId);
    auto current = session->heapProgress();
    event.set("alloc",static_cast<int64_t>(current.allocations-progress.allocations));
    event.set("gc",static_cast<int64_t>(current.collections-progress.collections));
    if (current.collections != progress.collections) {
      auto freed = Json::array();
      for (const auto& [handle,id] : identities) {
        VmValueInfo info{};
        if (session->valueInfo(handle,info) && !info.alive && retired.insert(id).second)
          freed.push(Json::integer(id));
      }
      event.set("freed",std::move(freed));
    }
    event.set("after",delta(before,after));
    event.set("afterDepth",static_cast<uint32_t>(session->frameCount()));
    constexpr const char* names[] = {"Stepped","Yielded","Blocked","Finished","Faulted","Trapped"};
    event.set("result",names[static_cast<unsigned>(result)]);
    previous = std::move(after);
    bytes += static_cast<uint32_t>(event.text().size());
    events.push(std::move(event));
    ++captured;
  }
};

void run(const caldril::tools::ModuleGraph& graph, uint32_t limit, const std::string& filter, uint32_t gcEvery, Json& data) {
  FuncRef entry{};
  std::string error;
  if (!caldril::tools::findEntryFunction(graph, std::nullopt, entry, error)) {
    data.set("outcome",error);
    return;
  }
  Recorder recorder;
  recorder.filter = filter;
  VmHost host{};
  auto console = std::make_shared<Console>();
  host.services = std::make_shared<ServiceDirectory>();
  host.services->add(ServiceKind::Console, console, *reservedServiceContract(ServiceKind::Console));
  host.trace = [&](const VmStepInfo& step) { recorder.begin(step); };
  VmConfig config{};
  config.rootGrants.push_back({ServiceKind::Console,service_rights::kWrite});
  config.randomSeed = 1;
  config.gcAllocThreshold = gcEvery;
  data.set("gcEvery",gcEvery);
  config.rootBudget.maxHeapBytes = 64u * 1024u * 1024u;
  config.rootBudget.maxSingleAllocationBytes = 16u * 1024u * 1024u;
  auto session = VmSession::create(graph.loadResult.program,entry,config,host);
  recorder.session = &session;
  recorder.images = graph.loadResult.images;
  auto events = Json::array(), output = Json::array();
  std::string outcome = "Instruction limit reached";
  for (uint32_t i=0; i<limit; ++i) {
    VmStepInfo info{};
    const auto result = session.step(info);
    if (recorder.recording) recorder.end(info,result,events);
    if (!console->pending.empty()) {
      recorder.bytes += static_cast<uint32_t>(console->pending.size());
      auto line = Json::object();
      line.set("n",recorder.count);
      line.set("text",std::move(console->pending));
      console->pending.clear();
      output.push(std::move(line));
    }
    if (result == VmStepKind::Finished || result == VmStepKind::Faulted || result == VmStepKind::Trapped) {
      const auto final = session.run();
      outcome = final.trapped ? "Trap " + final.codeName + " · " + final.trapMsg :
        result == VmStepKind::Faulted ? "Faulted" : "Returned " + to_string(final.value);
      break;
    }
    // AWAIT can block one fiber while another is ready to run.
    if (result == VmStepKind::Blocked && !info.frameDepth) { outcome = "Blocked"; break; }
    if (recorder.bytes >= 8*1024*1024) { outcome = "Capture size limit reached"; break; }
  }
  data.set("events",std::move(events));
  data.set("console",std::move(output));
  data.set("outcome",outcome);
  data.set("count",recorder.count);
  data.set("filter",filter);
  data.set("clipped",recorder.clipped);
}
} // namespace

int main(int argc,char** argv) try {
  if (argc < 4 || argc > 6) {
    std::cerr << "usage: caldril-observe <input.rmod> <output.json> <instruction limit, 0 verifies only> [function substring] [allocations between collections]\n";
    return 2;
  }
  const std::string number = argv[3];
  uint32_t limit = 0;
  auto parsed = std::from_chars(number.data(),number.data()+number.size(),limit);
  if (parsed.ec != std::errc{} || parsed.ptr != number.data()+number.size() || limit > 20000) return 2;
  uint32_t gcEvery = 0;
  if (argc == 6) {
    const std::string value = argv[5];
    auto read = std::from_chars(value.data(),value.data()+value.size(),gcEvery);
    if (read.ec != std::errc{} || read.ptr != value.data()+value.size() || !gcEvery) return 2;
  }
  caldril::tools::ModuleGraph graph;
  std::string error;
  const bool loaded = caldril::tools::loadModuleGraph(argv[1],{},graph,error);
  auto data = Json::object(), functions = Json::array();
  data.set("loaded",loaded);
  uint32_t remaining = 40000;
  if (loaded) {
    uint32_t module = 0;
    for (const auto& image : graph.loadResult.images) describe(image,module++,functions,remaining);
    if (limit) run(graph,limit,argc >= 5 ? argv[4] : "",gcEvery,data);
  } else {
    data.set("error",error);
    std::vector<uint8_t> bytes;
    ModuleImage image;
    if (caldril::tools::readFileBytes(argv[1],bytes,error) && readModuleFile(bytes,image,&error))
      describe(image,0,functions,remaining);
  }
  data.set("limited",remaining == 0);
  data.set("functions",std::move(functions));
  std::ofstream file(argv[2],std::ios::binary);
  file << data.text();
  file.close();
  return file ? 0 : 1;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
