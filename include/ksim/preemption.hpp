#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ksim {

// Cost of evicting a pod. +1 so even priority-0 pods cost something: the objective then
// also prefers fewer victims among equally-low-priority choices. Negative priorities (valid
// in Kubernetes) count as 0: a cost of 0 or less would reward evicting more pods.
inline std::int64_t victim_cost(const Pod& p) { return std::int64_t{std::max(p.priority, 0)} + 1; }

// kube-scheduler's heuristic. Eligible victims are pods on `node` with lower priority than
// the preemptor. Remove them lowest priority first until the preemptor fits, then "reprieve"
// (put back) every removed pod that turns out not to be needed, highest priority first.
// nullopt if removing every eligible pod is still not enough. Victims sorted by id.
std::optional<std::vector<PodId>> victims_greedy(const ClusterState& state, const Pod& preemptor, NodeId node);

struct DpVictims {
  std::optional<std::vector<PodId>> victims;  // minimum-cost set, sorted by id
  bool too_large = false;                     // table would exceed DpConfig::max_cells
};

// Exact minimum-cost victim set: a 0/1 knapsack in "cover" form over two dimensions
// (free at least the missing CPU and memory, minimizing total victim cost). Resources are
// quantized to DpConfig units: the missing amount rounds up and what a victim frees rounds
// down, so every answer is a valid preemption. It is exact on that unit grid only: with
// many small victims the rounding can lose enough capacity that greedy, which works on exact
// amounts, finds a cheaper set (see bench_preemption.cpp; finer units close the gap).
DpVictims victims_dp(const ClusterState& state, const Pod& preemptor, NodeId node, const DpConfig& dp);

struct PreemptionPlan {
  NodeId node = 0;
  std::vector<PodId> victims;
  std::int64_t cost = 0;
};

// Runs `strategy` ("greedy" | "dp-knapsack") on every candidate node and keeps the cheapest
// plan (ties: lowest node id). For dp-knapsack, a node whose table is too large, or where
// rounding hides a solution greedy can find, falls back to greedy and sets dp_fallback.
std::optional<PreemptionPlan> plan_preemption(const ClusterState& state, const Pod& preemptor,
                                              std::string_view strategy, const DpConfig& dp,
                                              std::span<const NodeId> candidates, bool& dp_fallback);

}  // namespace ksim
