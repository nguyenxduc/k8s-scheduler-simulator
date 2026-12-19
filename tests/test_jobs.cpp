#include "ksim/jobs.hpp"

#include "ksim/generator.hpp"
#include "ksim/playground.hpp"
#include "ksim/simulator.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace ksim;

namespace {

const std::filesystem::path kExamples = std::filesystem::path(KSIM_SOURCE_DIR) / "examples";

Playground empty_playground() {
  ClusterConfig c;
  NodeType t;
  t.name = "small";
  t.allocatable = {4000, 16384};
  t.hourly_cost_cents = 20;
  c.node_types.push_back(t);  // initial_count 0: no nodes
  return Playground(c, StrategyConfig{});
}

JobStatus wait_finished(const JobRunner& runner, const std::string& id) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  for (;;) {
    JobStatus s = runner.status(id);
    if (s.state != "running") return s;
    if (std::chrono::steady_clock::now() > deadline) ADD_FAILURE() << "job still running";
    if (std::chrono::steady_clock::now() > deadline) return s;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

JobRunner make_runner() { return JobRunner(kExamples, load_cluster_config(kExamples / "cluster.json")); }

std::vector<StrategyConfig> bundled_strategies() {
  return {load_strategy_config(kExamples / "strategy-default.json"), load_strategy_config(kExamples / "strategy-firstfit.json")};
}

}  // namespace

TEST(JobsTest, SampleCompareMatchesCli) {
  JobRunner runner = make_runner();
  Playground pg = empty_playground();
  const auto strategies = bundled_strategies();
  const JobStatus s = wait_finished(runner, runner.start({"sample", 0, false, strategies}, pg));
  ASSERT_EQ(s.state, "done") << s.error;
  ASSERT_EQ(s.rows.size(), strategies.size());
  EXPECT_DOUBLE_EQ(s.progress, 1.0);

  // Same input the `compare` command builds, run through the same Simulator.
  SimInput input;
  input.cluster = load_cluster_config(kExamples / "cluster.json");
  input.pods = load_trace(kExamples / "sample-trace.csv");
  for (std::size_t i = 0; i < strategies.size(); ++i) {
    Simulator sim(input, strategies[i]);
    const Summary expected = sim.run();
    EXPECT_EQ(s.rows[i].strategy, strategies[i].name);
    EXPECT_EQ(summary_to_json_without_wall(s.rows[i].summary), summary_to_json_without_wall(expected));
    ASSERT_TRUE(s.rows[i].cost_usd.has_value());
    EXPECT_DOUBLE_EQ(*s.rows[i].cost_usd, expected.cost_dollars);
    ASSERT_EQ(s.rows[i].timeline.size(), sim.timeline().size());
    EXPECT_EQ(s.rows[i].timeline.back().running_pods, sim.timeline().back().running_pods);
  }
}

TEST(JobsTest, ProgressReachesOne) {
  SimInput input;
  input.cluster = load_cluster_config(kExamples / "cluster.json");
  input.pods = load_trace(kExamples / "sample-trace.csv");
  std::vector<double> seen;
  SimOptions opt;
  opt.on_progress = [&](double p) { seen.push_back(p); };
  Simulator(input, load_strategy_config(kExamples / "strategy-default.json"), opt).run();
  ASSERT_FALSE(seen.empty());
  EXPECT_DOUBLE_EQ(seen.back(), 1.0);
  EXPECT_LE(seen.size(), 102u);  // at most every 1%, plus the final report
  for (std::size_t i = 1; i < seen.size(); ++i) EXPECT_GE(seen[i], seen[i - 1]);

  JobRunner runner = make_runner();
  Playground pg = empty_playground();
  const JobStatus s = wait_finished(runner, runner.start({"generate", 200, false, {StrategyConfig{}}}, pg));
  EXPECT_EQ(s.state, "done") << s.error;
  EXPECT_DOUBLE_EQ(s.progress, 1.0);
}

TEST(JobsTest, CancelStopsRun) {
  JobRunner runner = make_runner();
  Playground pg = empty_playground();
  const std::string id = runner.start({"alibaba", 0, false, bundled_strategies()}, pg);
  runner.cancel(id);
  const JobStatus s = wait_finished(runner, id);
  EXPECT_EQ(s.state, "cancelled");
  EXPECT_LT(s.progress, 1.0);
}

TEST(JobsTest, SecondJobRejectedWhileRunning) {
  JobRunner runner = make_runner();
  Playground pg = empty_playground();
  const std::string id = runner.start({"alibaba", 0, false, bundled_strategies()}, pg);
  EXPECT_THROW(runner.start({"sample", 0, false, bundled_strategies()}, pg), InputError);
  runner.cancel(id);
  wait_finished(runner, id);
  const std::string next = runner.start({"generate", 50, false, {StrategyConfig{}}}, pg);
  EXPECT_NE(next, id);
  EXPECT_EQ(wait_finished(runner, next).state, "done");
}

TEST(JobsTest, GenerateCapped) {
  JobRunner runner = make_runner();
  Playground pg = empty_playground();
  EXPECT_THROW(runner.start({"generate", 100001, false, {StrategyConfig{}}}, pg), InputError);
  EXPECT_THROW(runner.start({"generate", 0, false, {StrategyConfig{}}}, pg), InputError);
  EXPECT_THROW(runner.start({"bogus", 0, false, {StrategyConfig{}}}, pg), InputError);
  EXPECT_THROW(runner.start({"sample", 0, false, {}}, pg), InputError);
}

TEST(JobsTest, UnpricedPlaygroundNodesGiveNoCost) {
  JobRunner runner = make_runner();
  Playground pg = empty_playground();
  pg.add_local_node({"priced", {4000, 16384}, {}, {}, true}, 25);
  pg.add_local_node({"free-range", {4000, 16384}, {}, {}, true}, std::nullopt);

  JobStatus s = wait_finished(runner, runner.start({"generate", 50, true, {StrategyConfig{}}}, pg));
  ASSERT_EQ(s.state, "done") << s.error;
  ASSERT_EQ(s.rows.size(), 1u);
  EXPECT_FALSE(s.rows[0].cost_usd.has_value());
  ASSERT_EQ(s.unpriced_nodes.size(), 1u);
  EXPECT_EQ(s.unpriced_nodes[0], "free-range");

  pg.set_node_price("free-range", 10);
  s = wait_finished(runner, runner.start({"generate", 50, true, {StrategyConfig{}}}, pg));
  ASSERT_EQ(s.state, "done") << s.error;
  EXPECT_TRUE(s.rows[0].cost_usd.has_value());
  EXPECT_TRUE(s.unpriced_nodes.empty());
}

TEST(JobsTest, UnknownIdAndFailure) {
  JobRunner runner = make_runner();
  EXPECT_THROW(runner.status("nope"), NotFound);
  EXPECT_THROW(runner.cancel("nope"), NotFound);
  Playground pg = empty_playground();  // no nodes to start from
  EXPECT_THROW(runner.start({"sample", 0, true, {StrategyConfig{}}}, pg), InputError);

  JobRunner broken(kExamples / "missing", ClusterConfig{});
  const JobStatus s = wait_finished(broken, broken.start({"sample", 0, false, {StrategyConfig{}}}, pg));
  EXPECT_EQ(s.state, "failed");
  EXPECT_FALSE(s.error.empty());
}

TEST(JobsTest, AutoscalerNeverBuysPlaygroundTypes) {
  ClusterConfig types = load_cluster_config(kExamples / "cluster.json");
  types.autoscaler.min_nodes = 0;
  JobRunner runner(kExamples, types);
  Playground pg = empty_playground();
  // A huge 1-cent node would be the autoscaler's favourite buy if it were for sale.
  pg.add_local_node({"huge-cheap", {64000, 262144}, {}, {}, true}, 1);
  const JobStatus s = wait_finished(runner, runner.start({"generate", 3000, true, {StrategyConfig{}}}, pg));
  ASSERT_EQ(s.state, "done") << s.error;
  ASSERT_EQ(s.rows.size(), 1u);
  EXPECT_GT(s.rows[0].summary.nodes_added, 0u);  // the trace forces a scale-up

  // Reference: the same cluster built by hand, playground type explicitly not for sale.
  SimInput in;
  in.cluster = types;
  for (NodeType& t : in.cluster.node_types) t.initial_count = 0;
  NodeType huge;
  huge.name = "huge-cheap";
  huge.allocatable = {64000, 262144};
  huge.hourly_cost_cents = 1;
  huge.initial_count = 1;
  huge.buyable = false;
  in.cluster.node_types.push_back(huge);
  GeneratorConfig g;
  g.pods = 3000;
  in.pods = generate_trace(g);
  const Summary expected = Simulator(in, StrategyConfig{}).run();
  EXPECT_EQ(summary_to_json_without_wall(s.rows[0].summary), summary_to_json_without_wall(expected));
  // Bought nodes come only from the cluster file: peak is more than the single playground node.
  EXPECT_GT(s.rows[0].summary.nodes_peak, 1u);
}

TEST(JobsTest, TypeNameClashRejected) {
  JobRunner runner = make_runner();  // cluster.json has types "small" and "large"
  Playground pg = empty_playground();
  pg.add_local_node({"small", {4000, 16384}, {}, {}, true}, 20);
  EXPECT_THROW(runner.start({"sample", 0, true, {StrategyConfig{}}}, pg), InputError);
}
