#pragma once

#include "ksim/model.hpp"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ksim {

// The single source of truth for nodes and pods. Every mutation keeps node allocation,
// pod placement and the anti-affinity index consistent; check_invariants() verifies it.
class ClusterState {
 public:
  explicit ClusterState(std::vector<NodeType> types);

  // Name "<type>-<id>"; zone label assigned round-robin from the type's zones.
  NodeId add_node(std::uint32_t type_index, SimTime now);
  // A node with exactly this name and shape; type_index = kNoNodeType. Throws
  // std::invalid_argument if an alive node already has the name.
  NodeId add_node(const NodeSpec& spec, SimTime now);
  // Replaces allocatable, labels, taints, schedulable and allow_overcommit.
  void update_node(NodeId id, const NodeSpec& spec);
  // Assigns id = index (overwrites pod.id).
  PodId add_pod(Pod pod);

  // Throws std::logic_error if the pod is not Pending, the node is dead, or it does not fit.
  // `force` skips only the fit check, and only on a node with allow_overcommit.
  void bind(PodId pod, NodeId node, SimTime now, bool force = false);
  void unbind(PodId pod);  // Running -> Pending, generation++
  void finish(PodId pod);  // Running -> Succeeded
  void retire(PodId pod);  // Pending or Running -> Succeeded; frees labels, selector, tolerations, anti-affinity
  // Unbinds every pod on the node (ascending id) and marks it dead. Returns those pods.
  std::vector<PodId> fail_node(NodeId node, SimTime now);
  // Throws std::logic_error unless the node is alive and empty.
  void remove_node(NodeId node, SimTime now);

  std::optional<NodeId> find_node(std::string_view name) const;
  Resources free(NodeId node) const;
  // "hostname" -> node name; any other key -> node label value, or "" if absent.
  std::string topology_value(NodeId node, std::string_view key) const;
  // Number of running pods carrying `label` in the given topology domain.
  std::int32_t anti_affinity_count(std::string_view topology_key, std::string_view topology_value,
                                   const KeyValue& label) const;

  const Node& node(NodeId id) const { return nodes_.at(id); }
  const Pod& pod(PodId id) const { return pods_.at(id); }
  std::size_t node_count() const { return nodes_.size(); }
  std::size_t pod_count() const { return pods_.size(); }
  std::uint32_t alive_node_count() const { return alive_count_; }
  // Kept incrementally so per-event utilization costs O(1), not O(nodes).
  Resources total_allocated() const { return total_allocated_; }
  Resources total_allocatable() const { return total_allocatable_; }  // alive nodes only
  std::size_t running_pod_count() const { return running_count_; }
  std::span<const NodeType> types() const { return types_; }

  // Called after any change to a node's allocation or liveness (keeps search indexes in sync).
  void set_node_listener(std::function<void(NodeId)> listener) { listener_ = std::move(listener); }

  // nullopt when consistent, else a description of the first violation found.
  std::optional<std::string> check_invariants() const;

 private:
  void release(PodId pod);  // removes a running pod from its node
  void index_pod(const Pod& pod, NodeId node, int delta);
  void notify(NodeId node) const;

  std::vector<NodeType> types_;
  std::vector<std::uint32_t> added_per_type_;
  std::vector<Node> nodes_;
  std::vector<Pod> pods_;
  std::uint32_t alive_count_ = 0;
  std::size_t running_count_ = 0;
  Resources total_allocated_;
  Resources total_allocatable_;
  // Key "<topology_key>=<value>|<label_key>=<label_value>" -> running pod count.
  std::unordered_map<std::string, std::int32_t> anti_affinity_index_;
  std::function<void(NodeId)> listener_;
};

}  // namespace ksim
