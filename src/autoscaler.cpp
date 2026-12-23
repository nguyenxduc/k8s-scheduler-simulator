#include "ksim/autoscaler.hpp"

#include "ksim/packing.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

namespace ksim {

namespace {

// a / b rounded up; non-positive demand needs nothing. No `a + b - 1`, which can overflow.
std::int64_t ceil_div(std::int64_t a, std::int64_t b) { return a <= 0 ? 0 : a / b + (a % b != 0); }

// Buys the type cheapest per unit of the remaining demand's dominant resource until the
// demand is covered or the cap is hit. Ratios are compared cross-multiplied: no floats.
std::vector<std::uint32_t> greedy_cover(std::span<const NodeType> types, Resources demand, std::uint32_t cap) {
  std::vector<std::uint32_t> counts(types.size(), 0);
  Resources max_type;
  for (const NodeType& t : types) max_type = max_each(max_type, t.allocatable);
  for (std::uint32_t added = 0; added < cap && !fits_in(demand, {}); ++added) {
    // GPUs first: few types have them, and those types bring CPU and memory along.
    const bool gpu = demand.gpu > 0;
    // Dominant = the larger share of the biggest node: D.cpu / max_cpu >= D.mem / max_mem.
    const bool cpu = demand.cpu_m * max_type.mem_mib >= demand.mem_mib * max_type.cpu_m;
    auto amount = [cpu, gpu](const NodeType& t) {
      return gpu ? t.allocatable.gpu : cpu ? t.allocatable.cpu_m : t.allocatable.mem_mib;
    };
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < types.size(); ++i) {
      if (amount(types[i]) <= 0) continue;
      // cost_i / amount_i < cost_best / amount_best; strict '<' keeps the lower index on ties.
      if (!best || types[i].hourly_cost_cents * amount(types[*best]) <
                       types[*best].hourly_cost_cents * amount(types[i])) {
        best = i;
      }
    }
    if (!best) break;
    ++counts[*best];
    demand = max_each({}, demand - types[*best].allocatable);
  }
  return counts;
}

}  // namespace

std::int64_t min_cover_cost_dp(std::span<const NodeType> types, Resources demand, const DpConfig& dp,
                               std::vector<std::uint32_t>& counts_out, bool& too_large) {
  counts_out.assign(types.size(), 0);
  too_large = false;
  const std::int64_t need_c = ceil_div(demand.cpu_m, dp.autoscale_cpu_unit_m);
  const std::int64_t need_m = ceil_div(demand.mem_mib, dp.autoscale_mem_unit_mib);
  // Checked by division before multiplying, so a huge demand cannot wrap the table size.
  const std::int64_t need_g = std::max<std::int64_t>(0, demand.gpu);  // whole devices: no unit
  if (need_c >= dp.max_cells || need_m >= dp.max_cells || need_g >= dp.max_cells ||
      need_c + 1 > dp.max_cells / (need_m + 1) || need_g + 1 > dp.max_cells / ((need_c + 1) * (need_m + 1))) {
    too_large = true;
    return -1;
  }
  const std::int64_t cols = need_m + 1;
  const std::int64_t plane = (need_c + 1) * cols;
  std::vector<std::int64_t> tc(types.size()), tm(types.size()), tg(types.size());
  for (std::size_t t = 0; t < types.size(); ++t) {
    tc[t] = types[t].allocatable.cpu_m / dp.autoscale_cpu_unit_m;
    tm[t] = types[t].allocatable.mem_mib / dp.autoscale_mem_unit_mib;
    tg[t] = types[t].allocatable.gpu;
  }

  constexpr std::int64_t kInf = std::numeric_limits<std::int64_t>::max() / 4;
  const std::size_t cells = static_cast<std::size_t>((need_g + 1) * plane);
  std::vector<std::int64_t> cost(cells, kInf);
  std::vector<std::uint32_t> choice(cells, 0);
  auto at = [cols, plane](std::int64_t c, std::int64_t m, std::int64_t g) {
    return static_cast<std::size_t>(std::max<std::int64_t>(0, g) * plane + std::max<std::int64_t>(0, c) * cols +
                                    std::max<std::int64_t>(0, m));
  };
  cost[0] = 0;
  // Every dependency (c - tc, m - tm, g - tg) comes earlier in row-major order, as long as the type
  // reduces some remaining demand; a type that reduces nothing would point a cell at itself.
  for (std::int64_t g = 0; g <= need_g; ++g) {
    for (std::int64_t c = 0; c <= need_c; ++c) {
      for (std::int64_t m = 0; m <= need_m; ++m) {
        if (c == 0 && m == 0 && g == 0) continue;
        const std::size_t here = at(c, m, g);
        for (std::size_t t = 0; t < types.size(); ++t) {
          if (!((c > 0 && tc[t] > 0) || (m > 0 && tm[t] > 0) || (g > 0 && tg[t] > 0))) continue;
          const std::int64_t prev = cost[at(c - tc[t], m - tm[t], g - tg[t])];
          if (prev < kInf && prev + types[t].hourly_cost_cents < cost[here]) {
            cost[here] = prev + types[t].hourly_cost_cents;
            choice[here] = static_cast<std::uint32_t>(t);
          }
        }
      }
    }
  }
  if (cost.back() >= kInf) return -1;  // the last cell is the full demand
  for (std::int64_t c = need_c, m = need_m, g = need_g; c > 0 || m > 0 || g > 0;) {
    const std::uint32_t t = choice[at(c, m, g)];
    ++counts_out[t];
    c = std::max<std::int64_t>(0, c - tc[t]);
    m = std::max<std::int64_t>(0, m - tm[t]);
    g = std::max<std::int64_t>(0, g - tg[t]);
  }
  return cost.back();
}

bool type_can_host(const NodeType& type, const Pod& pod) {
  const bool selector_ok = std::all_of(pod.node_selector.begin(), pod.node_selector.end(), [&](const auto& kv) {
    if (kv.first == "zone" && std::find(type.zones.begin(), type.zones.end(), kv.second) != type.zones.end()) {
      return true;
    }
    auto it = type.labels.find(kv.first);
    return it != type.labels.end() && it->second == kv.second;
  });
  // The node would carry one of the type's zones: any one that satisfies the pod will do.
  bool affinity_ok = type.zones.empty() && required_affinity_matches(pod.node_affinity, type.labels);
  for (std::size_t i = 0; i < type.zones.size() && !affinity_ok; ++i) {
    Labels labels = type.labels;
    labels["zone"] = type.zones[i];
    affinity_ok = required_affinity_matches(pod.node_affinity, labels);
  }
  return selector_ok && affinity_ok && std::all_of(type.taints.begin(), type.taints.end(), [&](const KeyValue& taint) {
           return std::find(pod.tolerations.begin(), pod.tolerations.end(), taint) != pod.tolerations.end();
         });
}

namespace {
ScaleUpPlan plan_over(std::span<const NodeType> types, std::span<const Resources> pending, std::string_view strategy,
                      const DpConfig& dp, std::uint32_t max_new_nodes) {
  ScaleUpPlan plan;
  plan.add_per_type.assign(types.size(), 0);

  // Cheapest type that fits a pod on its own; nullopt means the pod is impossible.
  auto cheapest_fit = [&](Resources r) -> std::optional<std::uint32_t> {
    std::optional<std::uint32_t> best;
    for (std::uint32_t t = 0; t < types.size(); ++t) {
      if (fits_in(r, types[t].allocatable) && (!best || types[t].hourly_cost_cents < types[*best].hourly_cost_cents)) {
        best = t;
      }
    }
    return best;
  };
  std::vector<Resources> pods;
  Resources demand;
  Resources reference;
  for (const Resources& r : pending) {
    if (!cheapest_fit(r)) continue;
    pods.push_back(r);
    demand += r;
  }
  for (const NodeType& t : types) reference = max_each(reference, t.allocatable);
  if (pods.empty() || max_new_nodes == 0) return plan;

  std::vector<std::uint32_t> counts;
  if (strategy == "dp-cover") {
    bool too_large = false;
    if (min_cover_cost_dp(types, demand, dp, counts, too_large) < 0) {
      plan.dp_fallback = true;
      counts = greedy_cover(types, demand, max_new_nodes);
    }
  } else if (strategy == "greedy") {
    counts = greedy_cover(types, demand, max_new_nodes);
  } else {
    throw std::invalid_argument("unknown autoscaler strategy: " + std::string(strategy));
  }

  // Planned nodes, in type order, trimmed to the cap.
  struct Bin {
    std::uint32_t type;
    Resources free;
    bool used = false;
  };
  std::vector<Bin> bins;
  for (std::uint32_t t = 0; t < counts.size(); ++t) {
    for (std::uint32_t k = 0; k < counts[t] && bins.size() < max_new_nodes; ++k) {
      bins.push_back({t, types[t].allocatable});
    }
  }

  // First-fit decreasing check: a pod that fits no planned node gets the cheapest type that
  // fits it alone, while the cap allows.
  std::stable_sort(pods.begin(), pods.end(), [&](Resources a, Resources b) {
    return dominant_share_permille(a, reference) > dominant_share_permille(b, reference);
  });
  for (const Resources& r : pods) {
    auto it = std::find_if(bins.begin(), bins.end(), [&](const Bin& b) { return fits_in(r, b.free); });
    if (it == bins.end()) {
      if (bins.size() >= max_new_nodes) continue;
      const std::uint32_t t = *cheapest_fit(r);
      bins.push_back({t, types[t].allocatable});
      it = std::prev(bins.end());
    }
    it->free -= r;
    it->used = true;
  }

  // Nodes no pod landed on are not bought.
  for (const Bin& b : bins) {
    if (!b.used) continue;
    ++plan.add_per_type[b.type];
    plan.hourly_cost_cents += types[b.type].hourly_cost_cents;
  }
  return plan;
}
}  // namespace

ScaleUpPlan plan_scale_up(std::span<const NodeType> types, std::span<const Resources> pending,
                          std::string_view strategy, const DpConfig& dp, std::uint32_t max_new_nodes) {
  std::vector<NodeType> buyable;
  std::vector<std::uint32_t> index;
  for (std::uint32_t t = 0; t < types.size(); ++t) {
    if (types[t].buyable) {
      buyable.push_back(types[t]);
      index.push_back(t);
    }
  }
  ScaleUpPlan inner = plan_over(buyable, pending, strategy, dp, max_new_nodes);
  ScaleUpPlan plan = inner;
  plan.add_per_type.assign(types.size(), 0);
  for (std::size_t i = 0; i < index.size(); ++i) plan.add_per_type[index[i]] = inner.add_per_type[i];
  return plan;
}

}  // namespace ksim
