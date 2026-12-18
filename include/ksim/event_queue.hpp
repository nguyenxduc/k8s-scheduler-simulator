#pragma once

#include "ksim/types.hpp"

#include <cstdint>
#include <queue>
#include <vector>

namespace ksim {

// Declaration order is the processing order at equal time: freed capacity (fail, finish)
// and new capacity (add) are visible before arrivals at the same millisecond are scheduled.
enum class EventType : std::uint8_t {
  NodeFail,
  NodeAdd,
  PodFinish,
  NodeIdleCheck,
  PodArrival,
  SchedulingCycle,
  AutoscalerTick,
};

struct Event {
  SimTime time = 0;
  EventType type = EventType::PodArrival;
  std::uint32_t target = 0;      // pod id, node id, or (NodeAdd) type index
  std::uint32_t generation = 0;  // pod/node generation when scheduled; stale events are ignored
  std::uint64_t seq = 0;         // push order: the final tie-break that makes ordering total
};

// Binary min-heap on (time, type, seq). A total order is what makes the simulation
// deterministic: two runs pop exactly the same sequence.
class EventQueue {
 public:
  void push(SimTime time, EventType type, std::uint32_t target, std::uint32_t generation = 0);
  Event pop();
  const Event& top() const { return heap_.top(); }
  bool empty() const { return heap_.empty(); }
  std::size_t size() const { return heap_.size(); }

 private:
  struct Later {
    bool operator()(const Event& a, const Event& b) const;
  };
  std::priority_queue<Event, std::vector<Event>, Later> heap_;
  std::uint64_t next_seq_ = 0;
};

}  // namespace ksim
