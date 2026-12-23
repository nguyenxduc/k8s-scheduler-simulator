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
  // A failure the cluster will not signal the end of (a refused bind): waits out its own backoff.
  void retry_later(PodId pod, SimTime now);
  // Takes the pod out of every queue and forgets its failures.
  void remove(PodId pod);
  // Moves every unschedulable pod to backoff, ready at now + backoff(attempts).
  void on_cluster_change(SimTime now);
  // Moves every waiting pod (unschedulable or in backoff) to active, skipping backoff. Used
  // after a scale-up: the new nodes were bought for these pods, and an empty node that outlives
  // no backoff would be removed as idle before they retry.
  void activate_waiting();

  std::optional<SimTime> next_backoff_ready() const;
  std::size_t active_count() const { return active_.size(); }
  std::size_t backoff_count() const { return backoff_.size(); }
  std::size_t unschedulable_count() const { return unschedulable_.size(); }
  std::vector<PodId> unschedulable() const { return {unschedulable_.begin(), unschedulable_.end()}; }
  // Pods that have failed at least once: unschedulable plus those in backoff after a change.
  std::vector<PodId> waiting() const {
    std::vector<PodId> out(unschedulable_.begin(), unschedulable_.end());
    for (const auto& entry : backoff_) out.push_back(entry.second);
    return out;
  }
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
