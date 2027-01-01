// Shutdown Signal - Implementation

#include "runtime/vm/shutdown.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"

namespace caldril::vm {

// spec: HOST-NATIVE-004(1), HOST-NATIVE-004(2), VM-MACH-008(2)
void ShutdownSignal::request() {
  std::shared_ptr<Isolate> root;
  std::shared_ptr<IsolateRegistry> isolates;
  {
    std::lock_guard<std::mutex> lock(mu_);
    repeated_ = requested_;
    requested_ = true;
    root = root_.lock();
    if (repeated_)
      isolates = isolates_.lock();
  }
  if (root)
    root->requestCancel();
  if (isolates)
    isolates->endCleanupRequests();
}

bool ShutdownSignal::requested() const {
  std::lock_guard<std::mutex> lock(mu_);
  return requested_;
}

// spec: HOST-NATIVE-004(5)
void ShutdownSignal::attach(const std::shared_ptr<Isolate>& root,
                            const std::shared_ptr<IsolateRegistry>& isolates) {
  bool cancel = false;
  bool endCleanup = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    root_ = root;
    isolates_ = isolates;
    cancel = requested_;
    endCleanup = repeated_;
  }
  if (cancel && root)
    root->requestCancel();
  if (endCleanup && isolates)
    isolates->endCleanupRequests();
}

void ShutdownSignal::detach() {
  std::lock_guard<std::mutex> lock(mu_);
  root_.reset();
}

}  // namespace caldril::vm
