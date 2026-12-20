#include "ksim/scheduler.hpp"

#include "ksim/plugins.hpp"
#include "ksim/preemption.hpp"

#include "ksim/packing.hpp"
#include "ksim/thread_pool.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <string>
#include <tuple>

namespace ksim {

namespace {

// Leftover in the dominant (most-left-over) dimension after placing the pod, in permille of the node.
std::int64_t best_fit_left(const ClusterState& state, const Pod& pod, NodeId n) {
  const Node& node = state.node(n);
  const Resources after = state.free(n) - pod.requests;
  return std::max(permille(after.cpu_m, node.allocatable.cpu_m), permille(after.mem_mib, node.allocatable.mem_mib));
}

// Every field the filters, scores and preemption read from the incoming pod.
bool same_scheduling_inputs(const Pod& a, const Pod& b) {
  return a.requests == b.requests && a.priority == b.priority && a.node_selector == b.node_selector &&
         a.tolerations == b.tolerations && a.anti_affinity == b.anti_affinity;
}

std::string res_text(Resources r) { return std::to_string(r.cpu_m) + "m CPU / " + std::to_string(r.mem_mib) + "Mi"; }

}  // namespace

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
    auto share = [&](const Pod& p) { return dominant_share_permille(p.requests, reference); };
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
      const Pod& pa = state_.pod(pods[a]);
      const Pod& pb = state_.pod(pods[b]);
      return std::tuple(-pa.priority, -share(pa), pods[a]) < std::tuple(-pb.priority, -share(pb), pods[b]);
    });
  }
  std::vector<ScheduleResult> results(pods.size());
  // A failed decision changes nothing, so until some pod binds, a pod identical to one that
  // already failed in this batch fails the same way. Skipping it keeps a long queue of stuck
  // pods (e.g. anti-affinity) from rescanning every node on every retry.
  constexpr std::size_t kMaxRemembered = 16;  // bounds the per-pod comparison cost
  std::vector<PodId> failed;                  // distinct failures since the last bind
  for (std::size_t i : order) {
    const Pod& pod = state_.pod(pods[i]);
    if (std::any_of(failed.begin(), failed.end(),
                    [&](PodId f) { return same_scheduling_inputs(state_.pod(f), pod); })) {
      continue;  // results[i] stays "not bound"
    }
    results[i] = schedule_one(pods[i], now);
    if (results[i].node) {
      failed.clear();
    } else if (failed.size() < kMaxRemembered) {
      failed.push_back(pods[i]);
    }
  }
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

  auto plan = plan_for(pod, result.dp_fallback);
  if (!plan) return result;
  // Simplification vs kube-scheduler: victims leave immediately (no graceful termination)
  // and the preemptor binds in the same decision.
  for (PodId victim : plan->victims) state_.unbind(victim);
  state_.bind(pod_id, plan->node, now);
  result.node = plan->node;
  result.preempted = std::move(plan->victims);
  return result;
}

std::optional<PreemptionPlan> Scheduler::plan_for(const Pod& pod, bool& dp_fallback) const {
  // PostFilter: only nodes that pass every non-resource filter can be helped by evicting pods.
  std::vector<NodeId> candidates;
  for (NodeId n = 0; n < state_.node_count(); ++n) {
    if (passes_non_resource_filters(state_, pod, n)) candidates.push_back(n);
  }
  return plan_preemption(state_, pod, config_.preemption, config_.dp, candidates, dp_fallback);
}

std::optional<NodeId> Scheduler::select_node(const Pod& pod) const {
  // ffd-batch orders the batch in schedule_batch, then places each pod first-fit.
  if (config_.placement == "first-fit" || config_.placement == "ffd-batch") return select_first_fit(pod);
  if (config_.placement == "best-fit") return select_best_fit(pod);
  return select_scored(pod);  // kube-default
}

std::size_t Scheduler::sample_limit() const {
  // percentageOfNodesToScore: on big clusters, stop after enough feasible nodes. Trades
  // placement quality for latency; the floor of 100 keeps small clusters exact.
  if (config_.sample_percent >= 100) return std::numeric_limits<std::size_t>::max();
  return std::max<std::size_t>(100, state_.alive_node_count() * static_cast<std::size_t>(config_.sample_percent) / 100);
}

std::optional<NodeId> Scheduler::select_scored(const Pod& pod, std::vector<std::pair<NodeId, std::int64_t>>* totals) const {
  const std::size_t limit = sample_limit();
  std::optional<NodeId> best;
  std::int64_t best_score = std::numeric_limits<std::int64_t>::min();
  auto consider = [&](NodeId n, std::int64_t score) {
    if (totals) totals->emplace_back(n, score);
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
    const std::int64_t left = best_fit_left(state_, pod, n);
    if (left < best_left) {
      best_left = left;
      best = n;
    }
    return true;
  });
  return best;
}

ScoredNodes Scheduler::feasible_totals(PodId pod) const {
  ScoredNodes out;
  out.chosen = select_scored(state_.pod(pod), &out.totals);
  return out;
}

Explanation Scheduler::explain(PodId pod_id) const {
  const Pod& pod = state_.pod(pod_id);
  Explanation ex;
  ex.strategy = config_.name;
  const bool kube_default = !(config_.placement == "first-fit" || config_.placement == "ffd-batch" ||
                              config_.placement == "best-fit");
  ex.chosen = select_node(pod);  // the same call decide() makes
  if (!ex.chosen && config_.preemption != "none") {
    bool dp_fallback = false;
    if (auto plan = plan_for(pod, dp_fallback)) {
      ex.chosen = plan->node;
      ex.preemption = std::move(plan);
    }
  }
  if (!ex.chosen) ex.failure = config_.preemption == "none" ? "no feasible node" : "no feasible node and no preemption plan";

  const std::size_t limit = sample_limit();
  std::size_t feasible_seen = 0;
  for (NodeId n = 0; n < state_.node_count(); ++n) {
    const Node& node = state_.node(n);
    if (!node.alive) continue;
    NodeExplanation ne;
    ne.node = n;
    auto add = [&](const char* plugin, bool ok, std::string reason) {
      ne.filters.push_back({plugin, ok, ok ? std::string{} : std::move(reason)});
    };
    add("NodeUnschedulable", filter_node_unschedulable(state_, pod, n), "node is cordoned");

    add("NodeResourcesFit", filter_resources_fit(state_, pod, n),
        "needs " + res_text(pod.requests) + ", free " + res_text(state_.free(n)));

    const auto missing = first_missing_label(state_, pod, n);
    add("NodeSelector", !missing, missing ? "label " + missing->key + "=" + missing->value + " missing" : "");

    const auto taint = first_untolerated_taint(state_, pod, n);
    add("TaintToleration", !taint, taint ? "taint " + taint->key + "=" + taint->value + " not tolerated" : "");

    std::string anti_reason;
    if (pod.anti_affinity) {
      const AntiAffinity& t = *pod.anti_affinity;
      anti_reason = "pod with " + t.match.key + "=" + t.match.value + " already in " + t.topology_key + " " +
                    state_.topology_value(n, t.topology_key);
    }
    add("PodAntiAffinity", filter_pod_anti_affinity(state_, pod, n), anti_reason);

    ne.feasible = std::all_of(ne.filters.begin(), ne.filters.end(), [](const FilterResult& f) { return f.passed; });
    if (ne.feasible) {
      ++feasible_seen;
      if (kube_default) {
        ne.scored = feasible_seen <= limit;  // select_scored stops after `limit` feasible nodes, ascending id
        if (ne.scored) {
          const ScoreWeights& w = config_.score_weights;
          const struct { const char* name; std::int64_t raw; std::int64_t weight; } rows[] = {
              {"LeastAllocated", score_least_allocated(state_, pod, n), w.least_allocated},
              {"MostAllocated", score_most_allocated(state_, pod, n), w.most_allocated},
              {"BalancedAllocation", score_balanced_allocation(state_, pod, n), w.balanced_allocation}};
          for (const auto& r : rows) {
            ne.scores.push_back({r.name, r.raw, r.weight, r.raw * r.weight});
            ne.total += r.raw * r.weight;
          }
        } else {
          ne.sampled_out = true;
          ne.placement_note = "not scored: sample_percent limit reached";
        }
      } else if (config_.placement == "best-fit") {
        ne.placement_note = "best-fit leftover " + std::to_string(best_fit_left(state_, pod, n)) + " permille";
      } else {
        ne.placement_note = "first-fit takes the lowest feasible id";
      }
    }
    ex.nodes.push_back(std::move(ne));
  }
  return ex;
}

}  // namespace ksim
