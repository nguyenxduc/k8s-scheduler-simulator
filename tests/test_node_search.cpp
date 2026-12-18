#include "ksim/node_search.hpp"
#include "ksim/plugins.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace ksim;

namespace {

NodeType type(Resources alloc) {
  NodeType t;
  t.name = "n";
  t.allocatable = alloc;
  return t;
}

class NodeSearchTest : public ::testing::TestWithParam<std::string> {
 protected:
  void init(Resources alloc, int nodes) {
    state = std::make_unique<ClusterState>(std::vector<NodeType>{type(alloc)});
    for (int i = 0; i < nodes; ++i) state->add_node(0, 0);
    search = make_node_search(GetParam(), *state);
    state->set_node_listener([this](NodeId n) { search->update(n); });
  }
  void occupy(NodeId n, Resources req) {
    Pod p;
    p.requests = req;
    p.duration_ms = 1;
    state->bind(state->add_pod(p), n, 0);
  }
  std::vector<NodeId> fits(Resources req, std::size_t limit = SIZE_MAX) {
    std::vector<NodeId> out;
    search->for_each_fit(req, [&](NodeId n) {
      out.push_back(n);
      return out.size() < limit;
    });
    return out;
  }
  std::unique_ptr<ClusterState> state;
  std::unique_ptr<NodeSearch> search;
};

}  // namespace

TEST_P(NodeSearchTest, FindsFittingInOrder) {
  init({4000, 8192}, 5);
  occupy(1, {4000, 8192});
  occupy(3, {3500, 1});
  EXPECT_EQ(fits({1000, 1000}), (std::vector<NodeId>{0, 2, 4}));
}

TEST_P(NodeSearchTest, StopsEarly) {
  init({4000, 8192}, 5);
  EXPECT_EQ(fits({1000, 1000}, 1), (std::vector<NodeId>{0}));
}

TEST_P(NodeSearchTest, TracksUpdates) {
  init({4000, 8192}, 3);
  occupy(0, {4000, 8192});
  state->fail_node(2, 0);
  EXPECT_EQ(fits({1, 1}), (std::vector<NodeId>{1}));
}

TEST_P(NodeSearchTest, GrowsPastCapacity) {
  init({4000, 8192}, 3);
  for (int i = 0; i < 6; ++i) state->add_node(0, 0);
  EXPECT_EQ(fits({1, 1}).size(), 9u);
}

TEST_P(NodeSearchTest, MixedDimensions) {
  init({4000, 4000}, 2);
  occupy(0, {1, 3900});  // free {3999, 100}
  occupy(1, {3900, 1});  // free {100, 3999}
  EXPECT_TRUE(fits({1000, 1000}).empty());
  EXPECT_EQ(fits({100, 100}), (std::vector<NodeId>{0, 1}));
}

TEST_P(NodeSearchTest, MatchesLinearRandom) {
  init({8000, 16384}, 200);
  std::mt19937_64 rng(7);
  for (NodeId n = 0; n < 200; ++n) {
    if (rng() % 10 == 0) {
      state->fail_node(n, 0);
      continue;
    }
    occupy(n, {static_cast<std::int64_t>(rng() % 8000) + 1, static_cast<std::int64_t>(rng() % 16384) + 1});
  }
  Pod probe;
  for (int q = 0; q < 500; ++q) {
    probe.requests = {static_cast<std::int64_t>(rng() % 8000) + 1, static_cast<std::int64_t>(rng() % 16384) + 1};
    std::vector<NodeId> expected;
    for (NodeId n = 0; n < state->node_count(); ++n) {
      if (filter_node_unschedulable(*state, probe, n) && filter_resources_fit(*state, probe, n)) expected.push_back(n);
    }
    ASSERT_EQ(fits(probe.requests), expected) << "query " << q;
  }
}

TEST(NodeSearchFactoryTest, RejectsUnknownMode) {
  ClusterState state{std::vector<NodeType>{}};
  EXPECT_THROW(make_node_search("magic", state), std::invalid_argument);
}

INSTANTIATE_TEST_SUITE_P(Modes, NodeSearchTest, ::testing::Values("linear", "segtree"));
