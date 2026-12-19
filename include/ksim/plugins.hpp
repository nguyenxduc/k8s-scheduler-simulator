#pragma once

#include "ksim/cluster_state.hpp"

#include <optional>

namespace ksim {

// Filter plugins, as in kube-scheduler's framework: each one can veto a node.

bool filter_resources_fit(const ClusterState& state, const Pod& pod, NodeId node);
// Node must be alive and schedulable.
bool filter_node_unschedulable(const ClusterState& state, const Pod& pod, NodeId node);
// Every node_selector pair must be present in the node's labels.
bool filter_node_selector(const ClusterState& state, const Pod& pod, NodeId node);
// Every (NoSchedule) taint on the node needs an equal toleration on the pod.
bool filter_taint_toleration(const ClusterState& state, const Pod& pod, NodeId node);
// Simplification vs kube-scheduler: only the incoming pod's required anti-affinity term is
// checked, not the terms of pods already running (one-directional).
bool filter_pod_anti_affinity(const ClusterState& state, const Pod& pod, NodeId node);

// The first reason the filter above fails, or nullopt if it passes (the filters are `!` of these).
// node_selector pair absent from, or different on, the node.
std::optional<KeyValue> first_missing_label(const ClusterState& state, const Pod& pod, NodeId node);
// First node taint that no pod toleration matches.
std::optional<KeyValue> first_untolerated_taint(const ClusterState& state, const Pod& pod, NodeId node);

// Every filter except ResourcesFit: the nodes where preemption could help.
bool passes_non_resource_filters(const ClusterState& state, const Pod& pod, NodeId node);
bool passes_all_filters(const ClusterState& state, const Pod& pod, NodeId node);

// Score plugins: 0..100 each, computed on the node as it would be after placing the pod.
// Integer math throughout, like kube-scheduler, so scores never depend on float rounding.

struct ScoreWeights {
  std::int64_t least_allocated = 1;
  std::int64_t most_allocated = 0;
  std::int64_t balanced_allocation = 1;
};

// Prefers emptier nodes: spreads load (kube-scheduler's default).
std::int64_t score_least_allocated(const ClusterState& state, const Pod& pod, NodeId node);
// Prefers fuller nodes: packs pods so fewer nodes are needed (bin-packing).
std::int64_t score_most_allocated(const ClusterState& state, const Pod& pod, NodeId node);
// Prefers nodes whose CPU and memory usage stay similar, avoiding stranded capacity
// (e.g. CPU full while memory sits idle).
std::int64_t score_balanced_allocation(const ClusterState& state, const Pod& pod, NodeId node);
std::int64_t weighted_score(const ClusterState& state, const Pod& pod, NodeId node, const ScoreWeights& weights);

}  // namespace ksim
