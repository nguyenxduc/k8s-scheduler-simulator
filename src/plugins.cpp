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
    return std::find(pod.tolerations.begin(), pod.tolerations.end(), taint) != pod.tolerations.end();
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

}  // namespace ksim
