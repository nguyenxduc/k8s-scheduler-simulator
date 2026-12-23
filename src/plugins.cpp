#include "ksim/plugins.hpp"

#include <algorithm>

namespace ksim {

bool filter_resources_fit(const ClusterState& state, const Pod& pod, NodeId node) {
  const NodeColumns& c = state.columns();
  return fits_in(pod.requests, {c.free_cpu[node], c.free_mem[node], c.free_gpu[node]});
}

bool filter_node_unschedulable(const ClusterState& state, const Pod&, NodeId node) {
  return state.columns().available[node] != 0;
}

std::optional<KeyValue> first_missing_label(const ClusterState& state, const Pod& pod, NodeId node) {
  const Labels& labels = state.node(node).labels;
  for (const auto& [k, v] : pod.node_selector) {
    auto it = labels.find(k);
    if (it == labels.end() || it->second != v) return KeyValue{k, v};
  }
  return std::nullopt;
}

bool filter_node_selector(const ClusterState& state, const Pod& pod, NodeId node) {
  return !first_missing_label(state, pod, node);
}

std::optional<KeyValue> first_untolerated_taint(const ClusterState& state, const Pod& pod, NodeId node) {
  if (state.columns().tainted[node] == 0) return std::nullopt;
  for (const KeyValue& taint : state.node(node).taints) {
    const bool tolerated = std::any_of(pod.tolerations.begin(), pod.tolerations.end(), [&](const KeyValue& t) {
      return t.key == "*" || (t.key == taint.key && (t.value == "*" || t.value == taint.value));
    });
    if (!tolerated) return taint;
  }
  return std::nullopt;
}

bool filter_taint_toleration(const ClusterState& state, const Pod& pod, NodeId node) {
  return !first_untolerated_taint(state, pod, node);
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

// Percent of CPU and memory used after placing the pod (GPUs do not score, as in kube-scheduler's
// defaults); nullopt for a resource the node has
// none of. kube-scheduler skips such a resource when scoring rather than dividing by zero.
struct UsedPercent {
  std::optional<std::int64_t> cpu;
  std::optional<std::int64_t> mem;
};

UsedPercent used_percent(const ClusterState& state, const Pod& pod, NodeId node) {
  const NodeColumns& c = state.columns();
  const std::int64_t cpu = c.cap_cpu[node], mem = c.cap_mem[node];
  auto pct = [](std::int64_t u, std::int64_t cap) { return cap == 0 ? std::nullopt : std::optional(u * 100 / cap); };
  return {pct(cpu - c.free_cpu[node] + pod.requests.cpu_m, cpu), pct(mem - c.free_mem[node] + pod.requests.mem_mib, mem)};
}

// Mean of f over the scorable resources; 0 when there are none (as kube-scheduler).
template <class F>
std::int64_t mean_over(UsedPercent u, F f) {
  std::int64_t sum = 0;
  std::int64_t count = 0;
  for (const auto& p : {u.cpu, u.mem}) {
    if (p) {
      sum += f(*p);
      ++count;
    }
  }
  return count == 0 ? 0 : sum / count;
}

}  // namespace

std::int64_t score_least_allocated(const ClusterState& state, const Pod& pod, NodeId node) {
  return mean_over(used_percent(state, pod, node), [](std::int64_t p) { return 100 - p; });
}

std::int64_t score_most_allocated(const ClusterState& state, const Pod& pod, NodeId node) {
  return mean_over(used_percent(state, pod, node), [](std::int64_t p) { return p; });
}

std::int64_t score_balanced_allocation(const ClusterState& state, const Pod& pod, NodeId node) {
  // kube-scheduler: (1 - stddev) * 100; for two resources stddev = |a - b| / 2, for one it is 0.
  const auto [pc, pm] = used_percent(state, pod, node);
  if (!pc || !pm) return 100;
  const std::int64_t diff = *pc > *pm ? *pc - *pm : *pm - *pc;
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
