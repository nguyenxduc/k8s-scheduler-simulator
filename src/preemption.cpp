#include "ksim/preemption.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace ksim {

namespace {

std::vector<PodId> eligible_victims(const ClusterState& state, const Pod& preemptor, NodeId node) {
  std::vector<PodId> eligible;
  for (PodId p : state.node(node).pods) {
    if (state.pod(p).evictable && state.pod(p).priority < preemptor.priority) eligible.push_back(p);
  }
  return eligible;
}

// a / b rounded up; no `a + b - 1`, which overflows for a near INT64_MAX.
std::int64_t ceil_div(std::int64_t a, std::int64_t b) { return a <= 0 ? 0 : a / b + (a % b != 0); }

std::int64_t total_cost(const ClusterState& state, const std::vector<PodId>& victims) {
  std::int64_t cost = 0;
  for (PodId v : victims) cost += victim_cost(state.pod(v));
  return cost;
}

}  // namespace

std::optional<std::vector<PodId>> victims_greedy(const ClusterState& state, const Pod& preemptor, NodeId node) {
  std::vector<PodId> eligible = eligible_victims(state, preemptor, node);
  std::sort(eligible.begin(), eligible.end(), [&](PodId a, PodId b) {
    return std::tuple(state.pod(a).priority, a) < std::tuple(state.pod(b).priority, b);
  });

  Resources free = state.free(node);
  std::vector<PodId> removed;
  for (PodId p : eligible) {
    if (fits_in(preemptor.requests, free)) break;
    free += state.pod(p).requests;
    removed.push_back(p);
  }
  if (!fits_in(preemptor.requests, free)) return std::nullopt;

  std::vector<PodId> victims;
  for (auto it = removed.rbegin(); it != removed.rend(); ++it) {  // highest priority first
    const Resources without = free - state.pod(*it).requests;
    if (fits_in(preemptor.requests, without)) {
      free = without;  // reprieved: it can stay
    } else {
      victims.push_back(*it);
    }
  }
  std::sort(victims.begin(), victims.end());
  return victims;
}

DpVictims victims_dp(const ClusterState& state, const Pod& preemptor, NodeId node, const DpConfig& dp) {
  std::vector<PodId> items = eligible_victims(state, preemptor, node);
  std::sort(items.begin(), items.end());
  const Resources free = state.free(node);
  const Resources missing = preemptor.requests - free;
  const std::int64_t need_c = ceil_div(missing.cpu_m, dp.preempt_cpu_unit_m);
  const std::int64_t need_m = ceil_div(missing.mem_mib, dp.preempt_mem_unit_mib);
  const std::int64_t need_g = std::max<std::int64_t>(0, missing.gpu);  // whole devices: no unit, no rounding
  if (need_c == 0 && need_m == 0 && need_g == 0) return {std::vector<PodId>{}, false};

  // Size checks by division, before any multiplication: a product of huge needs would wrap
  // around int64 and size the tables smaller than the loops below index.
  const auto n = static_cast<std::int64_t>(items.size());
  if (need_c >= dp.max_cells || need_m >= dp.max_cells || need_g >= dp.max_cells) return {std::nullopt, true};
  const std::int64_t depth = need_g + 1;
  if (need_m + 1 > dp.max_cells / depth) return {std::nullopt, true};
  const std::int64_t width = (need_m + 1) * depth;
  if (need_c + 1 > dp.max_cells / width) return {std::nullopt, true};
  const std::int64_t cells = (need_c + 1) * width;  // <= max_cells
  const auto at = [&](std::int64_t c, std::int64_t m, std::int64_t g) {
    return std::max<std::int64_t>(0, c) * width + std::max<std::int64_t>(0, m) * depth + std::max<std::int64_t>(0, g);
  };
  if (n > dp.max_cells / cells) return {std::nullopt, true};

  constexpr std::int64_t kInf = std::numeric_limits<std::int64_t>::max() / 4;
  // dp[c][m][g] = minimum cost to free at least c CPU units, m memory units and g GPUs with the
  // items seen so far (g has one value for a pod that needs no GPU: then it is a 2-D knapsack). Two rolling layers for cost, plus one bit per item per cell so the chosen
  // set can be reconstructed.
  std::vector<std::int64_t> prev(static_cast<std::size_t>(cells), kInf), cur(prev.size());
  prev[0] = 0;
  std::vector<std::uint8_t> take(static_cast<std::size_t>(n * cells), 0);
  std::vector<std::int64_t> fc(items.size()), fm(items.size()), fg(items.size());

  for (std::int64_t i = 0; i < n; ++i) {
    const Pod& v = state.pod(items[static_cast<std::size_t>(i)]);
    fc[static_cast<std::size_t>(i)] = v.requests.cpu_m / dp.preempt_cpu_unit_m;    // rounds down
    fm[static_cast<std::size_t>(i)] = v.requests.mem_mib / dp.preempt_mem_unit_mib;  // rounds down
    fg[static_cast<std::size_t>(i)] = v.requests.gpu;
    const std::int64_t cost = victim_cost(v);
    for (std::int64_t c = 0; c <= need_c; ++c) {
      for (std::int64_t m = 0; m <= need_m; ++m) {
        for (std::int64_t g = 0; g <= need_g; ++g) {
          const std::int64_t here = at(c, m, g);
          const std::int64_t from = at(c - fc[static_cast<std::size_t>(i)], m - fm[static_cast<std::size_t>(i)],
                                       g - fg[static_cast<std::size_t>(i)]);
          const std::int64_t with = prev[static_cast<std::size_t>(from)] + cost;
          if (with < prev[static_cast<std::size_t>(here)]) {
            cur[static_cast<std::size_t>(here)] = with;
            take[static_cast<std::size_t>(i * cells + here)] = 1;
          } else {
            cur[static_cast<std::size_t>(here)] = prev[static_cast<std::size_t>(here)];
          }
        }
      }
    }
    std::swap(prev, cur);
  }

  if (prev[static_cast<std::size_t>(cells - 1)] >= kInf) return {std::nullopt, false};

  std::vector<PodId> victims;
  std::int64_t c = need_c, m = need_m, g = need_g;
  for (std::int64_t i = n - 1; i >= 0; --i) {
    if (take[static_cast<std::size_t>(i * cells + at(c, m, g))]) {
      victims.push_back(items[static_cast<std::size_t>(i)]);
      c = std::max<std::int64_t>(0, c - fc[static_cast<std::size_t>(i)]);
      m = std::max<std::int64_t>(0, m - fm[static_cast<std::size_t>(i)]);
      g = std::max<std::int64_t>(0, g - fg[static_cast<std::size_t>(i)]);
    }
  }
  std::sort(victims.begin(), victims.end());

  Resources freed = free;
  for (PodId v : victims) freed += state.pod(v).requests;
  if (!fits_in(preemptor.requests, freed)) throw std::logic_error("victims_dp: rounding produced an invalid plan");
  return {victims, false};
}

std::optional<PreemptionPlan> plan_preemption(const ClusterState& state, const Pod& preemptor,
                                              std::string_view strategy, const DpConfig& dp,
                                              std::span<const NodeId> candidates, bool& dp_fallback) {
  std::optional<PreemptionPlan> best;
  bool best_fallback = false;
  for (NodeId node : candidates) {
    std::optional<std::vector<PodId>> victims;
    bool fallback = false;
    if (strategy == "dp-knapsack") {
      DpVictims d = victims_dp(state, preemptor, node, dp);
      if (d.too_large) {
        victims = victims_greedy(state, preemptor, node);
        fallback = true;
      } else if (!d.victims) {
        victims = victims_greedy(state, preemptor, node);
        fallback = victims.has_value();
      } else {
        victims = std::move(d.victims);
      }
    } else if (strategy == "greedy") {
      victims = victims_greedy(state, preemptor, node);
    } else {
      throw std::invalid_argument("unknown preemption strategy: " + std::string(strategy));
    }
    if (!victims) continue;
    const std::int64_t cost = total_cost(state, *victims);
    if (!best || cost < best->cost) {
      best = PreemptionPlan{node, std::move(*victims), cost};
      best_fallback = fallback;
    }
  }
  dp_fallback = best && best_fallback;
  return best;
}

}  // namespace ksim
