#include "ksim/preemption.hpp"

#include "brute_force.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <random>
#include <vector>

using namespace ksim;

namespace {

class PreemptionTest : public ::testing::Test {
 protected:
  void SetUp() override { reset(); }
  void reset() {
    NodeType t;
    t.name = "n";
    t.allocatable = {4000, 8192};
    state = std::make_unique<ClusterState>(std::vector<NodeType>{t});
    state->add_node(0, 0);
  }
  PodId run(std::int64_t cpu, std::int32_t priority, std::int64_t mem = 256) {
    Pod p;
    p.requests = {cpu, mem};
    p.priority = priority;
    p.duration_ms = 1;
    PodId id = state->add_pod(p);
    state->bind(id, 0, 0);
    return id;
  }
  Pod preemptor(std::int64_t cpu, std::int32_t priority = 100, std::int64_t mem = 256) {
    Pod p;
    p.requests = {cpu, mem};
    p.priority = priority;
    p.duration_ms = 1;
    return p;
  }
  std::int64_t cost(const std::vector<PodId>& victims) const {
    std::int64_t c = 0;
    for (PodId v : victims) c += victim_cost(state->pod(v));
    return c;
  }
  std::unique_ptr<ClusterState> state;
  DpConfig dp;
};

}  // namespace

TEST_F(PreemptionTest, GreedyEvictsLowestFirst) {
  PodId low = run(2000, 10);
  run(2000, 20);
  EXPECT_EQ(victims_greedy(*state, preemptor(2000), 0), (std::vector<PodId>{low}));
}

TEST_F(PreemptionTest, GreedyReprieves) {
  run(500, 1);
  PodId mid = run(3000, 2);
  run(500, 3);
  EXPECT_EQ(victims_greedy(*state, preemptor(3000), 0), (std::vector<PodId>{mid}));
}

TEST_F(PreemptionTest, NoLowerPriorityNoPlan) {
  run(4000, 100);
  EXPECT_EQ(victims_greedy(*state, preemptor(1000, 100), 0), std::nullopt);
  EXPECT_EQ(victims_dp(*state, preemptor(1000, 100), 0, dp).victims, std::nullopt);
}

TEST_F(PreemptionTest, DpBeatsGreedy) {
  for (int i = 0; i < 4; ++i) run(500, 0);
  PodId big = run(2000, 1);
  auto greedy = victims_greedy(*state, preemptor(2000), 0);
  ASSERT_TRUE(greedy);
  EXPECT_EQ(greedy->size(), 4u);
  EXPECT_EQ(cost(*greedy), 4);
  DpVictims d = victims_dp(*state, preemptor(2000), 0, dp);
  EXPECT_FALSE(d.too_large);
  EXPECT_EQ(d.victims, (std::vector<PodId>{big}));
  EXPECT_EQ(cost(*d.victims), 2);
}

TEST_F(PreemptionTest, NothingNeededWhenItFits) {
  run(1000, 0);
  EXPECT_EQ(victims_dp(*state, preemptor(1000), 0, dp).victims, std::vector<PodId>{});
  EXPECT_EQ(victims_greedy(*state, preemptor(1000), 0), std::vector<PodId>{});
}

TEST_F(PreemptionTest, DpMatchesBruteForceRandom) {
  std::mt19937_64 rng(1234);
  auto pick = [&](std::int64_t lo, std::int64_t hi) { return lo + static_cast<std::int64_t>(rng() % (hi - lo + 1)); };
  for (int round = 0; round < 500; ++round) {
    reset();
    const int pods = static_cast<int>(pick(1, 12));
    for (int i = 0; i < pods; ++i) {
      const Resources req{pick(1, 15) * 100, pick(1, 8) * 256};
      if (!fits_in(req, state->free(0))) continue;
      run(req.cpu_m, static_cast<std::int32_t>(pick(-5, 9)), req.mem_mib);  // negatives are valid in Kubernetes
    }
    const Pod p = preemptor(pick(1, 40) * 100, static_cast<std::int32_t>(pick(0, 10)), pick(1, 32) * 256);
    const auto expected = brute::brute_force_min_victim_cost(*state, p, 0);
    const DpVictims got = victims_dp(*state, p, 0, dp);
    ASSERT_FALSE(got.too_large);
    ASSERT_EQ(got.victims.has_value(), expected.has_value()) << "round " << round;
    if (expected) {
      EXPECT_EQ(cost(*got.victims), *expected) << "round " << round;
      Resources freed = state->free(0);
      for (PodId v : *got.victims) freed += state->pod(v).requests;
      EXPECT_TRUE(fits_in(p.requests, freed)) << "round " << round;
    }
  }
}

TEST_F(PreemptionTest, DpTooLargeFallsBack) {
  PodId low = run(2000, 10);
  run(2000, 20);
  dp.max_cells = 10;
  EXPECT_TRUE(victims_dp(*state, preemptor(2000), 0, dp).too_large);
  bool fallback = false;
  std::vector<NodeId> candidates = {0};
  auto plan = plan_preemption(*state, preemptor(2000), "dp-knapsack", dp, candidates, fallback);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(fallback);
  EXPECT_EQ(plan->victims, (std::vector<PodId>{low}));
}

TEST_F(PreemptionTest, PlanPicksCheapestNode) {
  state->add_node(0, 0);
  run(4000, 50);  // node 0: expensive victim
  Pod cheap;
  cheap.requests = {4000, 256};
  cheap.priority = 1;
  cheap.duration_ms = 1;
  PodId c = state->add_pod(cheap);
  state->bind(c, 1, 0);  // node 1: cheap victim
  bool fallback = false;
  std::vector<NodeId> candidates = {0, 1};
  auto plan = plan_preemption(*state, preemptor(1000), "greedy", dp, candidates, fallback);
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->node, NodeId{1});
  EXPECT_EQ(plan->cost, 2);
  EXPECT_FALSE(fallback);
}

// The DP is a library function: an absurd request must report too_large, never index past
// its table (the size math once wrapped around int64 and wrote out of bounds).
TEST_F(PreemptionTest, DpHugeNeedIsTooLarge) {
  run(100, 0, 256);
  const DpVictims r = victims_dp(*state, preemptor(106200, 100, std::int64_t{1} << 62), 0, DpConfig{});
  EXPECT_TRUE(r.too_large);
  EXPECT_FALSE(r.victims.has_value());
}

TEST_F(PreemptionTest, NonEvictablePodsAreNeverVictims) {
  ClusterState fixed({});
  fixed.add_node(NodeSpec{.name = "n", .allocatable = {4000, 8192}}, 0);
  for (int i = 0; i < 4; ++i) {
    Pod p = preemptor(1000, 0);
    p.evictable = false;
    fixed.bind(fixed.add_pod(p), 0, 0);
  }
  const Pod high = preemptor(1000, 10);
  EXPECT_EQ(victims_greedy(fixed, high, 0), std::nullopt);
  EXPECT_EQ(victims_dp(fixed, high, 0, dp).victims, std::nullopt);
}

// Kubernetes allows negative priorities (e.g. overprovisioning pods at -10). Their cost used
// to go negative: DP treated unreachable cells as reachable and threw, and both strategies
// preferred evicting more pods.
TEST_F(PreemptionTest, NegativePriorityDpDoesNotThrow) {
  NodeSpec big;
  big.name = "big";
  big.allocatable = {1000, 100000};
  const NodeId n = state->add_node(big, 0);
  Pod low;
  low.requests = {100, 10};
  low.priority = -5;
  state->bind(state->add_pod(low), n, 0);
  const DpVictims d = victims_dp(*state, preemptor(950, 10, 100001), n, dp);  // cannot fit at all
  EXPECT_FALSE(d.victims.has_value());
  EXPECT_FALSE(d.too_large);
}

TEST_F(PreemptionTest, NegativePriorityPrefersFewerVictims) {
  NodeSpec spec;
  spec.allocatable = {1000, 1000};
  spec.name = "a";
  const NodeId a = state->add_node(spec, 0);
  spec.name = "b";
  const NodeId b = state->add_node(spec, 0);
  auto put = [&](NodeId node, std::int64_t r) {
    Pod p;
    p.requests = {r, r};
    p.priority = -10;
    state->bind(state->add_pod(p), node, 0);
  };
  put(a, 1000);
  put(b, 334);
  put(b, 333);
  put(b, 333);
  const std::vector<NodeId> candidates{a, b};
  for (const char* strategy : {"greedy", "dp-knapsack"}) {
    bool fallback = false;
    const auto plan = plan_preemption(*state, preemptor(1000, 0, 1000), strategy, dp, candidates, fallback);
    ASSERT_TRUE(plan.has_value()) << strategy;
    EXPECT_EQ(plan->node, a) << strategy;
    EXPECT_EQ(plan->victims.size(), 1u) << strategy;
  }
}
