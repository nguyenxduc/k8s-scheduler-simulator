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

// What the filters and scores read for every node on every decision, one contiguous array per
// field (structure of arrays): a scan of the cluster then touches a few bytes per node instead
// of pulling each whole Node through the cache.
struct NodeColumns {
  std::vector<std::int64_t> free_cpu, free_mem, free_gpu;
  std::vector<std::int64_t> cap_cpu, cap_mem;  // allocatable
  std::vector<std::int64_t> pod_slots;         // pods the node may still take; INT64_MAX without a limit
  std::vector<std::uint8_t> available;         // alive and schedulable
  std::vector<std::uint8_t> tainted;           // has at least one taint

  // available, and `need` fits in what is free
  bool fits(NodeId n, Resources need) const {
    return available[n] != 0 && need.cpu_m <= free_cpu[n] && need.mem_mib <= free_mem[n] && need.gpu <= free_gpu[n];
  }
};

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
  // Replaces everything but the name.
  void update_node(NodeId id, const NodeSpec& spec);
  // Assigns id = index (overwrites pod.id).
  PodId add_pod(Pod pod);

  // Throws std::logic_error if the pod is not Pending, the node is dead, or it does not fit.
  // `force` skips only the fit check, and only on a node with allow_overcommit.
  void bind(PodId pod, NodeId node, SimTime now, bool force = false);
  void unbind(PodId pod);  // Running -> Pending, generation++
  void finish(PodId pod);  // Running -> Succeeded
  void retire(PodId pod);  // Pending or Running -> Succeeded; frees labels and constraints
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
  const NodeColumns& columns() const { return columns_; }  // indexed by NodeId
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
  void changed(NodeId node);  // every node mutation ends here: refreshes columns_, then the listener

  std::vector<NodeType> types_;
  std::vector<std::uint32_t> added_per_type_;
  std::vector<Node> nodes_;
  NodeColumns columns_;  // derived from nodes_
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
