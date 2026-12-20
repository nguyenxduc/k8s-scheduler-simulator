#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <vector>

using namespace ksim;

namespace {

class SchedulerTest : public ::testing::Test {
 protected:
  void init(int nodes, Resources alloc = {4000, 8192}) {
    NodeType t;
    t.name = "n";
    t.allocatable = alloc;
    state = std::make_unique<ClusterState>(std::vector<NodeType>{t});
    for (int i = 0; i < nodes; ++i) state->add_node(0, 0);
    search = make_node_search(config.search, *state);
    state->set_node_listener([this](NodeId n) { search->update(n); });
  }
  Scheduler& scheduler() {
    sched = std::make_unique<Scheduler>(*state, config, *search);
    return *sched;
  }
  PodId pod(Resources req, std::int32_t priority = 0) {
    Pod p;
    p.requests = req;
    p.priority = priority;
    p.duration_ms = 1;
    return state->add_pod(p);
  }
  void occupy(NodeId n, Resources req) { state->bind(pod(req), n, 0); }

  StrategyConfig config;
  std::unique_ptr<ClusterState> state;
  std::unique_ptr<NodeSearch> search;
  std::unique_ptr<Scheduler> sched;
};

}  // namespace

TEST_F(SchedulerTest, KubeDefaultSpreads) {
  init(2);
  Scheduler& s = scheduler();
  EXPECT_EQ(s.schedule_one(pod({1000, 1024}), 0).node, NodeId{0});
  EXPECT_EQ(s.schedule_one(pod({1000, 1024}), 0).node, NodeId{1});
}

TEST_F(SchedulerTest, MostAllocatedPacks) {
  config.score_weights = {0, 1, 0};
  init(2);
  Scheduler& s = scheduler();
  EXPECT_EQ(s.schedule_one(pod({1000, 1024}), 0).node, NodeId{0});
  EXPECT_EQ(s.schedule_one(pod({1000, 1024}), 0).node, NodeId{0});
}

TEST_F(SchedulerTest, FirstFitTakesLowestId) {
  config.placement = "first-fit";
  init(3);
  occupy(0, {4000, 1});
  EXPECT_EQ(scheduler().schedule_one(pod({1000, 1024}), 0).node, NodeId{1});
}

TEST_F(SchedulerTest, BestFitPicksTightest) {
  config.placement = "best-fit";
  init(2);
  occupy(1, {2500, 1024});
  EXPECT_EQ(scheduler().schedule_one(pod({1000, 1024}), 0).node, NodeId{1});
}

TEST_F(SchedulerTest, NoFitReturnsEmpty) {
  init(2);
  ScheduleResult r = scheduler().schedule_one(pod({5000, 1}), 0);
  EXPECT_EQ(r.node, std::nullopt);
  EXPECT_TRUE(r.preempted.empty());
}

TEST_F(SchedulerTest, BindsOnSuccess) {
  init(1);
  PodId p = pod({1000, 1024});
  scheduler().schedule_one(p, 7);
  EXPECT_EQ(state->pod(p).state, PodState::Running);
  EXPECT_EQ(state->pod(p).first_bind_ms, SimTime{7});
}

TEST_F(SchedulerTest, SamplingStopsEarly) {
  init(300);
  for (NodeId n = 0; n < 200; ++n) occupy(n, {2000, 4096});
  EXPECT_GE(*scheduler().schedule_one(pod({100, 100}), 0).node, NodeId{200});
  config.sample_percent = 10;
  EXPECT_LT(*scheduler().schedule_one(pod({100, 100}), 0).node, NodeId{100});
}

TEST_F(SchedulerTest, BatchKeepsInputOrder) {
  config.placement = "first-fit";
  init(1);
  std::vector<PodId> batch = {pod({3000, 1}), pod({3000, 1})};
  std::vector<ScheduleResult> r = scheduler().schedule_batch(batch, 0);
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0].node, NodeId{0});
  EXPECT_EQ(r[1].node, std::nullopt);
}

TEST_F(SchedulerTest, SchedulerPreempts) {
  init(1);
  occupy(0, {2000, 1024});
  occupy(0, {2000, 1024});
  PodId high = pod({2000, 1024}, 1000);
  ScheduleResult r = scheduler().schedule_one(high, 0);
  EXPECT_EQ(r.node, NodeId{0});
  EXPECT_EQ(r.preempted.size(), 1u);
  EXPECT_EQ(state->pod(r.preempted[0]).state, PodState::Pending);
  EXPECT_EQ(state->pod(high).state, PodState::Running);
  EXPECT_EQ(state->check_invariants(), std::nullopt);
}

TEST_F(SchedulerTest, PreemptionNoneLeavesPending) {
  config.preemption = "none";
  init(1);
  occupy(0, {4000, 1024});
  ScheduleResult r = scheduler().schedule_one(pod({2000, 1024}, 1000), 0);
  EXPECT_EQ(r.node, std::nullopt);
  EXPECT_TRUE(r.preempted.empty());
}

TEST_F(SchedulerTest, FfdBatchPlacesLargestFirst) {
  config.placement = "ffd-batch";
  config.preemption = "none";
  init(1);
  std::vector<PodId> batch = {pod({1000, 1024}), pod({3500, 1024})};
  std::vector<ScheduleResult> r = scheduler().schedule_batch(batch, 0);
  EXPECT_EQ(r[0].node, std::nullopt);  // small one no longer fits
  EXPECT_EQ(r[1].node, NodeId{0});
}

TEST_F(SchedulerTest, FirstFitBatchPlacesInOrder) {
  config.placement = "first-fit";
  config.preemption = "none";
  init(1);
  std::vector<PodId> batch = {pod({1000, 1024}), pod({3500, 1024})};
  std::vector<ScheduleResult> r = scheduler().schedule_batch(batch, 0);
  EXPECT_EQ(r[0].node, NodeId{0});
  EXPECT_EQ(r[1].node, std::nullopt);
}

TEST_F(SchedulerTest, ObserverSeesEachDecision) {
  init(1);
  Scheduler& s = scheduler();
  int calls = 0;
  s.set_decision_observer([&](std::chrono::nanoseconds) { ++calls; });
  s.schedule_one(pod({1, 1}), 0);
  s.schedule_one(pod({99999, 1}), 0);
  EXPECT_EQ(calls, 2);
}

// QA perf cliff: thousands of identical pods stuck on anti-affinity were each re-filtered
// against every node on every retry. A failed decision changes nothing, so a pod identical to
// one that already failed in the batch (with no bind since) fails the same way without a scan.
TEST_F(SchedulerTest, BatchSkipsPodsIdenticalToAFailure) {
  init(2);
  Scheduler& s = scheduler();
  int decisions = 0;
  s.set_decision_observer([&](std::chrono::nanoseconds) { ++decisions; });
  auto spread = [&](std::int32_t priority = 0, Labels selector = {}) {
    Pod p;
    p.requests = {100, 64};
    p.priority = priority;
    p.duration_ms = 1;
    p.labels = {{"app", "a"}};
    p.node_selector = std::move(selector);
    p.anti_affinity = AntiAffinity{"hostname", {"app", "a"}};
    return state->add_pod(p);
  };
  std::vector<PodId> batch;
  for (int i = 0; i < 50; ++i) batch.push_back(spread());
  const PodId different = spread(0, {{"disk", "ssd"}});  // differs: must be decided on its own
  batch.push_back(different);
  const auto r = s.schedule_batch(batch, 0);
  EXPECT_EQ(r[0].node, NodeId{0});
  EXPECT_EQ(r[1].node, NodeId{1});
  for (std::size_t i = 2; i < r.size(); ++i) {
    EXPECT_FALSE(r[i].node.has_value()) << i;
    EXPECT_TRUE(r[i].preempted.empty()) << i;
  }
  EXPECT_EQ(decisions, 4);  // two binds, the first failure, and the pod with a selector
}
