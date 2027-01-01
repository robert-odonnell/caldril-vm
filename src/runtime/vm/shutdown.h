// Shutdown Signal - Header
//
// A host's request to stop a running execution. Requesting shutdown
// cooperatively cancels the root isolate, which cancels its descendants; the
// execution then ends as cancelled. A second request also ends the host requests
// that cleanup waits on. Thread-safe: any thread may request it, before or
// during the run.

#pragma once
#include <memory>
#include <mutex>

namespace caldril::vm {

class Isolate;
class IsolateRegistry;

// spec: VM-MACH-008(2)
class ShutdownSignal {
public:
  void request();
  bool requested() const;

  // The execution's root isolate, attached for the length of the run, and its
  // isolates. The isolates stay reachable after detach, because the run still
  // waits for the cleanup of the root's descendants then.
  void attach(const std::shared_ptr<Isolate>& root,
              const std::shared_ptr<IsolateRegistry>& isolates);
  void detach();

private:
  mutable std::mutex mu_;
  bool requested_ = false;
  bool repeated_ = false;
  std::weak_ptr<Isolate> root_;
  std::weak_ptr<IsolateRegistry> isolates_;
};

}  // namespace caldril::vm
