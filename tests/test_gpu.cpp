// GPU as a third resource dimension, end to end through the engine.

#include "brute_force.hpp"

#include "ksim/autoscaler.hpp"
#include "ksim/config.hpp"
#include "ksim/kube_mapping.hpp"
#include "ksim/node_search.hpp"
#include "ksim/playground.hpp"
#include "ksim/preemption.hpp"
#include "ksim/scheduler.hpp"

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <vector>

using namespace ksim;
using json = nlohmann::json;

namespace {

NodeId add_node(ClusterState& s, Resources r) { return s.add_node({.name = "n" + std::to_string(s.node_count()), .allocatable = r}, 0); }

PodId add_pod(ClusterState& s, Resources r, std::int32_t priority = 0) {
  Pod p;
  p.requests = r;
  p.priority = priority;
  return s.add_pod(p);
}

}  // namespace

TEST(GpuTest, PodGoesOnlyWhereEnoughGpusAreFree) {
  for (const char* placement : {"kube-default", "first-fit", "best-fit"}) {
    ClusterState s({});
    add_node(s, {8000, 16384});
    const NodeId gpu = add_node(s, {8000, 16384, 2});
    StrategyConfig cfg;
    cfg.placement = placement;
    cfg.preemption = "none";
    const auto search = make_node_search("segtree", s);
    s.set_node_listener([&](NodeId n) { search->update(n); });
    Scheduler sched(s, cfg, *search);
    EXPECT_EQ(sched.schedule_one(add_pod(s, {100, 128, 1}), 0).node, gpu) << placement;
    EXPECT_EQ(sched.schedule_one(add_pod(s, {100, 128, 1}), 0).node, gpu) << placement;
    const PodId third = add_pod(s, {100, 128, 1});
    const Explanation ex = sched.explain(third);
    EXPECT_FALSE(ex.chosen) << placement;  // plenty of CPU, no GPU left
    EXPECT_EQ(ex.nodes[1].filters[1].reason, "needs 100m CPU / 128Mi / 1 GPU, free 7800m CPU / 16128Mi / 0 GPU");
    EXPECT_FALSE(sched.schedule_one(third, 0).node);
    EXPECT_FALSE(s.check_invariants());
  }
}

TEST(GpuTest, SegmentTreeMatchesLinearScan) {
  std::mt19937 rng(7);
  auto pick = [&](int n) { return static_cast<std::int64_t>(rng() % static_cast<unsigned>(n)); };
  ClusterState s({});
  for (int i = 0; i < 90; ++i) add_node(s, {1000 * (1 + pick(8)), 1024 * (1 + pick(8)), pick(4)});
  const auto tree = make_node_search("segtree", s);
  const auto linear = make_node_search("linear", s);
  for (int i = 0; i < 300; ++i) {
    const Resources need{1000 * pick(9), 1024 * pick(9), pick(5)};
    std::vector<NodeId> a, b;
    tree->for_each_fit(need, [&](NodeId n) { a.push_back(n); return true; });
    linear->for_each_fit(need, [&](NodeId n) { b.push_back(n); return true; });
    ASSERT_EQ(a, b);
  }
}

TEST(GpuTest, PreemptionDpMatchesBruteForce) {
  std::mt19937 rng(11);
  auto pick = [&](int n) { return static_cast<std::int64_t>(rng() % static_cast<unsigned>(n)); };
  DpConfig dp;
  dp.preempt_cpu_unit_m = 100;
  dp.preempt_mem_unit_mib = 256;  // every amount below is a multiple: the DP is then exact
  int solved = 0;
  for (int round = 0; round < 300; ++round) {
    ClusterState s({});
    const NodeId n = add_node(s, {4000, 8192, 8});
    for (int i = 0; i < 9; ++i) {
      const Resources r{100 * (1 + pick(8)), 256 * (1 + pick(6)), pick(4)};
      if (fits_in(r, s.free(n))) s.bind(add_pod(s, r, static_cast<std::int32_t>(pick(50))), n, 0);
    }
    Pod p;
    p.requests = {100 * pick(40), 256 * pick(32), 1 + pick(8)};
    p.priority = 100;
    const auto best = brute::brute_force_min_victim_cost(s, p, n);
    const DpVictims got = victims_dp(s, p, n, dp);
    ASSERT_FALSE(got.too_large);
    ASSERT_EQ(got.victims.has_value(), best.has_value());
    if (!best) continue;
    ++solved;
    std::int64_t cost = 0;
    Resources freed = s.free(n);
    for (PodId v : *got.victims) {
      cost += victim_cost(s.pod(v));
      freed += s.pod(v).requests;
    }
    ASSERT_EQ(cost, *best) << "round " << round;
    ASSERT_TRUE(fits_in(p.requests, freed));
    const auto greedy = victims_greedy(s, p, n);
    ASSERT_TRUE(greedy);
  }
  EXPECT_GT(solved, 100);
}

TEST(GpuTest, HugeGpuNeedIsTooLargeNotAnOverflow) {
  ClusterState s({});
  const NodeId n = add_node(s, {1000, 1024, 1});
  s.bind(add_pod(s, {1000, 1024, 1}), n, 0);
  Pod p;
  p.requests = {1000, 1024, kMaxResource};
  p.priority = 1;
  EXPECT_TRUE(victims_dp(s, p, n, DpConfig{}).too_large);
}

TEST(GpuTest, AutoscalerCoverMatchesBruteForceAndGreedyBuysGpuNodes) {
  const DpConfig dp;
  std::vector<NodeType> types(3);
  types[0].allocatable = {4000, 8192, 0};
  types[0].hourly_cost_cents = 10;
  types[1].allocatable = {8000, 16384, 1};
  types[1].hourly_cost_cents = 60;
  types[2].allocatable = {16000, 65536, 4};
  types[2].hourly_cost_cents = 190;
  std::mt19937 rng(5);
  for (int i = 0; i < 60; ++i) {
    const Resources demand{static_cast<std::int64_t>(rng() % 24000), static_cast<std::int64_t>(rng() % 49152), static_cast<std::int64_t>(rng() % 7)};
    std::vector<std::uint32_t> counts;
    bool too_large = false;
    ASSERT_EQ(min_cover_cost_dp(types, demand, dp, counts, too_large), brute::brute_force_min_cover_cost(types, demand, dp)) << i;
    ASSERT_FALSE(too_large);
  }
  const std::vector<Resources> pending(3, Resources{500, 512, 1});
  for (const char* strategy : {"greedy", "dp-cover"}) {
    const ScaleUpPlan plan = plan_scale_up(types, pending, strategy, dp, 10);
    EXPECT_EQ(plan.add_per_type[0], 0u) << strategy;  // no GPU: useless here, however cheap
    EXPECT_GE(plan.add_per_type[1] + 4 * plan.add_per_type[2], 3u) << strategy;
  }
}

TEST(GpuTest, ParsedFromConfigAndKubernetes) {
  const ClusterConfig c = parse_cluster_config(
      R"({"node_types":[{"name":"g","cpu_m":1000,"mem_mib":1024,"gpu":4},{"name":"c","cpu_m":1000,"mem_mib":1024}]})", "t");
  EXPECT_EQ(c.node_types[0].allocatable.gpu, 4);
  EXPECT_EQ(c.node_types[1].allocatable.gpu, 0);
  EXPECT_THROW(parse_cluster_config(R"({"node_types":[{"name":"g","cpu_m":1,"mem_mib":1,"gpu":-1}]})", "t"), InputError);

  const json node = {{"metadata", {{"name", "n"}}}, {"status", {{"allocatable", {{"cpu", "8"}, {"memory", "32Gi"}, {"nvidia.com/gpu", "2"}}}}}};
  EXPECT_EQ(map_node(node).spec.allocatable, (Resources{8000, 32768, 2}));
  json pod = {{"metadata", {{"name", "p"}}},
              {"spec", {{"containers", {{{"resources", {{"requests", {{"cpu", "1"}, {"nvidia.com/gpu", "1"}}}}}},
                                        {{"resources", {{"requests", {{"nvidia.com/gpu", "1"}}}}}}}}}}};
  EXPECT_EQ(map_pod(pod).pod.requests, (Resources{1000, 0, 2}));
  pod["spec"]["containers"][0]["resources"]["requests"]["nvidia.com/gpu"] = "500m";
  EXPECT_THROW(map_pod(pod), InputError);
}

TEST(GpuTest, SnapshotKeepsGpusAndOldSnapshotsStillLoad) {
  Playground pg(ClusterConfig{}, StrategyConfig{});
  pg.add_local_node({.name = "g", .allocatable = {4000, 8192, 2}}, std::nullopt);
  Pod p;
  p.requests = {100, 128, 1};
  pg.schedule(pg.add_local_pod(p, "train"));
  json snap = pg.export_snapshot();
  Playground copy(ClusterConfig{}, StrategyConfig{});
  copy.import_snapshot(snap);
  EXPECT_EQ(copy.export_snapshot(), snap);
  EXPECT_EQ(copy.state_json()["nodes"][0]["allocated"]["gpu"], 1);

  snap["nodes"][0]["allocatable"].erase("gpu");
  snap["pods"][0]["requests"].erase("gpu");
  copy.import_snapshot(snap);
  EXPECT_EQ(copy.state_json()["nodes"][0]["allocatable"]["gpu"], 0);
}
