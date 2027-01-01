#pragma once

// A debugged program, as a front end sees it.
//
// This is everything the debugger knows that is not presentation: the line
// table it resolves a breakpoint through, the drives that advance the program
// by an instruction or a source line, the frames and slots of a stop, and the
// names a module's `.rdbg` sidecar gives its locals. The prompt (`caldril-debug`) and
// the Debug Adapter Protocol server both read it, so a stop means the same
// thing in an editor as it does at the prompt.
//
// Everything here goes through the Host ABI's debug verbs; nothing reaches
// into the machine.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "caldril/caldril_host.h"
#include "tools/host/debug_names.h"
#include "tools/host/debugger.h"
#include "tools/host/source_lines.h"

namespace caldril::host {

// Why a drive stopped.
enum class DebugStopReason : uint8_t {
  Stepped,     // A boundary was reached
  Breakpoint,  // A breakpoint names the instruction that has not yet run
  Blocked,     // Every fiber rests
  Exited,      // The program ended; see exitSummary()
  Error,       // The machine could not be driven
};

// Where something is, in source.
struct DebugLocation {
  bool known = false;
  std::string path;  // The document path the program was compiled with
  uint32_t line = 0;
  uint32_t column = 0;
};

// Where the program stands.
struct DebugStop {
  DebugStopReason reason{DebugStopReason::Stepped};
  uint32_t module = 0;
  uint32_t function = 0;
  uint32_t pc = 0;
  uint32_t opcode = 0;
  std::string opcodeName;
  int32_t fiber = 0;
  uint32_t depth = 0;
  DebugLocation location;
  // The breakpoint a stop answers to, when a front end set one there.
  uint32_t breakpointId = 0;
};

// One frame of the stopped fiber.
struct DebugFrame {
  uint32_t index = 0;
  uint32_t module = 0;
  uint32_t function = 0;
  uint32_t pc = 0;
  uint32_t resumePc = 0;
  std::string functionName;
  DebugLocation location;
};

// How a variable is read further, when it holds more than a number.
enum class DebugExpansion : uint8_t {
  None,        // A scalar: the rendered value is the whole of it
  Handle,      // An array's elements or an object's fields, read by handle
};

// How many elements or fields expanding a value yields at most. Neither this
// nor a shortened string hides anything a path into the value cannot read.
inline constexpr uint32_t kMaxDebugChildren = 512;

// One of a frame's slots, rendered.
struct DebugVariable {
  std::string name;   // The source's name, or `lN`/`rN` for an unnamed slot
  std::string type;   // The type the module declares, or its value kind
  std::string value;  // The value, read as that type
  bool named = false;
  LocalKind kind{LocalKind::Let};
  uint32_t slot = 0;

  // How a TypeScript value reads: what stands before its parts, such as the
  // class of an instance, whether a part's name is a map's key, and whether the
  // value shown is all there is to say on one line.
  std::string prefix;
  bool isMap = false;
  bool isRecord = false;  // A map that the source writes as an object
  bool isWhole = false;

  // What expanding it yields, and what to expand it through. A value with no
  // children reports a count of zero, and a front end shows no twisty.
  DebugExpansion expansion{DebugExpansion::None};
  uint32_t childCount = 0;
  // Whether the parts are an array's elements, numbered, rather than a
  // value's named fields. An editor pages through the one and not the other.
  bool indexed = false;
  int32_t handle = 0;      // Handle expansion: the value's own handle
};

// One breakpoint a front end set.
struct DebugBreakpoint {
  uint32_t id = 0;
  uint32_t module = 0;
  uint32_t function = 0;
  uint32_t pc = 0;
  std::string path;  // The document it was named through, when it was
  uint32_t line = 0;
  std::string where;  // How it reads back
};

// spec: VM-DIAG-009(4)
class DebugSession {
public:
  DebugSession(rill_machine* machine, DebuggerOptions options);

  // Read the program's line table, its local names, and the documents it was
  // compiled from. Safe to call once, before debugging begins.
  void index();

  // Put the machine into debugging. Nothing drives until this succeeds.
  bool begin();

  bool started() const { return startedValue; }
  bool ended() const { return endedValue; }
  int exitCode() const { return exitCodeValue; }
  const DebugStop& stop() const { return stopValue; }

  // How the program ended, once a drive reported that it had.
  const std::string& exitSummary() const { return exitSummaryValue; }
  bool exitTrapped() const { return exitTrappedValue; }

  // --- Drives ---
  //
  // Each runs the program and leaves stop() describing where it now stands. A
  // drive waits out a resting program: the debugger has nothing to decide
  // while every fiber rests, and the host services answer on their own
  // threads. A drive that ends the program reports Exited and fills the exit
  // summary.

  // Begin running, stopping at the first breakpoint.
  DebugStopReason start();
  DebugStopReason resume();
  DebugStopReason stepInstruction();
  // One source line: `over` runs a call out at full speed instead of
  // following it.
  DebugStopReason stepLine(bool over);
  // Run the frame the program stopped in out to its caller, which for an async
  // function is what awaits it.
  DebugStopReason finishFrame();
  bool canFinishFrame() const;

  // --- The stopped fiber ---
  //
  // A TypeScript program's stack leaves out the functions the compiler made to
  // run others, and goes on through each function that awaits the one before.

  size_t frameCount() const;
  std::optional<DebugFrame> frame(size_t index) const;
  std::vector<DebugVariable> locals(size_t frame) const;
  std::vector<DebugVariable> registers(size_t frame) const;
  // The top-level variables of the frame's source file that hold a value.
  std::vector<DebugVariable> moduleVariables(size_t frame) const;
  // One slot by the source's name for it, or by `lN` / `rN`, and optionally a
  // path into what it holds: `point.x`, `names[2]`, `board.rows[0].width`.
  std::optional<DebugVariable> variable(size_t frame, const std::string& request) const;
  // What a value holds: an array's elements or an object's fields. A scalar
  // has none, and a value too long to show in full stops at `maxChildren`.
  std::vector<DebugVariable> children(const DebugVariable& value) const;
  // A string's whole text, however long, for a front end that shows one.
  std::optional<std::string> stringValue(int32_t handle) const;
  std::string fullValue(const DebugVariable& value) const;
  std::string disassembly(uint32_t module, uint32_t function) const;

  // --- Breakpoints ---

  // `file:line`, a bare line in a document, or a function's name.
  std::optional<DebugBreakpoint> addBreakpoint(std::string_view request);
  // Every breakpoint a document carries, replacing the ones it had, which is
  // how an editor sets them. A line with no code is reported unresolved, as a
  // breakpoint whose id is zero.
  std::vector<std::optional<DebugBreakpoint>> setDocumentBreakpoints(
      const std::string& path, const std::vector<uint32_t>& lines);
  bool removeBreakpoint(uint32_t id);
  void clearBreakpoints();
  const std::vector<DebugBreakpoint>& breakpoints() const { return breakpointList; }

  // --- The program, as it describes itself ---

  std::string moduleName(uint32_t module) const;
  std::string functionModule(uint32_t module, uint32_t function) const;
  std::string functionName(uint32_t module, uint32_t function) const;
  // What the source calls it.
  std::string displayName(uint32_t module, uint32_t function) const;
  const std::vector<std::string>& documentPaths() const { return documents_; }
  SourceDocuments& sources() { return sourceDocuments; }
  bool hasNames() const { return !names.empty(); }
  bool moduleHasNames(uint32_t module) const;
  // The modules debugged without names, and why, a sentence each; a front end
  // shows them when the session begins.
  const std::vector<std::string>& nameProblems() const { return nameProblems_; }
  size_t moduleCount() const;
  const DebuggerOptions& settings() const { return options; }

  // The location a module's span points at, resolved through the document it
  // names.
  DebugLocation locate(uint32_t module, uint32_t sourceId, uint32_t offset) const;

private:
  // One position a breakpoint can name: a statement's first instruction.
  struct CodeLine {
    uint32_t module = 0;
    uint32_t function = 0;
    uint32_t pc = 0;
    uint32_t line = 0;
  };

  // Where a drive stops besides the end of the program and a breakpoint: where
  // a fiber is about to run an instruction with at most this many frames
  // (rill_debug_resume_to). Any instruction of any fiber is one step.
  struct UntilDepth {
    int32_t fiber;
    uint32_t depth;
  };
  static constexpr UntilDepth kNextInstruction{-1, UINT32_MAX};
  bool drive(std::optional<UntilDepth> until);
  // The fiber that waits for this one, or -1.
  int32_t awaiting(int32_t fiber) const;
  bool hasEnded(int32_t fiber) const;
  // Whether the last step ended the fiber it was in, or others run now.
  bool hasLeft(int32_t fiber) const { return stopValue.fiber != fiber || hasEnded(fiber); }
  // After that, go on to where the fiber runs again, or if it ended to what
  // waited for it. False when the program ended or stopped at a breakpoint.
  bool follow(int32_t& fiber, uint32_t depth, int32_t waiter);
  // Step until the program stands in the source.
  DebugStopReason stepIntoSource();
  bool inSource() const;
  const FunctionNames* recordOf(uint32_t module, uint32_t function) const;
  bool isHidden(uint32_t module, uint32_t function) const;
  bool hasSource(uint32_t module, uint32_t function) const;
  // The frames the stack shows, each by its fiber and its place there.
  struct FramePlace {
    int32_t fiber;
    size_t index;
  };
  const std::vector<FramePlace>& stack() const;
  // Point the machine's frame verbs at a shown frame's fiber: its place there.
  std::optional<size_t> placeOf(size_t frame) const;
  void collectExit();
  std::string sourcePath(uint32_t module, uint32_t sourceId) const;
  // What the program's source calls an absent reference. 4 is null. 0 is
  // undefined in TypeScript, and null in Caldril, which has the one.
  const char* absentText(int32_t handle) const;
  const DebugBreakpoint* breakpointAt(uint32_t module, uint32_t function, uint32_t pc) const;
  bool atUserBreakpoint() const;
  // The line, and the document it was found in.
  struct ResolvedLine {
    CodeLine line;
    std::string path;
  };

  std::optional<ResolvedLine> resolveLine(const std::string& path, uint32_t line) const;
  std::optional<CodeLine> resolveFunction(std::string_view name) const;
  DebugBreakpoint record(const CodeLine& line, const std::string& path);
  void loadNames();
  const std::vector<LocalName>& namesOf(uint32_t module, uint32_t function) const;
  std::optional<DebugVariable> slotVariable(size_t frame, rill_debug_slot_kind kind, uint32_t slot,
                                            std::string name,
                                            const std::string& declared = {}) const;
  std::optional<DebugVariable> namedVariable(size_t frame, const LocalName& local) const;
  std::vector<DebugVariable> slots(size_t frame, rill_debug_slot_kind kind) const;
  // Render one slot: its declared type, its value, and how it expands. A
  // value shown on its own also gets a look at what it holds; the parts of
  // one do not, so a preview never walks a whole graph.
  DebugVariable describe(const rill_debug_value_slot& slot, std::string name,
                         bool withPreview = true, const std::string& declared = {}) const;
  DebugVariable describeSlot(const rill_debug_value_slot& slot, std::string name) const;
  std::string typeName(uint32_t typeId) const;
  // A string on one line, cut where it is long.
  std::string stringPreview(int32_t handle, uint32_t length) const;
  std::vector<DebugVariable> childrenOf(const DebugVariable& value, bool withPreview) const;

  // --- A TypeScript program's values (debug_typescript.cpp) ---

  DebugVariable describeTypeScript(const rill_debug_value_slot& slot, std::string name,
                                   bool withPreview, const std::string& declared) const;
  std::vector<DebugVariable> typeScriptParts(const DebugVariable& value, bool withPreview) const;
  std::vector<DebugVariable> byteParts(int32_t handle, const rill_debug_bytes& bytes) const;
  std::vector<DebugVariable> tableParts(const DebugVariable& table, const std::string& type,
                                        bool withPreview) const;
  std::vector<DebugVariable> promiseParts(int32_t handle, const std::string& type, bool withPreview) const;
  DebugVariable textMember(std::string name, std::string value) const;
  // An object's field by its place, with has_type 0 where there is none, and by
  // the name the `.rdbg` file gives it.
  rill_debug_value_slot fieldAt(int32_t handle, uint32_t ordinal) const;
  std::optional<rill_debug_value_slot> memberOf(int32_t handle, const std::string& type,
                                                std::string_view name) const;
  // The first few of a value's parts, on one line.
  std::string preview(const DebugVariable& value) const;
  // What the source called one field of a named type.
  std::string fieldName(const std::string& typeName, uint32_t ordinal) const;
  // A frame slot, read as the value verbs report one.
  rill_debug_value_slot valueSlotOf(const rill_debug_slot& slot, size_t frame,
                                    rill_debug_slot_kind kind, uint32_t index) const;
  // One step of a path: `.name` or `[index]` from a value already read.
  std::optional<DebugVariable> step(const DebugVariable& value,
                                    std::string_view selector) const;

  rill_machine* machine;
  DebuggerOptions options;
  // The document cache is not program state: reading a line to resolve a
  // location leaves the session as it was.
  mutable SourceDocuments sourceDocuments;
  DebugNames names;
  std::vector<std::string> nameProblems_;

  std::map<std::string, std::vector<CodeLine>> linesByPath;  // By line, then pc
  std::vector<std::string> documents_;
  bool isTypeScript = false;  // The program module's source

  bool startedValue = false;
  bool endedValue = false;
  int exitCodeValue = 0;
  bool exitTrappedValue = false;
  std::string exitSummaryValue;
  DebugStop stopValue;
  uint32_t stopSpanStart = 0;  // The source of the instruction it stands on
  uint32_t stopSpanEnd = 0;
  mutable std::optional<std::vector<FramePlace>> stackValue;  // Of this stop
  mutable std::map<std::pair<uint32_t, uint32_t>, const FunctionNames*> records;

  std::vector<DebugBreakpoint> breakpointList;
  uint32_t nextBreakpointId = 1;
};

// The file name of a path, which is how a location reads back to a person.
std::string fileNameOf(const std::string& path);

// A whole number, or nothing when the text is not one.
std::optional<uint32_t> parseNumber(std::string_view text);

}  // namespace caldril::host
