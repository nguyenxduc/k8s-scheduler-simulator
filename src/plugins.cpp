#include "ksim/plugins.hpp"

#include <algorithm>

namespace ksim {

bool filter_resources_fit(const ClusterState& state, const Pod& pod, NodeId node) {
  return fits_in(pod.requests, state.free(node));
}

bool filter_node_unschedulable(const ClusterState& state, const Pod&, NodeId node) {
  const Node& n = state.node(node);
  return n.alive && n.schedulable;
}

bool filter_node_selector(const ClusterState& state, const Pod& pod, NodeId node) {
  const Labels& labels = state.node(node).labels;
  return std::all_of(pod.node_selector.begin(), pod.node_selector.end(), [&](const auto& kv) {
    auto it = labels.find(kv.first);
    return it != labels.end() && it->second == kv.second;
  });
}

bool filter_taint_toleration(const ClusterState& state, const Pod& pod, NodeId node) {
  const auto& taints = state.node(node).taints;
  return std::all_of(taints.begin(), taints.end(), [&](const KeyValue& taint) {
    return std::any_of(pod.tolerations.begin(), pod.tolerations.end(), [&](const KeyValue& t) {
      return t.key == "*" || (t.key == taint.key && (t.value == "*" || t.value == taint.value));
    });
  });
}

bool filter_pod_anti_affinity(const ClusterState& state, const Pod& pod, NodeId node) {
  if (!pod.anti_affinity) return true;
  const AntiAffinity& term = *pod.anti_affinity;
  return state.anti_affinity_count(term.topology_key, state.topology_value(node, term.topology_key), term.match) == 0;
}

bool passes_non_resource_filters(const ClusterState& state, const Pod& pod, NodeId node) {
  // Cheapest checks first.
  return filter_node_unschedulable(state, pod, node) && filter_node_selector(state, pod, node) &&
         filter_taint_toleration(state, pod, node) && filter_pod_anti_affinity(state, pod, node);
}

bool passes_all_filters(const ClusterState& state, const Pod& pod, NodeId node) {
  return filter_node_unschedulable(state, pod, node) && filter_resources_fit(state, pod, node) &&
         passes_non_resource_filters(state, pod, node);
}

namespace {

struct UsedPercent {
  std::int64_t cpu;
  std::int64_t mem;
};

UsedPercent used_percent(const ClusterState& state, const Pod& pod, NodeId node) {
  const Node& n = state.node(node);
  const Resources used = n.allocated + pod.requests;
  return {used.cpu_m * 100 / n.allocatable.cpu_m, used.mem_mib * 100 / n.allocatable.mem_mib};
}

}  // namespace

std::int64_t score_least_allocated(const ClusterState& state, const Pod& pod, NodeId node) {
  const auto [pc, pm] = used_percent(state, pod, node);
  return ((100 - pc) + (100 - pm)) / 2;
}

std::int64_t score_most_allocated(const ClusterState& state, const Pod& pod, NodeId node) {
  const auto [pc, pm] = used_percent(state, pod, node);
  return (pc + pm) / 2;
}

std::int64_t score_balanced_allocation(const ClusterState& state, const Pod& pod, NodeId node) {
  // kube-scheduler: (1 - stddev) * 100; for two resources stddev = |a - b| / 2.
  const auto [pc, pm] = used_percent(state, pod, node);
  const std::int64_t diff = pc > pm ? pc - pm : pm - pc;
  return 100 - diff / 2;
}

std::int64_t weighted_score(const ClusterState& state, const Pod& pod, NodeId node, const ScoreWeights& w) {
  std::int64_t total = 0;
  if (w.least_allocated != 0) total += w.least_allocated * score_least_allocated(state, pod, node);
  if (w.most_allocated != 0) total += w.most_allocated * score_most_allocated(state, pod, node);
  if (w.balanced_allocation != 0) total += w.balanced_allocation * score_balanced_allocation(state, pod, node);
  return total;
}

}  // namespace ksim
