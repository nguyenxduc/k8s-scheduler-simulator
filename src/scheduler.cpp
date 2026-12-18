#include "ksim/scheduler.hpp"

#include "ksim/plugins.hpp"
#include "ksim/preemption.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace ksim {

Scheduler::Scheduler(ClusterState& state, StrategyConfig config, NodeSearch& search, ThreadPool* pool)
    : state_(state), config_(std::move(config)), search_(search), pool_(pool) {}

ScheduleResult Scheduler::schedule_one(PodId pod, SimTime now) {
  const auto start = std::chrono::steady_clock::now();
  ScheduleResult result = decide(pod, now);
  if (observer_) observer_(std::chrono::steady_clock::now() - start);
  return result;
}

std::vector<ScheduleResult> Scheduler::schedule_batch(std::span<const PodId> pods, SimTime now) {
  if (config_.placement == "ffd-batch") throw std::logic_error("ffd-batch: not implemented");
  std::vector<ScheduleResult> results;
  results.reserve(pods.size());
  for (PodId p : pods) results.push_back(schedule_one(p, now));
  return results;
}

ScheduleResult Scheduler::decide(PodId pod_id, SimTime now) {
  ScheduleResult result;
  const Pod& pod = state_.pod(pod_id);
  if (auto node = select_node(pod)) {
    state_.bind(pod_id, *node, now);
    result.node = node;
    return result;
  }
  if (config_.preemption == "none") return result;

  // PostFilter: only nodes that pass every non-resource filter can be helped by evicting pods.
  std::vector<NodeId> candidates;
  for (NodeId n = 0; n < state_.node_count(); ++n) {
    if (passes_non_resource_filters(state_, pod, n)) candidates.push_back(n);
  }
  auto plan = plan_preemption(state_, pod, config_.preemption, config_.dp, candidates, result.dp_fallback);
  if (!plan) return result;
  // Simplification vs kube-scheduler: victims leave immediately (no graceful termination)
  // and the preemptor binds in the same decision.
  for (PodId victim : plan->victims) state_.unbind(victim);
  state_.bind(pod_id, plan->node, now);
  result.node = plan->node;
  result.preempted = std::move(plan->victims);
  return result;
}

std::optional<NodeId> Scheduler::select_node(const Pod& pod) const {
  if (config_.placement == "first-fit") return select_first_fit(pod);
  if (config_.placement == "best-fit") return select_best_fit(pod);
  return select_scored(pod);  // kube-default (ffd-batch places each pod first-fit; see schedule_batch)
}

std::optional<NodeId> Scheduler::select_scored(const Pod& pod) const {
  // percentageOfNodesToScore: on big clusters, stop after enough feasible nodes. Trades
  // placement quality for latency; the floor of 100 keeps small clusters exact.
  std::size_t limit = std::numeric_limits<std::size_t>::max();
  if (config_.sample_percent < 100) {
    limit = std::max<std::size_t>(100, state_.alive_node_count() * static_cast<std::size_t>(config_.sample_percent) / 100);
  }
  std::vector<NodeId> feasible;
  search_.for_each_fit(pod.requests, [&](NodeId n) {
    if (passes_all_filters(state_, pod, n)) feasible.push_back(n);
    return feasible.size() < limit;
  });

  std::optional<NodeId> best;
  std::int64_t best_score = std::numeric_limits<std::int64_t>::min();
  for (NodeId n : feasible) {  // ascending id: strict '>' keeps the lowest id on ties
    const std::int64_t score = weighted_score(state_, pod, n, config_.score_weights);
    if (score > best_score) {
      best_score = score;
      best = n;
    }
  }
  return best;
}

std::optional<NodeId> Scheduler::select_first_fit(const Pod& pod) const {
  std::optional<NodeId> found;
  search_.for_each_fit(pod.requests, [&](NodeId n) {
    if (!passes_all_filters(state_, pod, n)) return true;
    found = n;
    return false;
  });
  return found;
}

std::optional<NodeId> Scheduler::select_best_fit(const Pod& pod) const {
  // Tightest fit: smallest leftover in the dominant (most-left-over) dimension, in permille
  // of the node's size so CPU and memory are comparable.
  std::optional<NodeId> best;
  std::int64_t best_left = std::numeric_limits<std::int64_t>::max();
  search_.for_each_fit(pod.requests, [&](NodeId n) {
    if (!passes_all_filters(state_, pod, n)) return true;
    const Node& node = state_.node(n);
    const Resources after = state_.free(n) - pod.requests;
    const std::int64_t left = std::max(after.cpu_m * 1000 / node.allocatable.cpu_m,
                                       after.mem_mib * 1000 / node.allocatable.mem_mib);
    if (left < best_left) {
      best_left = left;
      best = n;
    }
    return true;
  });
  return best;
}

}  // namespace ksim
