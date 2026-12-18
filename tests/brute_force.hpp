#pragma once

// Exhaustive reference solvers. Exponential, only for tiny inputs: they exist to prove the
// DP implementations exact.

#include "ksim/cluster_state.hpp"
#include "ksim/preemption.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace ksim::brute {

// Minimum total victim cost (priority + 1 each) over all subsets of lower-priority pods on
// `node` whose removal lets `preemptor` fit. nullopt if no subset works.
inline std::optional<std::int64_t> brute_force_min_victim_cost(const ClusterState& state, const Pod& preemptor,
                                                               NodeId node) {
  std::vector<PodId> eligible;
  for (PodId p : state.node(node).pods) {
    if (state.pod(p).priority < preemptor.priority) eligible.push_back(p);
  }
  const Resources free = state.free(node);
  std::optional<std::int64_t> best;
  for (std::uint32_t mask = 0; mask < (1u << eligible.size()); ++mask) {
    Resources freed = free;
    std::int64_t cost = 0;
    for (std::size_t i = 0; i < eligible.size(); ++i) {
      if (mask & (1u << i)) {
        freed += state.pod(eligible[i]).requests;
        cost += victim_cost(state.pod(eligible[i]));
      }
    }
    if (fits_in(preemptor.requests, freed) && (!best || cost < *best)) best = cost;
  }
  return best;
}

namespace detail {
inline void assign_items(std::span<const Resources> items, Resources bin, std::size_t i, std::vector<Resources>& bins,
                         std::uint32_t& best) {
  if (bins.size() >= best) return;  // cannot improve
  if (i == items.size()) {
    best = static_cast<std::uint32_t>(bins.size());
    return;
  }
  // Index, not reference: the recursion push_backs into `bins` and may reallocate it.
  for (std::size_t k = 0; k < bins.size(); ++k) {
    if (fits_in(bins[k] + items[i], bin)) {
      bins[k] += items[i];
      assign_items(items, bin, i + 1, bins, best);
      bins[k] -= items[i];
    }
  }
  bins.push_back(items[i]);
  assign_items(items, bin, i + 1, bins, best);
  bins.pop_back();
}
}  // namespace detail

// Fewest identical bins holding all items, by trying every assignment.
inline std::uint32_t brute_force_bin_count(std::span<const Resources> items, Resources bin) {
  std::uint32_t best = static_cast<std::uint32_t>(items.size());
  std::vector<Resources> bins;
  detail::assign_items(items, bin, 0, bins, best);
  return best;
}

}  // namespace ksim::brute
