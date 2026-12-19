#include "ksim/cluster_state.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <vector>

using namespace ksim;

namespace {

NodeType small_type() {
  NodeType t;
  t.name = "small";
  t.allocatable = {4000, 8192};
  t.zones = {"a", "b"};
  return t;
}

Pod make_pod(Resources req) {
  Pod p;
  p.requests = req;
  p.duration_ms = 1000;
  return p;
}

class ClusterStateTest : public ::testing::Test {
 protected:
  ClusterState state{std::vector<NodeType>{small_type()}};
};

}  // namespace

TEST_F(ClusterStateTest, BindUpdatesAllocation) {
  state.add_node(0, 0);
  state.add_node(0, 0);
  PodId p = state.add_pod(make_pod({1000, 2048}));
  state.bind(p, 0, 5);
  EXPECT_EQ(state.free(0), (Resources{3000, 6144}));
  EXPECT_EQ(state.pod(p).state, PodState::Running);
  EXPECT_EQ(state.pod(p).node, NodeId{0});
  EXPECT_EQ(state.pod(p).first_bind_ms, SimTime{5});
  EXPECT_EQ(state.check_invariants(), std::nullopt);
}

TEST_F(ClusterStateTest, BindRejectsOverflow) {
  state.add_node(0, 0);
  PodId p = state.add_pod(make_pod({5000, 1}));
  EXPECT_THROW(state.bind(p, 0, 0), std::logic_error);
}

TEST_F(ClusterStateTest, ZonesRoundRobin) {
  for (int i = 0; i < 3; ++i) state.add_node(0, 0);
  EXPECT_EQ(state.node(0).labels.at("zone"), "a");
  EXPECT_EQ(state.node(1).labels.at("zone"), "b");
  EXPECT_EQ(state.node(2).labels.at("zone"), "a");
  EXPECT_EQ(state.node(0).name, "small-0");
  EXPECT_EQ(state.node(2).name, "small-2");
  EXPECT_EQ(state.find_node("small-1"), NodeId{1});
  EXPECT_EQ(state.find_node("nope"), std::nullopt);
}

TEST_F(ClusterStateTest, UnbindIncrementsGeneration) {
  state.add_node(0, 0);
  PodId p = state.add_pod(make_pod({1000, 1024}));
  state.bind(p, 0, 0);
  state.unbind(p);
  EXPECT_EQ(state.pod(p).state, PodState::Pending);
  EXPECT_EQ(state.pod(p).generation, 1u);
  EXPECT_EQ(state.pod(p).node, std::nullopt);
  EXPECT_EQ(state.free(0), state.node(0).allocatable);
  EXPECT_EQ(state.check_invariants(), std::nullopt);
}

TEST_F(ClusterStateTest, FailNodeReturnsPods) {
  state.add_node(0, 0);
  state.add_node(0, 0);
  PodId a = state.add_pod(make_pod({1000, 1024}));
  PodId b = state.add_pod(make_pod({1000, 1024}));
  state.bind(b, 0, 0);
  state.bind(a, 0, 0);
  EXPECT_EQ(state.fail_node(0, 10), (std::vector<PodId>{a, b}));
  EXPECT_EQ(state.pod(a).state, PodState::Pending);
  EXPECT_EQ(state.pod(b).state, PodState::Pending);
  EXPECT_FALSE(state.node(0).alive);
  EXPECT_EQ(state.node(0).removed_ms, 10);
  EXPECT_EQ(state.alive_node_count(), 1u);
  EXPECT_EQ(state.check_invariants(), std::nullopt);
}

TEST_F(ClusterStateTest, RemoveNonEmptyThrows) {
  state.add_node(0, 0);
  PodId p = state.add_pod(make_pod({1000, 1024}));
  state.bind(p, 0, 0);
  EXPECT_THROW(state.remove_node(0, 1), std::logic_error);
  state.finish(p);
  state.remove_node(0, 2);
  EXPECT_FALSE(state.node(0).alive);
}

TEST_F(ClusterStateTest, AntiAffinityCounts) {
  state.add_node(0, 0);
  Pod web = make_pod({1000, 1024});
  web.labels = {{"app", "web"}};
  PodId p = state.add_pod(web);
  state.bind(p, 0, 0);
  EXPECT_EQ(state.anti_affinity_count("hostname", "small-0", {"app", "web"}), 1);
  EXPECT_EQ(state.anti_affinity_count("zone", "a", {"app", "web"}), 1);
  EXPECT_EQ(state.anti_affinity_count("zone", "b", {"app", "web"}), 0);
  state.finish(p);
  EXPECT_EQ(state.anti_affinity_count("hostname", "small-0", {"app", "web"}), 0);
  EXPECT_EQ(state.anti_affinity_count("zone", "a", {"app", "web"}), 0);
}

TEST_F(ClusterStateTest, TotalsTracked) {
  state.add_node(0, 0);
  state.add_node(0, 0);
  PodId p = state.add_pod(make_pod({1000, 1024}));
  state.bind(p, 0, 0);
  EXPECT_EQ(state.total_allocatable(), (Resources{8000, 16384}));
  EXPECT_EQ(state.total_allocated(), (Resources{1000, 1024}));
  EXPECT_EQ(state.running_pod_count(), 1u);
  state.fail_node(0, 1);
  EXPECT_EQ(state.total_allocatable(), (Resources{4000, 8192}));
  EXPECT_EQ(state.total_allocated(), (Resources{0, 0}));
  EXPECT_EQ(state.running_pod_count(), 0u);
}

TEST_F(ClusterStateTest, ListenerCalledOnBind) {
  state.add_node(0, 0);
  state.add_node(0, 0);
  std::vector<NodeId> seen;
  state.set_node_listener([&](NodeId n) { seen.push_back(n); });
  PodId p = state.add_pod(make_pod({1000, 1024}));
  state.bind(p, 1, 0);
  EXPECT_EQ(seen, (std::vector<NodeId>{1}));
}

TEST(ClusterStateCustomTest, CustomNodeHasNoTypeAndKeepsName) {
  ClusterState s({});
  NodeId n = s.add_node(NodeSpec{.name = "worker-1", .allocatable = {4000, 8192}}, 0);
  EXPECT_EQ(s.node(n).name, "worker-1");
  EXPECT_EQ(s.node(n).type_index, kNoNodeType);
  EXPECT_THROW(s.add_node(NodeSpec{.name = "worker-1", .allocatable = {1, 1}}, 0), std::invalid_argument);
}

TEST(ClusterStateCustomTest, UpdateNodeReindexesZone) {
  ClusterState s({});
  NodeId n = s.add_node(NodeSpec{.name = "w", .allocatable = {4000, 8192}, .labels = {{"zone", "a"}}}, 0);
  Pod p = make_pod({100, 100});
  p.labels = {{"app", "x"}};
  PodId id = s.add_pod(p);
  s.bind(id, n, 0);
  const KeyValue app{"app", "x"};
  EXPECT_EQ(s.anti_affinity_count("zone", "a", app), 1);
  s.update_node(n, NodeSpec{.name = "w", .allocatable = {2000, 4096}, .labels = {{"zone", "b"}}});
  EXPECT_EQ(s.anti_affinity_count("zone", "a", app), 0);
  EXPECT_EQ(s.anti_affinity_count("zone", "b", app), 1);
  EXPECT_EQ(s.total_allocatable(), (Resources{2000, 4096}));
  EXPECT_EQ(s.check_invariants(), std::nullopt);
}

TEST(ClusterStateCustomTest, ForcedBindOvercommitsOnlyAllowedNodes) {
  ClusterState s({});
  NodeId open = s.add_node(NodeSpec{.name = "open", .allocatable = {1000, 4096}, .allow_overcommit = true}, 0);
  PodId a = s.add_pod(make_pod({800, 100}));
  PodId b = s.add_pod(make_pod({800, 100}));
  s.bind(a, open, 0, true);
  s.bind(b, open, 0, true);
  EXPECT_EQ(s.free(open).cpu_m, -600);
  EXPECT_EQ(s.check_invariants(), std::nullopt);

  NodeId strict = s.add_node(NodeSpec{.name = "strict", .allocatable = {1000, 4096}}, 0);
  PodId c = s.add_pod(make_pod({2000, 100}));
  EXPECT_THROW(s.bind(c, strict, 0, true), std::logic_error);
}

TEST(ClusterStateCustomTest, RetirePendingAndRunning) {
  ClusterState s({});
  NodeId n = s.add_node(NodeSpec{.name = "w", .allocatable = {4000, 8192}}, 0);
  PodId pending = s.add_pod(make_pod({100, 100}));
  PodId running = s.add_pod(make_pod({500, 100}));
  s.bind(running, n, 0);
  s.retire(pending);
  EXPECT_EQ(s.pod(pending).state, PodState::Succeeded);
  s.retire(running);
  EXPECT_EQ(s.pod(running).state, PodState::Succeeded);
  EXPECT_EQ(s.free(n), (Resources{4000, 8192}));
  EXPECT_EQ(s.check_invariants(), std::nullopt);
}

// A retired pod never runs again: its labels, selector, tolerations and anti-affinity are freed so
// a long-running playground does not keep them.
TEST(ClusterStateCustomTest, RetireReleasesSchedulingData) {
  ClusterState s({});
  const NodeId n = s.add_node(NodeSpec{.name = "w", .allocatable = {4000, 8192}}, 0);
  Pod p = make_pod({100, 100});
  p.labels = {{"app", "web"}};
  p.node_selector = {{"disk", "ssd"}};
  p.tolerations = {{"dedicated", "gpu"}};
  p.anti_affinity = AntiAffinity{"hostname", {"app", "web"}};
  const PodId running = s.add_pod(p);
  const PodId pending = s.add_pod(p);
  s.bind(running, n, 0);
  s.retire(running);
  s.retire(pending);
  for (const PodId id : {running, pending}) {
    EXPECT_TRUE(s.pod(id).labels.empty());
    EXPECT_TRUE(s.pod(id).node_selector.empty());
    EXPECT_TRUE(s.pod(id).tolerations.empty());
    EXPECT_FALSE(s.pod(id).anti_affinity.has_value());
  }
  EXPECT_EQ(s.anti_affinity_count("hostname", "w", {"app", "web"}), 0);  // released while the labels were still there
  EXPECT_EQ(s.check_invariants(), std::nullopt);
}
