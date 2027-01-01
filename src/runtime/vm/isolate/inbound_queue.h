// Inbound Queue - Header
//
// Thread-safe MPSC (multi-producer, single-consumer) queue for cross-isolate
// message passing. Each isolate has one inbound queue that receives messages
// from other isolates.
//
// Design:
// - Simple mutex + condition_variable implementation (optimize later if needed)
// - Sender enqueues and signals CV
// - Receiver drains without blocking isolate thread
// - Can block-wait until messages arrive or deadline expires

#pragma once
#include <algorithm>
#include "isolate_types.h"
#include "runtime/vm/work_meter.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace caldril::vm {

// InboundQueue: Thread-safe queue for messages entering an isolate
//
// Thread Safety:
// - push() can be called from any thread (multiple producers)
// - drain(), waitForWork(), hasWork() should only be called from isolate thread
//   (single consumer)
class InboundQueue {
public:
  InboundQueue() = default;

  // Non-copyable, non-movable (contains mutex)
  InboundQueue(const InboundQueue&) = delete;
  InboundQueue& operator=(const InboundQueue&) = delete;
  InboundQueue(InboundQueue&&) = delete;
  InboundQueue& operator=(InboundQueue&&) = delete;

  // Push a message into the queue (thread-safe)
  // Notifies any waiting consumer
  // spec: VM-PORT-003(1)
  void push(Message msg) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      queue_.push_back(std::move(msg));
    }
    cv_.notify_one();
  }

  // Drain all currently queued messages into the output vector (no blocking)
  // Clears the internal queue
  void drain(std::vector<Message>& out) {
    std::lock_guard<std::mutex> lock(mu_);
    out.reserve(out.size() + queue_.size());
    for (auto& msg : queue_) {
      out.push_back(std::move(msg));
    }
    queue_.clear();
  }

  // Release queued messages outside the queue lock, without allocating.
  void discardAll() {
    std::vector<Message> discarded;
    std::lock_guard<std::mutex> lock(mu_);
    discarded.swap(queue_);
  }

  // Block until at least one message arrives OR deadline is reached
  // Returns true if messages are likely available, false if timed out
  bool waitForWork(std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mu_);
    if (!queue_.empty()) {
      return true;
    }
    const auto observedWake = wakeGeneration_;
    return cv_.wait_until(lock, deadline, [this, observedWake] {
      return !queue_.empty() || wakeGeneration_ != observedWake;
    });
  }

  // Block until at least one message arrives OR timeout expires
  // Returns true if messages are likely available, false if timed out
  template <typename Rep, typename Period>
  bool waitForWork(std::chrono::duration<Rep, Period> timeout) {
    return waitForWork(std::chrono::steady_clock::now() + timeout);
  }

  // Wait without periodic polling until either a message arrives or an
  // explicit scheduler/cancellation wake is published.
  bool waitForWorkOrWake() {
    std::unique_lock<std::mutex> lock(mu_);
    if (!queue_.empty())
      return true;
    const auto observedWake = wakeGeneration_;
    cv_.wait(lock, [this, observedWake] {
      return !queue_.empty() || wakeGeneration_ != observedWake;
    });
    return !queue_.empty();
  }

  void discard(PortId port) {
    std::lock_guard<std::mutex> lock(mu_);
    std::erase_if(queue_, [port](const Message& message) {
      metering::visitGraphNode();
      if (message.dest != port)
        return false;
      metering::work(message.caps.size());
      return true;
    });
  }

  // Check if there are messages without blocking
  bool hasWork() const {
    std::lock_guard<std::mutex> lock(mu_);
    return !queue_.empty();
  }

  // Get current queue size (for debugging/stats)
  size_t size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_.size();
  }

  // Wake up any threads waiting on waitForWork() without adding a message
  // Useful for shutdown signaling
  // spec: VM-ISO-007(1)
  void wakeAll() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++wakeGeneration_;
    }
    cv_.notify_all();
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<Message> queue_;
  uint64_t wakeGeneration_ = 0;
};

}  // namespace caldril::vm
