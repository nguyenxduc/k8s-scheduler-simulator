#include "ksim/framework.hpp"
#include "ksim/plugins.hpp"

#include <gtest/gtest.h>

#include <vector>

using namespace ksim;

namespace {

std::vector<NodeType> types() {
  NodeType plain;
  plain.name = "plain";
  plain.allocatable = {4000, 8192};
  plain.zones = {"a", "b"};
  NodeType gpu;
  gpu.name = "gpu";
  gpu.allocatable = {4000, 8192};
  gpu.taints = {{"dedicated", "gpu"}};
  gpu.zones = {"a"};
  return {plain, gpu};
}

class FilterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    n0 = state.add_node(0, 0);  // plain, zone a
    n1 = state.add_node(0, 0);  // plain, zone b
    n2 = state.add_node(1, 0);  // gpu, zone a
  }
  Pod& pod(Resources req = {1000, 1024}) {
    scratch = Pod{};
    scratch.requests = req;
    scratch.duration_ms = 1;
    return scratch;
  }
  PodId place_web(NodeId node) {
    Pod web;
    web.requests = {100, 100};
    web.duration_ms = 1;
    web.labels = {{"app", "web"}};
    PodId id = state.add_pod(web);
    state.bind(id, node, 0);
    return id;
  }
  ClusterState state{types()};
  NodeId n0{}, n1{}, n2{};
  Pod scratch;
};

}  // namespace

TEST_F(FilterTest, ResourcesFit) {
  EXPECT_TRUE(filter_resources_fit(state, pod({4000, 8192}), n0));
  EXPECT_FALSE(filter_resources_fit(state, pod({4001, 1}), n0));
}

TEST_F(FilterTest, Unschedulable) {
  EXPECT_TRUE(filter_node_unschedulable(state, pod(), n1));
  state.fail_node(n1, 0);
  EXPECT_FALSE(filter_node_unschedulable(state, pod(), n1));
  EXPECT_FALSE(default_framework().for_pod(pod()).passes(state, pod(), n1));
}

TEST_F(FilterTest, NodeSelector) {
  Pod& p = pod();
  p.node_selector = {{"zone", "a"}};
  EXPECT_TRUE(filter_node_selector(state, p, n0));
  EXPECT_FALSE(filter_node_selector(state, p, n1));
}

TEST_F(FilterTest, TaintToleration) {
  Pod& p = pod();
  EXPECT_FALSE(filter_taint_toleration(state, p, n2));
  EXPECT_TRUE(filter_taint_toleration(state, p, n0));
  p.tolerations = {{"dedicated", "gpu"}};
  EXPECT_TRUE(filter_taint_toleration(state, p, n2));
  p.tolerations = {{"dedicated", "other"}};
  EXPECT_FALSE(filter_taint_toleration(state, p, n2));
}

TEST_F(FilterTest, AntiAffinityHostname) {
  place_web(n0);
  Pod& p = pod();
  p.anti_affinity = AntiAffinity{"hostname", {"app", "web"}};
  EXPECT_FALSE(filter_pod_anti_affinity(state, p, n0));
  EXPECT_TRUE(filter_pod_anti_affinity(state, p, n1));
  EXPECT_TRUE(filter_pod_anti_affinity(state, p, n2));  // same zone, different host
}

TEST_F(FilterTest, AntiAffinityZone) {
  place_web(n0);
  Pod& p = pod();
  p.anti_affinity = AntiAffinity{"zone", {"app", "web"}};
  EXPECT_FALSE(filter_pod_anti_affinity(state, p, n0));
  EXPECT_FALSE(filter_pod_anti_affinity(state, p, n2));  // zone a too
  EXPECT_TRUE(filter_pod_anti_affinity(state, p, n1));   // zone b
}

TEST_F(FilterTest, NonResourceFiltersIgnoreResources) {
  Pod& p = pod({999999, 1});
  const Framework fw = default_framework();
  EXPECT_TRUE(fw.for_pod(p).worth_preempting(state, p, n0));
  EXPECT_FALSE(fw.for_pod(p).passes(state, p, n0));
}

TEST_F(FilterTest, TolerationWildcards) {
  // n2 carries taint dedicated=gpu.
  Pod& p = pod();
  p.tolerations = {{"dedicated", "*"}};
  EXPECT_TRUE(filter_taint_toleration(state, p, n2));
  p.tolerations = {{"*", "*"}};
  EXPECT_TRUE(filter_taint_toleration(state, p, n2));
  p.tolerations = {{"dedicated", "other"}};
  EXPECT_FALSE(filter_taint_toleration(state, p, n2));
}
