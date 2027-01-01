#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <vector>

#include "runtime/vm/work_meter.h"

namespace caldril::vm {

// The ids of an isolate's runnable fibers, in two first-in-first-out classes
// (VM-FIBER-001(2)). A job continues work the program's own completions made
// ready: a join, an await, a reaction, a turn. A task is new work, a yield, or
// something from outside: a timer, a port, a host request, an isolate, a
// cancellation. Every job runs before the next task.
class ReadyQueue {
  friend class MachineImage;
public:
  // A place in the queue, counted from the head of its class.
  struct Position {
    bool job = false;
    std::size_t index = 0;
  };

  ReadyQueue() = default;
  ReadyQueue(std::initializer_list<int32_t> taskIds) : tasks_(taskIds) {}

  void addJob(int32_t id) { jobs_.push_back(id); }
  void addTask(int32_t id) { tasks_.push_back(id); }

  // The next fiber to run, whichever class it came from.
  void addFirst(int32_t id) { jobs_.push_front(id); }
  // Directly behind the fiber that addFirst last placed.
  void addSecond(int32_t id) { jobs_.insert(std::next(jobs_.begin()), id); }

  bool hasJobs() const { return !jobs_.empty(); }
  bool empty() const { return jobs_.empty() && tasks_.empty(); }
  std::size_t size() const { return jobs_.size() + tasks_.size(); }

  std::optional<Position> first() const {
    if (empty())
      return std::nullopt;
    return Position{hasJobs(), 0};
  }

  // The first fiber, in the order they would run, that `matches` accepts.
  template <class Matches>
  std::optional<Position> find(Matches&& matches) const {
    for (const bool job : {true, false}) {
      const auto& ids = job ? jobs_ : tasks_;
      const auto found = std::find_if(ids.begin(), ids.end(), matches);
      if (found != ids.end())
        return Position{job, static_cast<std::size_t>(found - ids.begin())};
    }
    return std::nullopt;
  }

  int32_t take(Position position) {
    auto& ids = position.job ? jobs_ : tasks_;
    const auto entry = ids.begin() + static_cast<std::ptrdiff_t>(position.index);
    const auto id = *entry;
    ids.erase(entry);
    return id;
  }

  // Moves the head to `position`, as if it had never been taken from there.
  void returnFirstTo(Position position) {
    const auto id = take({true, 0});
    auto& ids = position.job ? jobs_ : tasks_;
    ids.insert(ids.begin() + static_cast<std::ptrdiff_t>(position.index), id);
  }

  // Removes a task, searching from the tail, where a spawn has just put it.
  bool removeTask(int32_t id) {
    for (auto entry = tasks_.end(); entry != tasks_.begin();) {
      --entry;
      metering::visitGraphNode();
      if (*entry == id) {
        tasks_.erase(entry);
        return true;
      }
    }
    return false;
  }

  // Removes a job, searching from the head, where a handoff has put it.
  bool removeJob(int32_t id) {
    for (auto entry = jobs_.begin(); entry != jobs_.end(); ++entry) {
      metering::visitGraphNode();
      if (*entry == id) {
        jobs_.erase(entry);
        return true;
      }
    }
    return false;
  }

  // Every id in the order they would run, for tests.
  std::vector<int32_t> ids() const {
    std::vector<int32_t> all(jobs_.begin(), jobs_.end());
    all.insert(all.end(), tasks_.begin(), tasks_.end());
    return all;
  }

private:
  std::deque<int32_t> jobs_;
  std::deque<int32_t> tasks_;
};

} // namespace caldril::vm
