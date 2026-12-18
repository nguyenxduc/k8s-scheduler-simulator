#include "ksim/generator.hpp"
#include "ksim/simulator.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace ksim;

namespace {

ClusterConfig cluster(std::uint32_t nodes, Resources alloc = {4000, 8192}) {
  NodeType t;
  t.name = "n";
  t.allocatable = alloc;
  t.initial_count = nodes;
  ClusterConfig c;
  c.node_types = {t};
  return c;
}

Pod pod(SimTime arrival, SimTime duration, Resources req, std::int32_t priority = 0) {
  Pod p;
  p.arrival_ms = arrival;
  p.duration_ms = duration;
  p.requests = req;
  p.priority = priority;
  return p;
}

Summary run(SimInput input, StrategyConfig strategy = {}) {
  Simulator sim(std::move(input), std::move(strategy), SimOptions{.check_invariants = true});
  return sim.run();
}

}  // namespace

TEST(SimulatorTest, RunsToCompletion) {
  SimInput in{cluster(2), {}, {}};
  for (int i = 0; i < 10; ++i) in.pods.push_back(pod(i * 10, 100, {500, 512}));
  Summary s = run(in);
  EXPECT_EQ(s.pods_total, 10u);
  EXPECT_EQ(s.pods_scheduled, 10u);
  EXPECT_EQ(s.pods_unschedulable, 0u);
  EXPECT_EQ(s.sim_end_ms, 190);
  EXPECT_GT(s.cpu_util_avg, 0.0);
}

TEST(SimulatorTest, EmptyTrace) {
  Summary s = run(SimInput{cluster(1), {}, {}});
  EXPECT_EQ(s.pods_total, 0u);
  EXPECT_EQ(s.pods_scheduled, 0u);
  EXPECT_EQ(s.sim_end_ms, 0);
  EXPECT_EQ(s.cpu_util_avg, 0.0);
}

TEST(SimulatorTest, ZeroNodes) {
  SimInput in{cluster(0), {pod(0, 10, {1, 1})}, {}};
  Summary s = run(in);
  EXPECT_EQ(s.pods_unschedulable, 1u);
  EXPECT_EQ(s.nodes_peak, 0u);
}

TEST(SimulatorTest, OversizedPodTerminates) {
  SimInput in{cluster(2), {pod(0, 10, {999999, 1}), pod(5, 10, {100, 100})}, {}};
  Summary s = run(in);
  EXPECT_EQ(s.pods_unschedulable, 1u);
  EXPECT_EQ(s.pods_scheduled, 1u);
}

TEST(SimulatorTest, NodeFailureRequeuesPods) {
  StrategyConfig first_fit;
  first_fit.placement = "first-fit";  // put both pods on node 0
  SimInput in{cluster(2), {pod(0, 1000, {1000, 1024}), pod(0, 1000, {1000, 1024})},
              {NodeEvent{100, NodeEvent::Action::Fail, "n-0"}}};
  Simulator sim(in, first_fit, SimOptions{.check_invariants = true});
  Summary s = sim.run();
  EXPECT_EQ(s.pods_scheduled, 2u);
  EXPECT_EQ(s.pods_unschedulable, 0u);
  // Rebound at 100 on node 1; the stale finishes at 1000 must be ignored.
  EXPECT_EQ(s.sim_end_ms, 1100);
  for (PodId p = 0; p < 2; ++p) EXPECT_EQ(sim.state().pod(p).state, PodState::Succeeded);
  EXPECT_FALSE(sim.state().node(0).alive);
}

TEST(SimulatorTest, NodeEventAddsCapacity) {
  SimInput in{cluster(0), {pod(0, 10, {100, 100})}, {NodeEvent{50, NodeEvent::Action::Add, "n"}}};
  Summary s = run(in);
  EXPECT_EQ(s.pods_scheduled, 1u);
  EXPECT_EQ(s.nodes_added, 1u);
  EXPECT_EQ(s.pending_ms_p99, 50 + 1000);  // retried after one backoff once the node appears
}

TEST(SimulatorTest, UnknownNodeEventRejected) {
  SimInput in{cluster(1), {}, {NodeEvent{5, NodeEvent::Action::Fail, "nope"}}};
  Simulator sim(in, StrategyConfig{});
  EXPECT_THROW(sim.run(), InputError);
}

TEST(SimulatorTest, FinishFreesCapacityForSameTimeArrival) {
  SimInput in{cluster(1), {pod(0, 1000, {4000, 8192}), pod(1000, 1000, {4000, 8192})}, {}};
  Summary s = run(in);
  EXPECT_EQ(s.pods_scheduled, 2u);
  EXPECT_EQ(s.pending_ms_p99, 0);
  EXPECT_EQ(s.sim_end_ms, 2000);
}

TEST(SimulatorTest, BackoffRetriesAfterChange) {
  SimInput in{cluster(1), {pod(0, 5000, {4000, 8192}), pod(0, 1000, {4000, 8192})}, {}};
  Summary s = run(in);
  EXPECT_EQ(s.pods_scheduled, 2u);
  EXPECT_EQ(s.pending_ms_p99, 6000);  // A finishes at 5000, B waits one 1000 ms backoff
  EXPECT_EQ(s.sim_end_ms, 7000);
}

TEST(SimulatorTest, TimelineSampled) {
  StrategyConfig st;
  st.timeline_interval_ms = 100;
  SimInput in{cluster(1), {pod(0, 250, {2000, 4096})}, {}};
  Simulator sim(in, st);
  sim.run();
  const auto& rows = sim.timeline();
  ASSERT_EQ(rows.size(), 3u);  // t = 0, 100, 200 (end at 250)
  EXPECT_EQ(rows[1].time_ms, 100);
  EXPECT_DOUBLE_EQ(rows[1].cpu_util, 0.5);
  EXPECT_EQ(rows[1].running_pods, 1u);
}

TEST(SimulatorTest, DeterministicAcrossThreadCounts) {
  GeneratorConfig g;
  g.pods = 5000;
  g.rate_per_s = 200;
  g.mean_duration_ms = 20000;
  g.anti_affinity_percent = 10;
  SimInput in{cluster(500), generate_trace(g), {}};
  for (std::int64_t sample : {100, 30}) {
    StrategyConfig one;
    one.sample_percent = sample;
    StrategyConfig eight = one;
    eight.threads = 8;
    EXPECT_EQ(summary_to_json_without_wall(run(in, one)), summary_to_json_without_wall(run(in, eight)))
        << "sample_percent " << sample;
  }
}

TEST(SimulatorTest, DeterministicAcrossRuns) {
  GeneratorConfig g;
  g.pods = 2000;
  g.seed = 42;
  SimInput in{cluster(10), generate_trace(g), {}};
  EXPECT_EQ(summary_to_json_without_wall(run(in)), summary_to_json_without_wall(run(in)));
}

namespace {

ClusterConfig autoscaled(std::uint32_t initial, std::uint32_t min_nodes, std::uint32_t max_nodes) {
  ClusterConfig c = cluster(initial);
  c.node_types[0].hourly_cost_cents = 20;
  c.autoscaler = AutoscalerConfig{.enabled = true, .min_nodes = min_nodes, .max_nodes = max_nodes,
                                  .tick_ms = 1000, .idle_ms = 5000};
  return c;
}

}  // namespace

TEST(SimulatorAutoscaleTest, ScalesUpWhenFull) {
  std::vector<Pod> pods;
  for (int i = 0; i < 10; ++i) pods.push_back(pod(i, 60000, {2000, 1024}));
  Simulator sim(SimInput{autoscaled(0, 0, 20), pods, {}}, {}, SimOptions{.check_invariants = true});
  Summary s = sim.run();
  EXPECT_GT(s.nodes_added, 0u);
  EXPECT_LE(s.nodes_peak, 20u);
  EXPECT_EQ(s.pods_scheduled, 10u);
  EXPECT_EQ(s.pods_unschedulable, 0u);
}

TEST(SimulatorAutoscaleTest, ScalesDownWhenIdle) {
  std::vector<Pod> pods;
  for (int i = 0; i < 10; ++i) pods.push_back(pod(0, 10000, {2000, 1024}));
  pods.push_back(pod(60000, 1000, {100, 100}));  // keeps the run going past the idle period
  Simulator sim(SimInput{autoscaled(1, 1, 20), pods, {}}, {}, SimOptions{.check_invariants = true});
  Summary s = sim.run();
  EXPECT_GT(s.nodes_removed, 0u);
  EXPECT_EQ(s.pods_scheduled, 11u);
  EXPECT_GE(sim.state().alive_node_count(), 1u);  // min_nodes kept
}

TEST(SimulatorAutoscaleTest, OversizedPodDoesNotScaleForever) {
  SimInput in{autoscaled(1, 0, 50), {pod(0, 10, {999999, 1}), pod(5, 10, {100, 100})}, {}};
  Summary s = run(in);  // must terminate
  EXPECT_EQ(s.nodes_added, 0u);
  EXPECT_EQ(s.pods_unschedulable, 1u);
  EXPECT_EQ(s.pods_scheduled, 1u);
}

TEST(SimulatorAutoscaleTest, IdleChecksDoNotExtendRun) {
  // Scale-down checks after the last pod cannot create work; billing that tail would skew
  // cost and utilization, so the run ends with the workload.
  SimInput in{autoscaled(2, 0, 10), {pod(0, 1000, {100, 100})}, {}};
  Summary s = run(in);
  EXPECT_EQ(s.sim_end_ms, 1000);
}

// Review C1: a pod whose node_selector no node type satisfies used to buy nodes on every tick.
TEST(SimulatorAutoscaleTest, UnhelpablePodDoesNotScale) {
  Pod p = pod(0, 1000, {100, 100});
  p.node_selector = {{"disk", "ssd"}};
  SimInput in{autoscaled(1, 0, 10), {p}, {}};
  Summary s = run(in);  // must terminate
  EXPECT_EQ(s.nodes_added, 0u);
  EXPECT_EQ(s.pods_unschedulable, 1u);
}

// Review I1: pods finishing elsewhere move a waiting pod into backoff; the autoscaler must
// still see it, or scale-up waits until the churn stops.
TEST(SimulatorAutoscaleTest, ScalesUpDuringChurn) {
  SimInput in{autoscaled(1, 0, 10), {pod(0, 60000, {3000, 1000}), pod(10, 1000, {4000, 8192})}, {}};
  for (SimTime t = 20; t < 20000; t += 100) in.pods.push_back(pod(t, 100, {10, 10}));
  Summary s = run(in);
  EXPECT_EQ(s.pods_unschedulable, 0u);
  // Only the big pod waits; its wait is the whole sum.
  EXPECT_LT(s.pending_ms_mean * static_cast<double>(s.pods_total), 5000.0);
}

// A bought node must be used before its idle check: if the pod waited out a backoff longer
// than idle_ms, the node was removed first and the autoscaler bought another, forever.
TEST(SimulatorAutoscaleTest, NewNodeUsedBeforeIdleRemoval) {
  StrategyConfig st;
  st.backoff.initial_ms = 8000;
  st.backoff.max_ms = 8000;
  SimInput in{autoscaled(1, 0, 10), {pod(0, 60000, {3000, 1000}), pod(10, 1000, {4000, 8192})}, {}};
  Summary s = run(in, st);  // must terminate
  EXPECT_EQ(s.nodes_added, 1u);
  EXPECT_EQ(s.pods_unschedulable, 0u);
}

// Review I2: a node that cannot hold the pod even when empty is not a preemption candidate.
TEST(SimulatorTest, DpPreemptionSkipsNodesTooSmall) {
  StrategyConfig st;
  st.preemption = "dp-knapsack";
  SimInput in{cluster(1), {pod(0, 1000, {100, 100}), pod(1, 10, {100'000'000, 100'000'000}, 5)}, {}};
  Summary s = run(in, st);
  EXPECT_EQ(s.pods_unschedulable, 1u);
  EXPECT_EQ(s.dp_fallbacks, 0u);
}

// A trace that never rebased its clock (epoch milliseconds) would otherwise allocate one
// timeline row per interval since 1970.
TEST(SimulatorTest, TimelineRowCapRejected) {
  StrategyConfig s;
  s.timeline_interval_ms = 1;
  SimInput in{cluster(1), {pod(2'000'000, 10, {100, 100})}, {}};
  EXPECT_THROW(run(in, s), InputError);
}
