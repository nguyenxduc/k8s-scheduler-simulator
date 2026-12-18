#pragma once

#include "ksim/cluster_state.hpp"

#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace ksim {

struct BackoffConfig {
  SimTime initial_ms = 1000;
  SimTime max_ms = 10000;
};

// Mirrors kube-scheduler's three queues:
//  - active: ready to be tried now;
//  - backoff: failed before, waiting out an exponential delay so a pod that keeps failing
//    does not hog every scheduling cycle;
//  - unschedulable: failed and parked until the cluster changes, since retrying against
//    an unchanged cluster cannot succeed.
class SchedulingQueue {
 public:
  SchedulingQueue(const ClusterState& state, BackoffConfig config);

  void add(PodId pod);
  // Active pods plus backoff pods whose delay has passed, ordered (priority desc, arrival asc, id asc).
  std::vector<PodId> pop_ready(SimTime now);
  void mark_unschedulable(PodId pod);
  // Moves every unschedulable pod to backoff, ready at now + backoff(attempts).
  void on_cluster_change(SimTime now);

  std::optional<SimTime> next_backoff_ready() const;
  std::size_t unschedulable_count() const { return unschedulable_.size(); }
  std::vector<PodId> unschedulable() const { return {unschedulable_.begin(), unschedulable_.end()}; }
  std::size_t pending_count() const { return active_.size() + backoff_.size() + unschedulable_.size(); }

 private:
  SimTime backoff_delay(std::uint32_t attempts) const;

  const ClusterState& state_;
  BackoffConfig config_;
  std::vector<PodId> active_;
  std::multimap<SimTime, PodId> backoff_;
  std::set<PodId> unschedulable_;
  std::unordered_map<PodId, std::uint32_t> attempts_;
};

}  // namespace ksim
