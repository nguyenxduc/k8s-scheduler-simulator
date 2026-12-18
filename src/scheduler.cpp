#include "ksim/scheduler.hpp"

#include "ksim/plugins.hpp"
#include "ksim/preemption.hpp"

#include "ksim/packing.hpp"
#include "ksim/thread_pool.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <tuple>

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
  std::vector<std::size_t> order(pods.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  if (config_.placement == "ffd-batch") {
    // First-fit decreasing over the whole batch: big pods first leave fewer unusable holes.
    // Priority still comes first, so a big low-priority pod never jumps a high-priority one.
    Resources reference;
    for (const NodeType& t : state_.types()) {
      reference.cpu_m = std::max(reference.cpu_m, t.allocatable.cpu_m);
      reference.mem_mib = std::max(reference.mem_mib, t.allocatable.mem_mib);
    }
    auto share = [&](const Pod& p) {
      return reference.cpu_m > 0 ? dominant_share_permille(p.requests, reference) : std::int64_t{0};
    };
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
      const Pod& pa = state_.pod(pods[a]);
      const Pod& pb = state_.pod(pods[b]);
      return std::tuple(-pa.priority, -share(pa), pods[a]) < std::tuple(-pb.priority, -share(pb), pods[b]);
    });
  }
  std::vector<ScheduleResult> results(pods.size());
  for (std::size_t i : order) results[i] = schedule_one(pods[i], now);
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
  // ffd-batch orders the batch in schedule_batch, then places each pod first-fit.
  if (config_.placement == "first-fit" || config_.placement == "ffd-batch") return select_first_fit(pod);
  if (config_.placement == "best-fit") return select_best_fit(pod);
  return select_scored(pod);  // kube-default
}

std::optional<NodeId> Scheduler::select_scored(const Pod& pod) const {
  // percentageOfNodesToScore: on big clusters, stop after enough feasible nodes. Trades
  // placement quality for latency; the floor of 100 keeps small clusters exact.
  std::size_t limit = std::numeric_limits<std::size_t>::max();
  if (config_.sample_percent < 100) {
    limit = std::max<std::size_t>(100, state_.alive_node_count() * static_cast<std::size_t>(config_.sample_percent) / 100);
  }
  std::optional<NodeId> best;
  std::int64_t best_score = std::numeric_limits<std::int64_t>::min();
  auto consider = [&](NodeId n, std::int64_t score) {
    if (score > best_score) {  // ascending id: strict '>' keeps the lowest id on ties
      best_score = score;
      best = n;
    }
  };

  constexpr std::size_t kParallelThreshold = 64;  // below this, thread hand-off costs more than it saves
  if (pool_ != nullptr && pool_->size() > 1 && state_.alive_node_count() >= kParallelThreshold) {
    // Each thread filters and scores a contiguous range of node ids into per-node slots;
    // then one sequential reduce in id order applies the sampling limit. passes_all_filters
    // includes the alive and resource checks the node search would prune with, so this
    // visits the same nodes in the same order as the sequential path: identical answer for
    // any thread count. The tree walk is skipped here because it is serial, and a parallel
    // scan of cheap resource checks costs less than walking the tree to every leaf.
    const std::size_t n = state_.node_count();
    std::vector<std::uint8_t> pass(n);
    std::vector<std::int64_t> score(n);
    pool_->parallel_for(n, [&](std::size_t begin, std::size_t end) {
      for (std::size_t i = begin; i < end; ++i) {
        const auto id = static_cast<NodeId>(i);
        pass[i] = passes_all_filters(state_, pod, id) ? 1 : 0;
        if (pass[i]) score[i] = weighted_score(state_, pod, id, config_.score_weights);
      }
    });
    std::size_t taken = 0;
    for (std::size_t i = 0; i < n && taken < limit; ++i) {
      if (!pass[i]) continue;
      ++taken;
      consider(static_cast<NodeId>(i), score[i]);
    }
    return best;
  }

  std::size_t taken = 0;
  search_.for_each_fit(pod.requests, [&](NodeId n) {
    if (!passes_all_filters(state_, pod, n)) return true;
    consider(n, weighted_score(state_, pod, n, config_.score_weights));
    return ++taken < limit;
  });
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
