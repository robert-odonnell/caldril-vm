#include "runtime/vm/isolate/execution_context.h"

#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

#if !defined(RILL_VM_SINGLE_THREADED)
#include <thread>
#endif

namespace caldril::vm {

namespace {

#if !defined(RILL_VM_SINGLE_THREADED)

// One OS thread per live isolate. The thread is detached from the provider's
// bookkeeping only at reclaim, which the isolate calls once its execution has
// ended, so a machine that tears down while a child is still finishing still
// has the thread to join.
class ThreadExecutionContexts final : public IExecutionContexts {
public:
  ~ThreadExecutionContexts() override {
    // Nothing should be left, but an exceptional teardown must not leave a
    // thread using state that is going away.
    // Even an empty std::map can allocate a sentinel on MSVC. Drain the
    // existing map without allocating and never hold the lock across join.
    for (;;) {
      std::thread thread;
      {
        const std::lock_guard lock(mutex);
        if (threads.empty())
          break;
        const auto entry = threads.begin();
        thread = std::move(entry->second);
        threads.erase(entry);
      }
      if (thread.joinable())
        thread.join();
    }
  }

  ContextStart start(IsolateId isolate, std::function<void()> body) override {
    std::thread started(std::move(body));
    const std::lock_guard lock(mutex);
    threads.emplace(isolate, std::move(started));
    return ContextStart::Started;
  }

  void reclaim(IsolateId isolate) override {
    std::thread finished;
    {
      const std::lock_guard lock(mutex);
      const auto entry = threads.find(isolate);
      if (entry == threads.end())
        return;
      finished = std::move(entry->second);
      threads.erase(entry);
    }
    if (finished.joinable())
      finished.join();
  }


private:
  mutable std::mutex mutex;
  std::map<IsolateId, std::thread> threads;
};

#endif

// A provider with nothing to give.
class RefusingExecutionContexts final : public IExecutionContexts {
public:
  explicit RefusingExecutionContexts(std::string reason) : reason(std::move(reason)) {}

  ContextStart start(IsolateId, std::function<void()>) override {
    return ContextStart::Refused;
  }

  void reclaim(IsolateId) override {}


  const std::string& refusal() const { return reason; }

private:
  std::string reason;
};

} // namespace

std::shared_ptr<IExecutionContexts> makeThreadExecutionContexts() {
#if defined(RILL_VM_SINGLE_THREADED)
  return makeRefusingExecutionContexts(
      "this runtime was built without threads");
#else
  return std::make_shared<ThreadExecutionContexts>();
#endif
}

namespace {

// Nothing to allocate: the machine already owns the only context there is.
class MachineDrivenExecutionContexts final : public IExecutionContexts {
public:
  ContextStart start(IsolateId, std::function<void()>) override {
    return ContextStart::Deferred;
  }

  void reclaim(IsolateId) override {}

  ContextStart planStepShare(IsolateId, uint64_t&) override {
    return ContextStart::Deferred;
  }
};

} // namespace

std::shared_ptr<IExecutionContexts> makeMachineDrivenExecutionContexts() {
  return std::make_shared<MachineDrivenExecutionContexts>();
}

std::shared_ptr<IExecutionContexts> makeRefusingExecutionContexts(std::string reason) {
  return std::make_shared<RefusingExecutionContexts>(std::move(reason));
}

std::shared_ptr<IExecutionContexts> defaultExecutionContexts() {
  static const std::shared_ptr<IExecutionContexts> contexts =
      makeThreadExecutionContexts();
  return contexts;
}

} // namespace caldril::vm
