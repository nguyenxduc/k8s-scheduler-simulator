#include "ksim/packing.hpp"

#include "brute_force.hpp"

#include <gtest/gtest.h>

#include <random>
#include <stdexcept>
#include <vector>

using namespace ksim;

namespace {

std::vector<Resources> random_items(std::mt19937_64& rng, std::size_t n, Resources bin) {
  std::vector<Resources> items;
  for (std::size_t i = 0; i < n; ++i) {
    items.push_back({1 + static_cast<std::int64_t>(rng() % bin.cpu_m), 1 + static_cast<std::int64_t>(rng() % bin.mem_mib)});
  }
  return items;
}

}  // namespace

TEST(PackingTest, FfdSimple) {
  std::vector<Resources> items = {{6, 1}, {5, 1}, {4, 1}, {3, 1}, {2, 1}};
  EXPECT_EQ(ffd_bin_count(items, {10, 100}), 2u);
}

TEST(PackingTest, OptimalBeatsFfdCase) {
  // FFD packs 4+4, then 3+3+3, then 3: three bins. Optimal is {4,3,3} twice.
  std::vector<Resources> items = {{4, 1}, {4, 1}, {3, 1}, {3, 1}, {3, 1}, {3, 1}};
  EXPECT_EQ(ffd_bin_count(items, {10, 100}), 3u);
  EXPECT_EQ(optimal_bin_count(items, {10, 100}), 2u);
}

TEST(PackingTest, EmptyInput) {
  EXPECT_EQ(ffd_bin_count({}, {10, 10}), 0u);
  EXPECT_EQ(optimal_bin_count({}, {10, 10}), 0u);
}

TEST(PackingTest, OptimalMatchesBruteForce) {
  std::mt19937_64 rng(99);
  const Resources bin{100, 100};
  for (int round = 0; round < 300; ++round) {
    auto items = random_items(rng, 1 + rng() % 8, bin);
    ASSERT_EQ(optimal_bin_count(items, bin), brute::brute_force_bin_count(items, bin)) << "round " << round;
  }
}

TEST(PackingTest, OptimalNeverWorseThanFfd) {
  std::mt19937_64 rng(5);
  const Resources bin{100, 100};
  for (int round = 0; round < 300; ++round) {
    auto items = random_items(rng, 1 + rng() % 14, bin);
    ASSERT_LE(optimal_bin_count(items, bin), ffd_bin_count(items, bin)) << "round " << round;
  }
}

TEST(PackingTest, RejectsTooMany) {
  std::vector<Resources> items(17, Resources{1, 1});
  EXPECT_THROW(optimal_bin_count(items, {100, 100}), std::invalid_argument);
  EXPECT_THROW(ffd_bin_count(std::vector<Resources>{{101, 1}}, {100, 100}), std::invalid_argument);
}

TEST(PackingTest, DominantShare) {
  EXPECT_EQ(dominant_share_permille({500, 100}, {1000, 1000}), 500);
  EXPECT_EQ(dominant_share_permille({100, 750}, {1000, 1000}), 750);
}

TEST(PackingTest, DominantShareIgnoresZeroReference) {
  EXPECT_EQ(dominant_share_permille({500, 100}, {1000, 0}), 500);
  EXPECT_EQ(dominant_share_permille({0, 0}, {0, 0}), 0);
}
