#pragma once

#include "ksim/cluster_state.hpp"

#include <functional>
#include <memory>
#include <string_view>

namespace ksim {

// Finds nodes with enough free resources. Only resources and liveness are checked here;
// the scheduler still runs the full filter chain on what this returns.
class NodeSearch {
 public:
  virtual ~NodeSearch() = default;
  // Re-read the node's free resources and liveness; grows the index if the id is new.
  virtual void update(NodeId node) = 0;
  // Visits, in ascending NodeId, every alive+schedulable node whose free resources fit
  // `req`. Stops as soon as `visit` returns false.
  virtual void for_each_fit(Resources req, const std::function<bool(NodeId)>& visit) const = 0;
};

// "linear" (scan every node, O(n) per query) or "segtree" (prunes full regions, near
// O(log n) per query on a busy cluster). Throws std::invalid_argument otherwise.
std::unique_ptr<NodeSearch> make_node_search(std::string_view mode, const ClusterState& state);

}  // namespace ksim
