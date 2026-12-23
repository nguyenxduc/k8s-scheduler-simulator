#include "ksim/explain.hpp"
#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <random>
#include <vector>

using namespace ksim;

namespace {

// A cluster plus the search index that tracks it.
struct World {
  explicit World(const StrategyConfig& cfg) : config(cfg) { state = std::make_unique<ClusterState>(std::vector<NodeType>{}); rebind(); }
  World(const World& o) : config(o.config), state(std::make_unique<ClusterState>(*o.state)) { rebind(); }

  void rebind() {
    search = make_node_search(config.search, *state);
    state->set_node_listener([this](NodeId n) { search->update(n); });
    sched = std::make_unique<Scheduler>(*state, config, *search);
  }

  StrategyConfig config;
  std::unique_ptr<ClusterState> state;
  std::unique_ptr<NodeSearch> search;
  std::unique_ptr<Scheduler> sched;
};

// Random cluster, half-filled by the scheduler itself; returns the still-pending pods.
std::vector<PodId> populate(World& w, std::uint32_t seed) {
  std::mt19937 rng(seed);
  auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  const int nodes = 3 + pick(8);
  for (int i = 0; i < nodes; ++i) {
    NodeSpec s;
    s.name = "n" + std::to_string(i);
    s.allocatable = {2000 + 1000 * pick(4), 4096 + 2048 * pick(4)};
    s.labels = {{"zone", pick(2) ? "a" : "b"}};
    if (pick(2)) s.labels["disk"] = "ssd";
    if (pick(5) == 0) s.taints.push_back({"dedicated", "gpu"});
    s.schedulable = pick(8) != 0;
    w.state->add_node(s, 0);
  }
  std::vector<PodId> pending;
  for (int i = 0; i < 40; ++i) {
    Pod p;
    p.requests = {200 + 200 * pick(6), 256 + 256 * pick(6)};
    p.priority = pick(3);
    p.duration_ms = 1000;
    if (pick(4) == 0) p.node_selector["disk"] = "ssd";
    if (pick(4) == 0) p.tolerations.push_back({"dedicated", "gpu"});
    if (pick(5) == 0) p.labels["app"] = "web";
    if (pick(5) == 0) p.anti_affinity = AntiAffinity{pick(2) ? "zone" : "hostname", {"app", "web"}};
    const PodId id = w.state->add_pod(p);
    if (i < 25) w.sched->schedule_one(id, 0);  // may stay pending: fine
    if (w.state->pod(id).state == PodState::Pending) pending.push_back(id);
  }
  return pending;
}

}  // namespace

TEST(ExplainTest, ChosenEqualsScheduleOne) {
  int checked = 0, chosen_some = 0, preempted = 0;
  for (std::uint32_t seed = 0; seed < 200; ++seed) {
    for (const char* placement : {"kube-default", "first-fit", "best-fit", "ffd-batch"}) {
      for (const char* preemption : {"none", "greedy", "dp-knapsack"}) {
        for (std::int64_t sample : {100, 30}) {
          StrategyConfig cfg;
          cfg.placement = placement;
          cfg.preemption = preemption;
          cfg.sample_percent = sample;
          World w(cfg);
          const auto pending = populate(w, seed);
          if (pending.empty()) continue;
          const PodId p = pending[seed % pending.size()];
          const Explanation ex = w.sched->explain(p);
          World copy(w);
          const ScheduleResult r = copy.sched->schedule_one(p, 1);
          ASSERT_EQ(ex.chosen, r.node) << "seed " << seed << ' ' << placement << ' ' << preemption << ' ' << sample;
          EXPECT_EQ(ex.preemption.has_value(), !r.preempted.empty());
          if (ex.preemption) {
            EXPECT_EQ(ex.preemption->victims, r.preempted);
          }
          ++checked;
          chosen_some += r.node.has_value();
          preempted += !r.preempted.empty();
        }
      }
    }
  }
  EXPECT_GT(checked, 1000);
  EXPECT_GT(chosen_some, 100);  // the comparison is not vacuous
  EXPECT_GT(preempted, 0);
}

TEST(ExplainTest, ExplainDoesNotMutate) {
  StrategyConfig cfg;
  cfg.sample_percent = 30;
  World w(cfg);
  const auto pending = populate(w, 7);
  ASSERT_FALSE(pending.empty());
  auto snapshot = [&] {
    std::vector<std::tuple<Resources, std::uint32_t, int, std::optional<NodeId>, std::uint32_t>> v;
    for (NodeId n = 0; n < w.state->node_count(); ++n) {
      v.emplace_back(w.state->node(n).allocated, w.state->node(n).generation, 0, std::nullopt, 0);
    }
    for (PodId p = 0; p < w.state->pod_count(); ++p) {
      const Pod& pod = w.state->pod(p);
      v.emplace_back(Resources{}, 0, static_cast<int>(pod.state), pod.node, pod.generation);
    }
    return v;
  };
  const auto before = snapshot();
  for (PodId p : pending) (void)w.sched->explain(p);
  EXPECT_EQ(snapshot(), before);
  EXPECT_EQ(w.state->check_invariants(), std::nullopt);
}

TEST(ExplainTest, TableConsistentWithChoice) {
  for (std::uint32_t seed = 0; seed < 100; ++seed) {
    StrategyConfig cfg;
    cfg.preemption = "none";
    World w(cfg);
    for (PodId p : populate(w, seed)) {
      const Explanation ex = w.sched->explain(p);
      std::optional<NodeId> best;
      std::int64_t best_total = 0;
      for (const NodeExplanation& n : ex.nodes) {
        ASSERT_EQ(n.filters.size(), 6u);
        for (const FilterResult& f : n.filters) EXPECT_EQ(f.passed, f.reason.empty()) << f.plugin;
        if (!n.feasible) {
          const bool failed_with_reason = std::any_of(n.filters.begin(), n.filters.end(), [](const FilterResult& f) {
            return !f.passed && !f.reason.empty();
          });
          EXPECT_TRUE(failed_with_reason);
        } else if (n.scored && (!best || n.total > best_total)) {  // ascending id: ties keep the lowest
          best = n.node;
          best_total = n.total;
        }
      }
      EXPECT_EQ(best, ex.chosen);
      if (ex.chosen) {
        const auto it = std::find_if(ex.nodes.begin(), ex.nodes.end(), [&](const auto& n) { return n.node == *ex.chosen; });
        ASSERT_NE(it, ex.nodes.end());
        EXPECT_TRUE(it->feasible);
      } else {
        EXPECT_FALSE(ex.failure.empty());
      }
    }
  }
}

// The string-free entry point predictions use must agree with explain() exactly.
TEST(ExplainTest, FeasibleTotalsMatchExplain) {
  auto expected = [](const Explanation& ex) {
    std::vector<std::pair<NodeId, std::int64_t>> v;
    for (const NodeExplanation& n : ex.nodes) {
      if (n.feasible && n.scored) v.emplace_back(n.node, n.total);
    }
    return v;
  };
  int compared = 0;
  for (std::uint32_t seed = 0; seed < 100; ++seed) {
    for (std::int64_t sample : {100, 30}) {
      StrategyConfig cfg;
      cfg.preemption = "none";
      cfg.sample_percent = sample;
      World w(cfg);
      for (PodId p : populate(w, seed)) {
        const Explanation ex = w.sched->explain(p);
        const ScoredNodes s = w.sched->feasible_totals(p);
        ASSERT_EQ(s.chosen, ex.chosen) << "seed " << seed << " sample " << sample;
        ASSERT_EQ(s.totals, expected(ex)) << "seed " << seed << " sample " << sample;
        compared += !s.totals.empty();
      }
    }
  }
  EXPECT_GT(compared, 100);  // not vacuous

  // Sampling active: 300 feasible nodes at 50% -> 150 scored, the same ones explain marks.
  StrategyConfig cfg;
  cfg.preemption = "none";
  cfg.sample_percent = 50;
  World w(cfg);
  std::mt19937 rng(3);
  for (int i = 0; i < 300; ++i) {
    NodeSpec s;
    s.name = "n" + std::to_string(i);
    s.allocatable = {2000 + 1000 * static_cast<std::int64_t>(rng() % 4), 8192};
    w.state->add_node(s, 0);
  }
  Pod p;
  p.requests = {100, 100};
  const PodId id = w.state->add_pod(p);
  const ScoredNodes s = w.sched->feasible_totals(id);
  EXPECT_EQ(s.totals.size(), 150u);
  EXPECT_EQ(s.totals, expected(w.sched->explain(id)));
  EXPECT_EQ(s.chosen, w.sched->explain(id).chosen);
}

TEST(ExplainTest, SampledNodesMarked) {
  // limit = max(100, alive * percent / 100): 300 feasible nodes at 50% -> exactly 150 scored.
  StrategyConfig cfg;
  cfg.sample_percent = 50;
  World w(cfg);
  for (int i = 0; i < 300; ++i) {
    NodeSpec s;
    s.name = "n" + std::to_string(i);
    s.allocatable = {4000, 8192};
    w.state->add_node(s, 0);
  }
  Pod p;
  p.requests = {100, 100};
  const PodId id = w.state->add_pod(p);
  const Explanation ex = w.sched->explain(id);
  EXPECT_EQ(std::count_if(ex.nodes.begin(), ex.nodes.end(), [](const auto& n) { return n.scored; }), 150);
  EXPECT_TRUE(ex.nodes[0].scored);
  EXPECT_FALSE(ex.nodes[299].scored);
}

TEST(ExplainTest, FilterReasonsAreSpecific) {
  StrategyConfig cfg;
  cfg.preemption = "none";
  World w(cfg);
  NodeSpec s;
  s.name = "n0";
  s.allocatable = {1000, 1024};
  s.taints = {{"dedicated", "gpu"}};
  s.schedulable = false;
  w.state->add_node(s, 0);
  Pod p;
  p.requests = {2000, 2048};
  p.node_selector = {{"disk", "ssd"}};
  p.node_affinity = parse_node_affinity("zone:In:a/b", "");
  const Explanation ex = w.sched->explain(w.state->add_pod(p));
  ASSERT_EQ(ex.nodes.size(), 1u);
  const auto& f = ex.nodes[0].filters;
  const std::vector<std::string> order{"NodeUnschedulable", "NodeResourcesFit", "NodeSelector", "NodeAffinity",
                                       "TaintToleration", "PodAntiAffinity"};
  ASSERT_EQ(f.size(), order.size());
  for (std::size_t i = 0; i < order.size(); ++i) EXPECT_EQ(f[i].plugin, order[i]);
  EXPECT_EQ(f[0].reason, "node is cordoned");
  EXPECT_EQ(f[1].reason, "needs 2000m CPU / 2048Mi, free 1000m CPU / 1024Mi");
  EXPECT_EQ(f[2].reason, "label disk=ssd missing");
  EXPECT_EQ(f[3].reason, "no required term matches: zone:In:a/b");
  EXPECT_EQ(f[4].reason, "taint dedicated=gpu not tolerated");
  EXPECT_TRUE(f[5].passed);
  EXPECT_FALSE(ex.chosen);
}
