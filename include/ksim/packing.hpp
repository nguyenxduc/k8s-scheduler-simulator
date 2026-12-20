#pragma once

#include "ksim/types.hpp"

#include <cstdint>
#include <span>

namespace ksim {

// Share of `reference` that `item` needs in its larger dimension, in permille. Lets CPU and
// memory be compared on one scale when sorting "largest first".
std::int64_t dominant_share_permille(Resources item, Resources reference);
// part / whole in permille; 0 when whole is 0 (a node with none of a resource).
std::int64_t permille(std::int64_t part, std::int64_t whole);

// First-fit decreasing: sort by dominant share (largest first), put each item in the first
// bin it fits. O(n * bins). The classic packing heuristic; not always optimal.
// Throws std::invalid_argument if an item does not fit an empty bin.
std::uint32_t ffd_bin_count(std::span<const Resources> items, Resources bin);

// Exact minimum number of bins, as an offline baseline for the heuristics. Bitmask DP over
// subsets: fits[S] says whether subset S fits one bin, and
//   dp[S] = 1 + min dp[S \ T] over subsets T of S that contain S's lowest item and fit one bin.
// Enumerating submasks of every mask is O(3^n), so n <= 16. (The O(2^n * n) "last bin load"
// DP is only exact with one resource dimension.) Throws std::invalid_argument past 16 items.
std::uint32_t optimal_bin_count(std::span<const Resources> items, Resources bin);

}  // namespace ksim
