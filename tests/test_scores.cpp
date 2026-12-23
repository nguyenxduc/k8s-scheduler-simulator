#include "ksim/framework.hpp"
#include "ksim/plugins.hpp"

#include <gtest/gtest.h>

#include <vector>

using namespace ksim;

namespace {

NodeType type(Resources alloc) {
  NodeType t;
  t.name = "t";
  t.allocatable = alloc;
  return t;
}

Pod pod(Resources req) {
  Pod p;
  p.requests = req;
  p.duration_ms = 1;
  return p;
}

}  // namespace

TEST(ScoreTest, HalfFullBalancedNode) {
  ClusterState state{std::vector<NodeType>{type({4000, 8192})}};
  NodeId n = state.add_node(0, 0);
  state.bind(state.add_pod(pod({1000, 2048})), n, 0);
  Pod incoming = pod({1000, 2048});  // used after placement: 2000/4096 = 50% / 50%
  EXPECT_EQ(score_least_allocated(state, incoming, n), 50);
  EXPECT_EQ(score_most_allocated(state, incoming, n), 50);
  EXPECT_EQ(score_balanced_allocation(state, incoming, n), 100);
}

TEST(ScoreTest, UnbalancedNode) {
  ClusterState state{std::vector<NodeType>{type({4000, 8000})}};
  NodeId n = state.add_node(0, 0);
  Pod incoming = pod({3000, 2000});  // pc = 75, pm = 25
  EXPECT_EQ(score_least_allocated(state, incoming, n), 50);
  EXPECT_EQ(score_most_allocated(state, incoming, n), 50);
  EXPECT_EQ(score_balanced_allocation(state, incoming, n), 75);
  EXPECT_EQ(default_framework({1, 0, 1}).for_pod(incoming).score(state, incoming, n), 125);
  EXPECT_EQ(default_framework({0, 2, 0}).for_pod(incoming).score(state, incoming, n), 100);
}

// kube-scheduler skips a resource the node has none of (allocatable 0) when scoring, and a
// node with no scorable resource gets 0 (least/most) or 100 (balanced). Used to divide by zero.
TEST(ScoreTest, ZeroCapacityResourceIsSkipped) {
  ClusterState state{std::vector<NodeType>{type({0, 8000}), type({0, 0})}};
  const NodeId mem_only = state.add_node(0, 0);
  const NodeId empty = state.add_node(1, 0);
  Pod incoming = pod({0, 2000});  // memory 25% used
  EXPECT_EQ(score_least_allocated(state, incoming, mem_only), 75);
  EXPECT_EQ(score_most_allocated(state, incoming, mem_only), 25);
  EXPECT_EQ(score_balanced_allocation(state, incoming, mem_only), 100);
  Pod none = pod({0, 0});
  EXPECT_EQ(score_least_allocated(state, none, empty), 0);
  EXPECT_EQ(score_most_allocated(state, none, empty), 0);
  EXPECT_EQ(score_balanced_allocation(state, none, empty), 100);
}
