#pragma once

#include "ksim/kube_mapping.hpp"

#include <string>
#include <vector>

namespace ksim {

// Where KubeSync delivers what it sees. Identity is the Kubernetes uid. Called from two threads,
// one for nodes and one for pods; an implementation does its own locking.
class KubeSink {
 public:
  virtual ~KubeSink() = default;

  // A full list of one kind: a uid missing from it is gone. Returns why each skipped object was skipped.
  virtual std::vector<std::string> live_replace_nodes(const std::vector<KubeNode>& nodes) = 0;
  virtual std::vector<std::string> live_replace_pods(const std::vector<KubePod>& pods) = 0;
  // One watch event.
  virtual void live_upsert_node(const KubeNode& node) = 0;
  virtual void live_upsert_pod(const KubePod& pod) = 0;
  virtual void live_delete_node(const std::string& uid) = 0;
  virtual void live_delete_pod(const std::string& uid) = 0;
  virtual void live_clear() = 0;  // sync stopped
  virtual void set_sync_connected(bool connected) = 0;
};

// Fields a live pod update can change that matter to scheduling.
inline bool same_spec(const Pod& a, const Pod& b) {
  return a.requests == b.requests && a.priority == b.priority && a.labels == b.labels && a.node_selector == b.node_selector &&
         a.node_affinity == b.node_affinity && a.tolerations == b.tolerations && a.anti_affinity == b.anti_affinity;
}

// Node fields a live node update can change.
inline bool same_node(const Node& n, const NodeSpec& s) {
  return n.allocatable == s.allocatable && n.labels == s.labels && n.taints == s.taints && n.schedulable == s.schedulable &&
         n.max_pods == s.max_pods;
}

}  // namespace ksim
