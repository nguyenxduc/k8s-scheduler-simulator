#include "ksim/cluster_state.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace ksim {

namespace {

std::string index_key(std::string_view topology_key, std::string_view topology_value, const KeyValue& label) {
  std::string key;
  key.reserve(topology_key.size() + topology_value.size() + label.key.size() + label.value.size() + 3);
  key.append(topology_key).append("=").append(topology_value).append("|");
  key.append(label.key).append("=").append(label.value);
  return key;
}

}  // namespace

ClusterState::ClusterState(std::vector<NodeType> types)
    : types_(std::move(types)), added_per_type_(types_.size(), 0) {}

NodeId ClusterState::add_node(std::uint32_t type_index, SimTime now) {
  const NodeType& type = types_.at(type_index);
  Node node;
  node.id = static_cast<NodeId>(nodes_.size());
  node.name = type.name + "-" + std::to_string(node.id);
  node.type_index = type_index;
  node.allocatable = type.allocatable;
  node.labels = type.labels;
  node.taints = type.taints;
  node.added_ms = now;
  std::uint32_t& added = added_per_type_[type_index];
  if (!type.zones.empty()) node.labels["zone"] = type.zones[added % type.zones.size()];
  ++added;
  total_allocatable_ += node.allocatable;
  nodes_.push_back(std::move(node));
  ++alive_count_;
  changed(nodes_.back().id);
  return nodes_.back().id;
}

NodeId ClusterState::add_node(const NodeSpec& spec, SimTime now) {
  for (const Node& n : nodes_) {
    if (n.alive && n.name == spec.name) throw std::invalid_argument("add_node: duplicate node name " + spec.name);
  }
  Node node;
  node.id = static_cast<NodeId>(nodes_.size());
  node.name = spec.name;
  node.type_index = kNoNodeType;
  node.allocatable = spec.allocatable;
  node.labels = spec.labels;
  node.taints = spec.taints;
  node.schedulable = spec.schedulable;
  node.allow_overcommit = spec.allow_overcommit;
  node.max_pods = spec.max_pods;
  node.added_ms = now;
  total_allocatable_ += node.allocatable;
  nodes_.push_back(std::move(node));
  ++alive_count_;
  changed(nodes_.back().id);
  return nodes_.back().id;
}

void ClusterState::update_node(NodeId id, const NodeSpec& spec) {
  Node& node = nodes_.at(id);
  for (PodId p : node.pods) index_pod(pods_[p], id, -1);  // labels may change the domains
  if (node.alive) total_allocatable_ -= node.allocatable;
  node.allocatable = spec.allocatable;
  node.labels = spec.labels;
  node.taints = spec.taints;
  node.schedulable = spec.schedulable;
  node.allow_overcommit = spec.allow_overcommit;
  node.max_pods = spec.max_pods;
  if (node.alive) total_allocatable_ += node.allocatable;
  for (PodId p : node.pods) index_pod(pods_[p], id, +1);
  ++node.generation;
  changed(id);
}

PodId ClusterState::add_pod(Pod pod) {
  pod.id = static_cast<PodId>(pods_.size());
  pods_.push_back(std::move(pod));
  return pods_.back().id;
}

void ClusterState::bind(PodId pod_id, NodeId node_id, SimTime now, bool force) {
  Pod& pod = pods_.at(pod_id);
  Node& node = nodes_.at(node_id);
  if (pod.state != PodState::Pending) throw std::logic_error("bind: pod " + std::to_string(pod_id) + " is not pending");
  if (!node.alive) throw std::logic_error("bind: node " + node.name + " is dead");
  if (!(force && node.allow_overcommit) && !fits_in(pod.requests, free(node_id))) {
    throw std::logic_error("bind: pod " + std::to_string(pod_id) + " does not fit on " + node.name);
  }
  pod.state = PodState::Running;
  pod.node = node_id;
  if (!pod.first_bind_ms) pod.first_bind_ms = now;
  node.allocated += pod.requests;
  total_allocated_ += pod.requests;
  ++running_count_;
  node.pods.push_back(pod_id);
  ++node.generation;
  index_pod(pod, node_id, +1);
  changed(node_id);
}

void ClusterState::release(PodId pod_id) {
  Pod& pod = pods_.at(pod_id);
  if (pod.state != PodState::Running || !pod.node) {
    throw std::logic_error("pod " + std::to_string(pod_id) + " is not running");
  }
  NodeId node_id = *pod.node;
  Node& node = nodes_[node_id];
  node.allocated -= pod.requests;
  total_allocated_ -= pod.requests;
  --running_count_;
  std::erase(node.pods, pod_id);
  ++node.generation;
  index_pod(pod, node_id, -1);
  pod.node.reset();
  changed(node_id);
}

void ClusterState::unbind(PodId pod_id) {
  release(pod_id);
  Pod& pod = pods_[pod_id];
  pod.state = PodState::Pending;
  ++pod.generation;
}

void ClusterState::finish(PodId pod_id) {
  release(pod_id);
  pods_[pod_id].state = PodState::Succeeded;
}

void ClusterState::retire(PodId pod_id) {
  if (pods_.at(pod_id).state == PodState::Running) release(pod_id);  // unindexes its labels first
  Pod& pod = pods_[pod_id];
  pod.state = PodState::Succeeded;
  // A retired pod never binds again, so nothing reads these: free them (a long sync retires many).
  pod.labels = Labels{};
  pod.node_selector = Labels{};
  pod.node_affinity = NodeAffinity{};
  pod.tolerations = std::vector<KeyValue>{};
  pod.anti_affinity.reset();
}

std::vector<PodId> ClusterState::fail_node(NodeId node_id, SimTime now) {
  Node& node = nodes_.at(node_id);
  if (!node.alive) throw std::logic_error("fail_node: node " + node.name + " is already dead");
  std::vector<PodId> evicted = node.pods;
  std::sort(evicted.begin(), evicted.end());
  for (PodId p : evicted) unbind(p);
  node.alive = false;
  total_allocatable_ -= node.allocatable;
  node.removed_ms = now;
  --alive_count_;
  changed(node_id);
  return evicted;
}

void ClusterState::remove_node(NodeId node_id, SimTime now) {
  Node& node = nodes_.at(node_id);
  if (!node.alive || !node.pods.empty()) {
    throw std::logic_error("remove_node: node " + node.name + " is not alive and empty");
  }
  node.alive = false;
  node.removed_ms = now;
  --alive_count_;
  total_allocatable_ -= node.allocatable;
  changed(node_id);
}

std::optional<NodeId> ClusterState::find_node(std::string_view name) const {
  for (const Node& n : nodes_) {
    if (n.name == name) return n.id;
  }
  return std::nullopt;
}

Resources ClusterState::free(NodeId node_id) const {
  const Node& node = nodes_.at(node_id);
  return node.allocatable - node.allocated;
}

std::string ClusterState::topology_value(NodeId node_id, std::string_view key) const {
  const Node& node = nodes_.at(node_id);
  if (key == "hostname") return node.name;
  auto it = node.labels.find(std::string(key));
  return it == node.labels.end() ? std::string{} : it->second;
}

std::int32_t ClusterState::anti_affinity_count(std::string_view topology_key, std::string_view topology_value,
                                               const KeyValue& label) const {
  auto it = anti_affinity_index_.find(index_key(topology_key, topology_value, label));
  return it == anti_affinity_index_.end() ? 0 : it->second;
}

void ClusterState::index_pod(const Pod& pod, NodeId node_id, int delta) {
  const std::string host = topology_value(node_id, "hostname");
  const std::string zone = topology_value(node_id, "zone");
  for (const auto& [k, v] : pod.labels) {
    const KeyValue label{k, v};
    for (std::string key : {index_key("hostname", host, label), index_key("zone", zone, label)}) {
      auto& count = anti_affinity_index_[key];
      count += delta;
      if (count == 0) anti_affinity_index_.erase(key);
    }
  }
}

void ClusterState::changed(NodeId node_id) {
  NodeColumns& c = columns_;
  if (node_id >= c.available.size()) {
    const std::size_t n = nodes_.size();
    for (auto* column : {&c.free_cpu, &c.free_mem, &c.free_gpu, &c.cap_cpu, &c.cap_mem, &c.pod_slots}) column->resize(n);
    c.available.resize(n);
    c.tainted.resize(n);
  }
  const Node& node = nodes_[node_id];
  const Resources free = node.allocatable - node.allocated;
  c.free_cpu[node_id] = free.cpu_m;
  c.free_mem[node_id] = free.mem_mib;
  c.free_gpu[node_id] = free.gpu;
  c.cap_cpu[node_id] = node.allocatable.cpu_m;
  c.cap_mem[node_id] = node.allocatable.mem_mib;
  c.pod_slots[node_id] = node.max_pods == 0 ? std::numeric_limits<std::int64_t>::max()
                                            : node.max_pods - static_cast<std::int64_t>(node.pods.size());
  c.available[node_id] = node.alive && node.schedulable ? 1 : 0;
  c.tainted[node_id] = node.taints.empty() ? 0 : 1;
  if (listener_) listener_(node_id);
}

std::optional<std::string> ClusterState::check_invariants() const {
  for (const Node& node : nodes_) {
    const NodeId n = node.id;
    if (node.allocatable - node.allocated != Resources{columns_.free_cpu[n], columns_.free_mem[n], columns_.free_gpu[n]} ||
        node.allocatable.cpu_m != columns_.cap_cpu[n] || node.allocatable.mem_mib != columns_.cap_mem[n] ||
        (node.alive && node.schedulable) != (columns_.available[n] != 0) || node.taints.empty() != (columns_.tainted[n] == 0) ||
        (node.max_pods != 0 && node.max_pods - static_cast<std::int64_t>(node.pods.size()) != columns_.pod_slots[n])) {
      return "node " + node.name + " does not match its columns";
    }
    if (!node.alive) {
      if (!node.pods.empty()) return "dead node " + node.name + " still has pods";
      continue;
    }
    Resources sum;
    for (PodId p : node.pods) {
      const Pod& pod = pods_.at(p);
      if (pod.state != PodState::Running || pod.node != node.id) {
        return "node " + node.name + " lists pod " + std::to_string(p) + " that is not running on it";
      }
      sum += pod.requests;
    }
    if (sum != node.allocated) return "node " + node.name + " allocation does not match its pods";
    if (!node.allow_overcommit && !fits_in(node.allocated, node.allocatable)) return "node " + node.name + " is over-allocated";
  }
  for (const Pod& pod : pods_) {
    if (pod.state == PodState::Running) {
      if (!pod.node) return "running pod " + std::to_string(pod.id) + " has no node";
      const Node& node = nodes_.at(*pod.node);
      if (std::find(node.pods.begin(), node.pods.end(), pod.id) == node.pods.end()) {
        return "running pod " + std::to_string(pod.id) + " missing from node " + node.name;
      }
    } else if (pod.node) {
      return "non-running pod " + std::to_string(pod.id) + " still has a node";
    }
  }
  return std::nullopt;
}

}  // namespace ksim
