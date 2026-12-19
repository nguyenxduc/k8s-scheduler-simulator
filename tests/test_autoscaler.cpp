#include "ksim/autoscaler.hpp"

#include "brute_force.hpp"

#include <gtest/gtest.h>

#include <numeric>
#include <random>
#include <vector>

using namespace ksim;

namespace {

NodeType type(std::int64_t cpu, std::int64_t mem, std::int64_t cents) {
  NodeType t;
  t.name = "t" + std::to_string(cpu);
  t.allocatable = {cpu, mem};
  t.hourly_cost_cents = cents;
  return t;
}

std::uint32_t total(const ScaleUpPlan& p) {
  return std::accumulate(p.add_per_type.begin(), p.add_per_type.end(), 0u);
}

const std::vector<NodeType> kSmallLarge = {type(4000, 16384, 20), type(16000, 65536, 70)};

}  // namespace

TEST(AutoscalerTest, GreedyCheapestPerUnit) {
  const std::vector<Resources> pending(4, Resources{4000, 8192});
  const ScaleUpPlan p = plan_scale_up(kSmallLarge, pending, "greedy", DpConfig{}, 100);
  EXPECT_EQ(p.add_per_type, (std::vector<std::uint32_t>{0, 1}));
  EXPECT_EQ(p.hourly_cost_cents, 70);
  EXPECT_FALSE(p.dp_fallback);
}

TEST(AutoscalerTest, DpMatchesBruteForceRandom) {
  std::mt19937_64 rng(7);
  auto pick = [&](std::int64_t lo, std::int64_t hi) { return lo + static_cast<std::int64_t>(rng() % (hi - lo + 1)); };
  const DpConfig dp;
  for (int c = 0; c < 200; ++c) {
    std::vector<NodeType> types;
    const int n = static_cast<int>(pick(2, 3));
    for (int i = 0; i < n; ++i) types.push_back(type(pick(1, 8) * 1000, pick(1, 8) * 1024, pick(5, 100)));
    // Every type has >= 1 unit per dimension, so <= 6 nodes of one type cover this demand and
    // the brute force's 0..8 per type cannot miss the optimum.
    const Resources demand{pick(0, 6000), pick(0, 6144)};
    std::vector<std::uint32_t> counts;
    bool too_large = false;
    const std::int64_t got = min_cover_cost_dp(types, demand, dp, counts, too_large);
    ASSERT_FALSE(too_large);
    EXPECT_EQ(got, brute::brute_force_min_cover_cost(types, demand, dp)) << "case " << c;
    std::int64_t cost = 0;
    for (std::size_t t = 0; t < types.size(); ++t) cost += counts[t] * types[t].hourly_cost_cents;
    EXPECT_EQ(cost, got) << "case " << c;  // reconstruction matches the optimum
  }
}

TEST(AutoscalerTest, PlanVerifiedByPacking) {
  // 3 x 2500m = 7500m is covered by 2 nodes of 4000m, but no two pods share a node.
  const std::vector<NodeType> one = {type(4000, 16384, 20)};
  const std::vector<Resources> pending(3, Resources{2500, 1024});
  for (const char* s : {"greedy", "dp-cover"}) {
    const ScaleUpPlan p = plan_scale_up(one, pending, s, DpConfig{}, 100);
    EXPECT_EQ(total(p), 3u) << s;
    EXPECT_EQ(p.hourly_cost_cents, 60) << s;
  }
}

TEST(AutoscalerTest, CapRespected) {
  const std::vector<NodeType> one = {type(4000, 16384, 20)};
  const std::vector<Resources> pending(5, Resources{4000, 1024});
  for (const char* s : {"greedy", "dp-cover"}) {
    EXPECT_EQ(total(plan_scale_up(one, pending, s, DpConfig{}, 1)), 1u) << s;
    EXPECT_EQ(total(plan_scale_up(one, pending, s, DpConfig{}, 0)), 0u) << s;
  }
}

TEST(AutoscalerTest, IgnoresImpossiblePods) {
  const std::vector<Resources> pending = {{64000, 1024}, {1000, 1000000}};
  for (const char* s : {"greedy", "dp-cover"}) {
    const ScaleUpPlan p = plan_scale_up(kSmallLarge, pending, s, DpConfig{}, 100);
    EXPECT_EQ(total(p), 0u) << s;
    EXPECT_EQ(p.hourly_cost_cents, 0) << s;
  }
}

TEST(AutoscalerTest, DpTooLargeFallsBack) {
  DpConfig dp;
  dp.max_cells = 10;
  const std::vector<Resources> pending(4, Resources{4000, 8192});
  const ScaleUpPlan p = plan_scale_up(kSmallLarge, pending, "dp-cover", dp, 100);
  EXPECT_TRUE(p.dp_fallback);
  EXPECT_EQ(p.add_per_type, (std::vector<std::uint32_t>{0, 1}));  // greedy's answer
}

TEST(AutoscalerTest, HugeDemandIsTooLarge) {
  std::vector<std::uint32_t> counts;
  bool too_large = false;
  EXPECT_EQ(min_cover_cost_dp(kSmallLarge, {std::int64_t{1} << 62, std::int64_t{1} << 62}, DpConfig{}, counts,
                              too_large),
            -1);
  EXPECT_TRUE(too_large);
}

// A wrapped (negative) demand must not produce a negative table size.
TEST(AutoscalerTest, NegativeDemandCoversNothing) {
  std::vector<std::uint32_t> counts;
  bool too_large = false;
  EXPECT_EQ(min_cover_cost_dp(kSmallLarge, {-2500, -5000000}, DpConfig{}, counts, too_large), 0);
  EXPECT_FALSE(too_large);
  EXPECT_EQ(counts, (std::vector<std::uint32_t>{0, 0}));
}

// A node type the pod can never land on (selector unmet, taint not tolerated) must not be bought for it.
TEST(AutoscalerTest, TypeCanHostChecksSelectorZonesAndTaints) {
  NodeType t;
  t.labels = {{"disk", "ssd"}};
  t.zones = {"a", "b"};
  t.taints = {KeyValue{"spot", "true"}};
  Pod p;
  p.node_selector = {{"disk", "ssd"}, {"zone", "b"}};
  EXPECT_FALSE(type_can_host(t, p));  // taint not tolerated
  p.tolerations = {KeyValue{"spot", "true"}};
  EXPECT_TRUE(type_can_host(t, p));
  p.node_selector["zone"] = "c";
  EXPECT_FALSE(type_can_host(t, p));  // no such zone
}

TEST(AutoscalerTest, NonBuyableTypeIsNeverChosen) {
  std::vector<NodeType> types = {type(16000, 65536, 0), type(4000, 16384, 20)};  // the free one is not for sale
  types[0].buyable = false;
  const std::vector<Resources> pending(4, Resources{3000, 8192});
  for (const char* s : {"greedy", "dp-cover"}) {
    const ScaleUpPlan p = plan_scale_up(types, pending, s, DpConfig{}, 100);
    EXPECT_EQ(p.add_per_type[0], 0u) << s;
    EXPECT_GT(p.add_per_type[1], 0u) << s;
  }
}
