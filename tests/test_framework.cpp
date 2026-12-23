#include "ksim/framework.hpp"

#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"
#include "ksim/thread_pool.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

using namespace ksim;

namespace {

// What someone extending ksim would write.
struct EvenNodesOnly final : FilterPlugin {
  std::string_view name() const override { return "EvenNodesOnly"; }
  bool applies(const Pod& p) const override { return p.labels.contains("even"); }
  bool passes(const ClusterState&, const Pod&, NodeId n) const override { return n % 2 == 0; }
  std::string reason(const ClusterState&, const Pod&, NodeId n) const override { return "node " + std::to_string(n) + " is odd"; }
};

struct PreferNode final : ScorePlugin {
  explicit PreferNode(NodeId n) : wanted(n) {}
  std::string_view name() const override { return "PreferNode"; }
  std::int64_t score(const ClusterState&, const Pod&, NodeId n) const override { return n == wanted ? 100 : 0; }
  NodeId wanted;
};

Pod small() {
  Pod p;
  p.requests = {100, 128};
  return p;
}

}  // namespace

// Both code paths: a serial scan (no pool) and the parallel one (a pool, past its node threshold).
TEST(FrameworkTest, CustomPluginsDriveDecisionAndExplanation) {
  for (const std::uint32_t threads : {1u, 4u}) {
    ClusterState s({});
    for (int i = 0; i < 300; ++i) s.add_node({.name = "n" + std::to_string(i), .allocatable = {4000, 8192}}, 0);
    const auto search = make_node_search("segtree", s);
    s.set_node_listener([&](NodeId n) { search->update(n); });
    ThreadPool pool(threads);
    Scheduler sched(s, StrategyConfig{}, *search, &pool);
    sched.framework().add(std::make_unique<EvenNodesOnly>());
    sched.framework().add(std::make_unique<PreferNode>(201), 10);

    EXPECT_EQ(sched.schedule_one(s.add_pod(small()), 0).node, NodeId{201});

    Pod even = small();
    even.labels["even"] = "yes";
    const PodId id = s.add_pod(even);
    const Explanation ex = sched.explain(id);
    EXPECT_EQ(ex.nodes[201].filters.back().plugin, "EvenNodesOnly");
    EXPECT_EQ(ex.nodes[201].filters.back().reason, "node 201 is odd");
    EXPECT_EQ(ex.nodes[200].scores.back().plugin, "PreferNode");
    EXPECT_EQ(sched.schedule_one(id, 0).node, NodeId{0});
    EXPECT_EQ(ex.chosen, NodeId{0});
  }
}

TEST(FrameworkTest, ZeroWeightPluginsDoNotScoreButAreExplained) {
  ClusterState s({});
  s.add_node({.name = "n", .allocatable = {4000, 8192}}, 0);
  const auto search = make_node_search("linear", s);
  Scheduler sched(s, StrategyConfig{}, *search);
  const Explanation ex = sched.explain(s.add_pod(small()));
  ASSERT_EQ(ex.nodes[0].scores.size(), 3u);  // NodeAffinity has nothing to say about this pod
  EXPECT_EQ(ex.nodes[0].scores[1].plugin, "MostAllocated");
  EXPECT_EQ(ex.nodes[0].scores[1].weighted, 0);
}

TEST(FrameworkTest, PreemptionSkipsNodesACustomFilterRejects) {
  ClusterState s({});
  for (const char* name : {"odd-one-out", "n1"}) s.add_node({.name = name, .allocatable = {1000, 1024}}, 0);
  for (NodeId n : {NodeId{0}, NodeId{1}}) {
    Pod low;
    low.requests = {1000, 1024};
    low.priority = n == 0 ? 50 : 1;  // the cheaper victim is on the node the filter rejects
    s.bind(s.add_pod(low), n, 0);
  }
  const auto search = make_node_search("segtree", s);
  s.set_node_listener([&](NodeId n) { search->update(n); });
  Scheduler sched(s, StrategyConfig{}, *search);
  sched.framework().add(std::make_unique<EvenNodesOnly>());
  Pod vip = small();
  vip.priority = 100;
  vip.labels["even"] = "yes";
  EXPECT_EQ(sched.schedule_one(s.add_pod(vip), 0).node, NodeId{0});
}
