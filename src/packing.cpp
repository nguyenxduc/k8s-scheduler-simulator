#include "ksim/packing.hpp"

#include <algorithm>
#include <bit>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace ksim {

std::int64_t permille(std::int64_t part, std::int64_t whole) { return whole == 0 ? 0 : part * 1000 / whole; }

std::int64_t dominant_share_permille(Resources item, Resources reference) {
  return std::max({permille(item.cpu_m, reference.cpu_m), permille(item.mem_mib, reference.mem_mib), permille(item.gpu, reference.gpu)});
}

std::uint32_t ffd_bin_count(std::span<const Resources> items, Resources bin) {
  std::vector<std::size_t> order(items.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
    return dominant_share_permille(items[a], bin) > dominant_share_permille(items[b], bin);
  });
  std::vector<Resources> loads;
  for (std::size_t i : order) {
    if (!fits_in(items[i], bin)) throw std::invalid_argument("ffd_bin_count: item larger than a bin");
    auto it = std::find_if(loads.begin(), loads.end(), [&](Resources load) { return fits_in(load + items[i], bin); });
    if (it == loads.end()) {
      loads.push_back(items[i]);
    } else {
      *it += items[i];
    }
  }
  return static_cast<std::uint32_t>(loads.size());
}

std::uint32_t optimal_bin_count(std::span<const Resources> items, Resources bin) {
  const std::size_t n = items.size();
  if (n > 16) throw std::invalid_argument("optimal_bin_count: at most 16 items");
  for (const Resources& r : items) {
    if (!fits_in(r, bin)) throw std::invalid_argument("optimal_bin_count: item larger than a bin");
  }
  const std::uint32_t full = (1u << n) - 1;
  std::vector<Resources> sum(std::size_t{full} + 1);
  std::vector<bool> fits(std::size_t{full} + 1, true);
  for (std::uint32_t mask = 1; mask <= full; ++mask) {
    const std::uint32_t low = mask & (~mask + 1);
    sum[mask] = sum[mask ^ low] + items[static_cast<std::size_t>(std::countr_zero(low))];
    fits[mask] = fits_in(sum[mask], bin);
  }

  std::vector<std::uint8_t> dp(std::size_t{full} + 1, 0);
  for (std::uint32_t mask = 1; mask <= full; ++mask) {
    const std::uint32_t low = mask & (~mask + 1);
    std::uint8_t best = 255;
    // Forcing the lowest item into the chosen bin avoids counting the same partition in
    // every order.
    for (std::uint32_t sub = mask; sub != 0; sub = (sub - 1) & mask) {
      if ((sub & low) && fits[sub]) best = std::min<std::uint8_t>(best, static_cast<std::uint8_t>(dp[mask ^ sub] + 1));
    }
    dp[mask] = best;
  }
  return dp[full];
}

}  // namespace ksim
