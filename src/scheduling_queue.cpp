#include "ksim/scheduling_queue.hpp"

#include <algorithm>
#include <tuple>

namespace ksim {

SchedulingQueue::SchedulingQueue(const ClusterState& state, BackoffConfig config) : state_(state), config_(config) {}

void SchedulingQueue::add(PodId pod) { active_.push_back(pod); }

std::vector<PodId> SchedulingQueue::pop_ready(SimTime now) {
  std::vector<PodId> ready = std::move(active_);
  active_.clear();
  auto end = backoff_.upper_bound(now);
  for (auto it = backoff_.begin(); it != end; ++it) ready.push_back(it->second);
  backoff_.erase(backoff_.begin(), end);

  std::sort(ready.begin(), ready.end(), [this](PodId a, PodId b) {
    const Pod& pa = state_.pod(a);
    const Pod& pb = state_.pod(b);
    // Higher priority first, then FIFO by arrival, then id for a total order.
    return std::tuple(-pa.priority, pa.arrival_ms, a) < std::tuple(-pb.priority, pb.arrival_ms, b);
  });
  return ready;
}

void SchedulingQueue::mark_unschedulable(PodId pod) {
  ++attempts_[pod];
  unschedulable_.insert(pod);
}

void SchedulingQueue::retry_later(PodId pod, SimTime now) { backoff_.emplace(now + backoff_delay(++attempts_[pod]), pod); }

void SchedulingQueue::remove(PodId pod) {
  std::erase(active_, pod);
  if (attempts_.erase(pod) == 0) return;  // never failed, so it is in neither of the others
  unschedulable_.erase(pod);
  std::erase_if(backoff_, [pod](const auto& entry) { return entry.second == pod; });
}

void SchedulingQueue::on_cluster_change(SimTime now) {
  for (PodId pod : unschedulable_) backoff_.emplace(now + backoff_delay(attempts_[pod]), pod);
  unschedulable_.clear();
}

void SchedulingQueue::activate_waiting() {
  active_.insert(active_.end(), unschedulable_.begin(), unschedulable_.end());
  for (const auto& entry : backoff_) active_.push_back(entry.second);
  unschedulable_.clear();
  backoff_.clear();
}

std::optional<SimTime> SchedulingQueue::next_backoff_ready() const {
  if (backoff_.empty()) return std::nullopt;
  return backoff_.begin()->first;
}

SimTime SchedulingQueue::backoff_delay(std::uint32_t attempts) const {
  const std::uint32_t doublings = attempts == 0 ? 0 : attempts - 1;
  if (doublings >= 40) return config_.max_ms;  // avoid shifting past 64 bits
  return std::min(config_.initial_ms << doublings, config_.max_ms);
}

}  // namespace ksim
