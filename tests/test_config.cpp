#include "ksim/config.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace ksim;

TEST(ConfigTest, ParsesCluster) {
  const char* json = R"({
    "node_types": [{
      "name": "gpu", "cpu_m": 8000, "mem_mib": 32768, "hourly_cost_cents": 90, "initial_count": 3,
      "labels": {"tier": "accel"}, "taints": ["dedicated=gpu"], "zones": ["a", "b"]
    }],
    "autoscaler": {"enabled": true, "min_nodes": 2, "max_nodes": 10, "tick_ms": 5000, "idle_ms": 60000}
  })";
  ClusterConfig c = parse_cluster_config(json, "test.json");
  ASSERT_EQ(c.node_types.size(), 1u);
  const NodeType& t = c.node_types[0];
  EXPECT_EQ(t.name, "gpu");
  EXPECT_EQ(t.allocatable, (Resources{8000, 32768}));
  EXPECT_EQ(t.hourly_cost_cents, 90);
  EXPECT_EQ(t.initial_count, 3u);
  EXPECT_EQ(t.labels.at("tier"), "accel");
  EXPECT_EQ(t.taints, (std::vector<KeyValue>{{"dedicated", "gpu"}}));
  EXPECT_EQ(t.zones, (std::vector<std::string>{"a", "b"}));
  EXPECT_TRUE(c.autoscaler.enabled);
  EXPECT_EQ(c.autoscaler.min_nodes, 2u);
  EXPECT_EQ(c.autoscaler.max_nodes, 10u);
  EXPECT_EQ(c.autoscaler.tick_ms, 5000);
  EXPECT_EQ(c.autoscaler.idle_ms, 60000);
}

TEST(ConfigTest, DefaultsApplied) {
  StrategyConfig s = parse_strategy_config("{}", "s.json");
  EXPECT_EQ(s.name, "default");
  EXPECT_EQ(s.placement, "kube-default");
  EXPECT_EQ(s.search, "segtree");
  EXPECT_EQ(s.sample_percent, 100);
  EXPECT_EQ(s.score_weights.least_allocated, 1);
  EXPECT_EQ(s.score_weights.most_allocated, 0);
  EXPECT_EQ(s.score_weights.balanced_allocation, 1);
  EXPECT_EQ(s.preemption, "greedy");
  EXPECT_EQ(s.autoscaler, "greedy");
  EXPECT_EQ(s.dp.preempt_cpu_unit_m, 100);
  EXPECT_EQ(s.dp.preempt_mem_unit_mib, 256);
  EXPECT_EQ(s.dp.autoscale_cpu_unit_m, 1000);
  EXPECT_EQ(s.dp.autoscale_mem_unit_mib, 1024);
  EXPECT_EQ(s.dp.max_cells, 4'000'000);
  EXPECT_EQ(s.backoff.initial_ms, 1000);
  EXPECT_EQ(s.backoff.max_ms, 10000);
  EXPECT_EQ(s.threads, 1u);
  EXPECT_EQ(s.seed, 42u);
  EXPECT_EQ(s.timeline_interval_ms, 60000);
}

TEST(ConfigTest, ParsesStrategyOverrides) {
  StrategyConfig s = parse_strategy_config(
      R"({"name":"dp","placement":"ffd-batch","search":"linear","sample_percent":10,
          "score_weights":{"most_allocated":2},"preemption":"dp-knapsack","autoscaler":"dp-cover",
          "dp":{"max_cells":99},"backoff":{"initial_ms":5},"threads":8})",
      "s.json");
  EXPECT_EQ(s.name, "dp");
  EXPECT_EQ(s.placement, "ffd-batch");
  EXPECT_EQ(s.search, "linear");
  EXPECT_EQ(s.sample_percent, 10);
  EXPECT_EQ(s.score_weights.most_allocated, 2);
  EXPECT_EQ(s.score_weights.least_allocated, 1);
  EXPECT_EQ(s.preemption, "dp-knapsack");
  EXPECT_EQ(s.autoscaler, "dp-cover");
  EXPECT_EQ(s.dp.max_cells, 99);
  EXPECT_EQ(s.backoff.initial_ms, 5);
  EXPECT_EQ(s.threads, 8u);
}

TEST(ConfigTest, UnknownStrategyRejected) {
  try {
    parse_strategy_config(R"({"placement":"magic"})", "s.json");
    FAIL() << "expected InputError";
  } catch (const InputError& e) {
    EXPECT_NE(std::string(e.what()).find("placement"), std::string::npos) << e.what();
    EXPECT_NE(std::string(e.what()).find("s.json"), std::string::npos) << e.what();
  }
  EXPECT_THROW(parse_strategy_config(R"({"sample_percent":0})", "s"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"threads":0})", "s"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"dp":{"preempt_cpu_unit_m":0}})", "s"), InputError);
}

TEST(ConfigTest, NonPositiveResourcesRejected) {
  EXPECT_THROW(parse_cluster_config(R"({"node_types":[{"name":"x","cpu_m":0,"mem_mib":1}]})", "c"), InputError);
  EXPECT_THROW(parse_cluster_config(
                   R"({"node_types":[{"name":"x","cpu_m":1,"mem_mib":1},{"name":"x","cpu_m":1,"mem_mib":1}]})", "c"),
               InputError);
  EXPECT_THROW(parse_cluster_config(R"({"node_types":[{"name":"x","cpu_m":1,"mem_mib":1,"taints":["bad"]}]})", "c"),
               InputError);
}

TEST(ConfigTest, InvalidJsonRejected) {
  EXPECT_THROW(parse_cluster_config("{not json", "c"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"threads":"eight"})", "s"), InputError);
}

TEST(ConfigTest, ExamplesParse) {
  const std::string dir = std::string(KSIM_SOURCE_DIR) + "/examples/";
  ClusterConfig c = load_cluster_config(dir + "cluster.json");
  EXPECT_EQ(c.node_types.size(), 2u);
  StrategyConfig s = load_strategy_config(dir + "strategy-default.json");
  EXPECT_EQ(s.name, "kube-default");
  EXPECT_THROW(load_cluster_config(dir + "does-not-exist.json"), InputError);
}

// Integers must be JSON integers that fit the field: nothing is narrowed or wrapped silently.
TEST(ConfigTest, RejectsNarrowingAndOutOfRange) {
  EXPECT_THROW(parse_strategy_config(R"({"threads":-1})", "s"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"threads":100000})", "s"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"dp":{"max_cells":10000000000}})", "s"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"timeline_interval_ms":4611686018427387904})", "s"), InputError);
  EXPECT_THROW(parse_strategy_config(R"({"backoff":{"initial_ms":1.5}})", "s"), InputError);
  EXPECT_THROW(parse_cluster_config(R"({"node_types":[{"name":"x","cpu_m":1.9,"mem_mib":1}]})", "c"), InputError);
  EXPECT_THROW(parse_cluster_config(R"({"node_types":[{"name":"x","cpu_m":1,"mem_mib":4611686018427387904}]})", "c"),
               InputError);
  EXPECT_THROW(parse_cluster_config(R"({"node_types":[{"name":"x","cpu_m":1,"mem_mib":1,"initial_count":-1}]})", "c"),
               InputError);
  EXPECT_THROW(parse_cluster_config(R"({"autoscaler":{"enabled":true,"max_nodes":-1}})", "c"), InputError);
}
