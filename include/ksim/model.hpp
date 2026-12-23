#pragma once

#include "ksim/node_affinity.hpp"
#include "ksim/types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ksim {

inline constexpr std::uint32_t kNoNodeType = UINT32_MAX;  // node not made from a NodeType

enum class PodState { Pending, Running, Succeeded };

// Required anti-affinity of the incoming pod: it must not share a topology domain
// (a node for "hostname", a zone for "zone") with any pod carrying `match`.
struct AntiAffinity {
  std::string topology_key;  // "hostname" | "zone"
  KeyValue match;

  friend bool operator==(const AntiAffinity&, const AntiAffinity&) = default;
};

struct Pod {
  PodId id = 0;
  Resources requests;
  std::int32_t priority = 0;
  SimTime arrival_ms = 0;
  SimTime duration_ms = 0;
  Labels labels;
  Labels node_selector;
  NodeAffinity node_affinity;
  std::vector<KeyValue> tolerations;
  std::optional<AntiAffinity> anti_affinity;
  bool evictable = true;  // false: preemption never picks it as a victim

  // Runtime state.
  PodState state = PodState::Pending;
  std::optional<NodeId> node;
  // Incremented on every unbind. A PodFinish event remembers the generation it was
  // scheduled with, so a finish for an earlier (preempted or failed) run is ignored.
  std::uint32_t generation = 0;
  std::optional<SimTime> first_bind_ms;
};

struct NodeType {
  std::string name;
  Resources allocatable;
  Labels labels;
  std::vector<KeyValue> taints;  // NoSchedule taints
  std::int64_t hourly_cost_cents = 0;
  std::uint32_t initial_count = 0;
  bool buyable = true;  // false: the autoscaler never adds nodes of this type
  std::vector<std::string> zones;  // nodes of this type get zone labels round-robin
};

// A node described directly (live cluster), not drawn from a NodeType.
struct NodeSpec {
  std::string name;
  Resources allocatable{};
  Labels labels{};
  std::vector<KeyValue> taints{};
  bool schedulable = true;
  bool allow_overcommit = false;
  std::int64_t max_pods = 0;  // the kubelet's pod limit; 0 = no limit
};

struct Node {
  NodeId id = 0;
  std::string name;
  std::uint32_t type_index = 0;
  Resources allocatable;
  Resources allocated;
  Labels labels;
  std::vector<KeyValue> taints;
  bool alive = true;
  bool schedulable = true;
  bool allow_overcommit = false;  // live nodes may hold more than allocatable (forced binds)
  std::int64_t max_pods = 0;      // 0 = no limit
  std::vector<PodId> pods;
  SimTime added_ms = 0;
  SimTime removed_ms = -1;
  // Incremented on every bind/unbind/finish. A scale-down check remembers it, so a node
  // that was used again in the meantime is not removed.
  std::uint32_t generation = 0;
};

}  // namespace ksim
