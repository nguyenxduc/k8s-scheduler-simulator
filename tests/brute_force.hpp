#pragma once

// Exhaustive reference solvers. Exponential, only for tiny inputs: they exist to prove the
// DP implementations exact.

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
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

// Cheapest node mix (0..8 of each type) covering `demand`, in the same rounded units as
// min_cover_cost_dp: demand rounded up, capacity rounded down. -1 if nothing covers it.
inline std::int64_t brute_force_min_cover_cost(std::span<const NodeType> types, Resources demand, const DpConfig& dp) {
  const std::int64_t need_c = (demand.cpu_m + dp.autoscale_cpu_unit_m - 1) / dp.autoscale_cpu_unit_m;
  const std::int64_t need_m = (demand.mem_mib + dp.autoscale_mem_unit_mib - 1) / dp.autoscale_mem_unit_mib;
  std::vector<std::int64_t> k(types.size(), 0);
  std::int64_t best = -1;
  while (true) {
    std::int64_t c = 0, m = 0, g = 0, cost = 0;
    for (std::size_t t = 0; t < types.size(); ++t) {
      c += k[t] * (types[t].allocatable.cpu_m / dp.autoscale_cpu_unit_m);
      m += k[t] * (types[t].allocatable.mem_mib / dp.autoscale_mem_unit_mib);
      g += k[t] * types[t].allocatable.gpu;
      cost += k[t] * types[t].hourly_cost_cents;
    }
    if (c >= need_c && m >= need_m && g >= demand.gpu && (best < 0 || cost < best)) best = cost;
    std::size_t t = 0;  // odometer increment over 0..8 per type
    while (t < k.size() && ++k[t] > 8) k[t++] = 0;
    if (t == k.size()) return best;
  }
}

}  // namespace ksim::brute
