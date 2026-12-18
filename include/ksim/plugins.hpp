#pragma once

#include "ksim/cluster_state.hpp"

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

// Every filter except ResourcesFit: the nodes where preemption could help.
bool passes_non_resource_filters(const ClusterState& state, const Pod& pod, NodeId node);
bool passes_all_filters(const ClusterState& state, const Pod& pod, NodeId node);

}  // namespace ksim
