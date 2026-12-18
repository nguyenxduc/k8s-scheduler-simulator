#pragma once

#include "ksim/config.hpp"
#include "ksim/model.hpp"
#include "ksim/types.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace ksim {

struct ScaleUpPlan {
  std::vector<std::uint32_t> add_per_type;  // nodes to add, by node-type index
  std::int64_t hourly_cost_cents = 0;
  bool dp_fallback = false;  // dp-cover table was too large; greedy was used
};

// True if a new node of `type` could ever run `pod`: the type's labels (plus any of its
// zones) satisfy the node_selector and every taint is tolerated. Resources are not checked.
bool type_can_host(const NodeType& type, const Pod& pod);

// Which nodes to buy so the pending pods can run. `pending` holds the requests of
// unschedulable pods; pods that fit no type even on an empty node are ignored. At most
// `max_new_nodes` nodes are added. Resources only: the caller passes only types the pods
// can land on (see type_can_host).
//
// Both strategies first size the fleet against the *total* demand, then check it by packing
// the pods first-fit decreasing onto the planned nodes: a total that fits says nothing about
// whether each pod fits on one node (exact heterogeneous bin packing is NP-hard).
//   greedy:   repeatedly buy the type that is cheapest per unit of the dominant resource.
//   dp-cover: cheapest exact cover of the total demand by an unbounded 2-D knapsack.
ScaleUpPlan plan_scale_up(std::span<const NodeType> types, std::span<const Resources> pending,
                          std::string_view strategy, const DpConfig& dp, std::uint32_t max_new_nodes);

// Minimum hourly cost of a node mix whose capacity covers `demand`, in units of
// DpConfig::autoscale_* (demand rounded up, capacity rounded down, so the cover is never
// short). Unbounded 2-D knapsack, O(types * cpu_units * mem_units):
//   dp[c][m] = min over types t of cost_t + dp[max(0, c - tc)][max(0, m - tm)]
// Fills counts_out (per type). Returns -1 if no mix covers the demand. Sets too_large, and
// returns -1, when the table would exceed DpConfig::max_cells.
std::int64_t min_cover_cost_dp(std::span<const NodeType> types, Resources demand, const DpConfig& dp,
                               std::vector<std::uint32_t>& counts_out, bool& too_large);

}  // namespace ksim
