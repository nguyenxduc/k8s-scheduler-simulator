#include "ksim/event_queue.hpp"

#include <tuple>

namespace ksim {

bool EventQueue::Later::operator()(const Event& a, const Event& b) const {
  // std::priority_queue is a max-heap, so "a comes later" puts the earliest event on top.
  return std::tie(a.time, a.type, a.seq) > std::tie(b.time, b.type, b.seq);
}

void EventQueue::push(SimTime time, EventType type, std::uint32_t target, std::uint32_t generation) {
  heap_.push(Event{time, type, target, generation, next_seq_++});
}

Event EventQueue::pop() {
  Event e = heap_.top();
  heap_.pop();
  return e;
}

}  // namespace ksim
