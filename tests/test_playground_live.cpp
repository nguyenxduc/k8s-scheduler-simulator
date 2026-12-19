#include "ksim/kube_mapping.hpp"
#include "ksim/playground.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace ksim;
using nlohmann::json;

namespace {

ClusterConfig no_nodes() {
  ClusterConfig c;
  NodeType t;
  t.name = "small";
  t.allocatable = {4000, 16384};
  t.hourly_cost_cents = 20;
  c.node_types.push_back(t);
  return c;
}

KubeNode knode(const std::string& uid, const std::string& name, std::int64_t cpu, std::int64_t mem) {
  KubeNode n;
  n.uid = uid;
  n.spec.name = name;
  n.spec.allocatable = {cpu, mem};
  return n;
}

KubePod kpod(const std::string& uid, const std::string& name, std::int64_t cpu, std::int64_t mem,
             std::optional<std::string> node = std::nullopt) {
  KubePod p;
  p.uid = uid;
  p.name = name;
  p.ns = "default";
  p.phase = node ? "Running" : "Pending";
  p.node_name = std::move(node);
  p.pod.requests = {cpu, mem};
  return p;
}

Pod local_pod(std::int64_t cpu, std::int64_t mem, std::int32_t priority = 0) {
  Pod p;
  p.requests = {cpu, mem};
  p.priority = priority;
  return p;
}

json pod_named(const Playground& pg, const std::string& name) {
  const json s = pg.state_json();  // keep the temporary alive for the loop
  for (const json& p : s["pods"]) {
    if (p["name"] == name) return p;
  }
  ADD_FAILURE() << "no pod " << name;
  return json::object();
}

json node_named(const Playground& pg, const std::string& name) {
  const json s = pg.state_json();  // keep the temporary alive for the loop
  for (const json& n : s["nodes"]) {
    if (n["name"] == name) return n;
  }
  ADD_FAILURE() << "no node " << name;
  return json::object();
}

Prediction prediction_of(const Playground& pg, const std::string& uid) {
  for (const Prediction& p : pg.predictions()) {
    if (p.pod_uid == uid) return p;
  }
  ADD_FAILURE() << "no prediction for " << uid;
  return {};
}

PodId id_of(const Playground& pg, const std::string& name) { return pod_named(pg, name)["id"].get<PodId>(); }

}  // namespace

TEST(PlaygroundLiveTest, PodBeforeNodeWaitsThenBinds) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_pod(kpod("p1", "web", 500, 512, "n1"));
  json p = pod_named(pg, "default/web");
  EXPECT_EQ(p["origin"], "live");
  EXPECT_EQ(p["state"], "pending");
  EXPECT_TRUE(p["node"].is_null());
  EXPECT_EQ(p["waiting_for_node"], "n1");
  EXPECT_FALSE(p["evictable"].get<bool>());
  EXPECT_TRUE(pg.predictions().empty());  // already bound when first seen: no prediction
  EXPECT_EQ(pg.check_invariants(), std::nullopt);

  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  p = pod_named(pg, "default/web");
  EXPECT_EQ(p["state"], "running");
  EXPECT_EQ(p["node"], "n1");
  EXPECT_TRUE(p["waiting_for_node"].is_null());
  const json n = node_named(pg, "n1");
  EXPECT_EQ(n["origin"], "live");
  EXPECT_TRUE(n["hourly_cost_cents"].is_null());
  EXPECT_EQ(n["allocated"]["cpu_m"], 500);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, NodeDeletedReleasesPods) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  pg.live_upsert_pod(kpod("p1", "live", 500, 512, "n1"));
  const PodId loc = pg.add_local_pod(local_pod(500, 512), "loc");
  ASSERT_TRUE(pg.schedule(loc).chosen.has_value());
  EXPECT_EQ(pod_named(pg, "loc")["node"], "n1");

  pg.live_delete_node("u-n1");
  EXPECT_TRUE(pg.state_json()["nodes"].empty());
  const json live = pod_named(pg, "default/live");
  EXPECT_EQ(live["state"], "pending");
  EXPECT_EQ(live["waiting_for_node"], "n1");
  const json local = pod_named(pg, "loc");
  EXPECT_EQ(local["state"], "pending");
  EXPECT_TRUE(local["waiting_for_node"].is_null());
  EXPECT_EQ(pg.check_invariants(), std::nullopt);

  // The node comes back (a new uid): the live pod binds again, the local pod stays pending.
  pg.live_upsert_node(knode("u-n1b", "n1", 4000, 4096));
  EXPECT_EQ(pod_named(pg, "default/live")["node"], "n1");
  EXPECT_EQ(pod_named(pg, "loc")["state"], "pending");
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, RealBindingDisplacesLocalNewestFirst) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 3000, 4096));
  const PodId a = pg.add_local_pod(local_pod(1000, 512), "a");
  const PodId b = pg.add_local_pod(local_pod(1000, 512), "b");
  const PodId c = pg.add_local_pod(local_pod(1000, 512), "c");
  for (PodId id : {a, b, c}) ASSERT_TRUE(pg.schedule(id).chosen.has_value());

  pg.live_upsert_pod(kpod("p1", "real", 1500, 512, "n1"));  // needs two of the three local pods' room
  EXPECT_EQ(pod_named(pg, "default/real")["node"], "n1");
  EXPECT_EQ(pod_named(pg, "a")["state"], "running");
  EXPECT_EQ(pod_named(pg, "b")["state"], "pending");
  EXPECT_EQ(pod_named(pg, "c")["state"], "pending");
  EXPECT_EQ(node_named(pg, "n1")["allocated"]["cpu_m"], 2500);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, ShrunkNodeDisplacesLocalPods) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  pg.live_upsert_pod(kpod("p1", "live", 500, 512, "n1"));
  const PodId a = pg.add_local_pod(local_pod(1000, 512), "a");
  const PodId b = pg.add_local_pod(local_pod(1000, 512), "b");
  const PodId c = pg.add_local_pod(local_pod(1000, 512), "c");
  for (PodId id : {a, b, c}) ASSERT_TRUE(pg.schedule(id).chosen.has_value());

  pg.live_upsert_node(knode("u-n1", "n1", 2000, 4096));  // 3500 used: c, then b go
  EXPECT_EQ(node_named(pg, "n1")["allocatable"]["cpu_m"], 2000);
  EXPECT_EQ(pod_named(pg, "default/live")["state"], "running");
  EXPECT_EQ(pod_named(pg, "a")["state"], "running");
  EXPECT_EQ(pod_named(pg, "b")["state"], "pending");
  EXPECT_EQ(pod_named(pg, "c")["state"], "pending");
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, OvercommittedRealNodeAcceptsLiveRejectsLocal) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 1000, 1024));
  pg.live_upsert_pod(kpod("p1", "x", 800, 512, "n1"));
  pg.live_upsert_pod(kpod("p2", "y", 800, 512, "n1"));  // the real scheduler over-committed it
  EXPECT_EQ(pod_named(pg, "default/x")["state"], "running");
  EXPECT_EQ(pod_named(pg, "default/y")["state"], "running");
  EXPECT_EQ(node_named(pg, "n1")["allocated"]["cpu_m"], 1600);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);

  const PodId loc = pg.add_local_pod(local_pod(1, 1), "loc");
  const Explanation ex = pg.schedule(loc);
  EXPECT_FALSE(ex.chosen.has_value());
  ASSERT_EQ(ex.nodes.size(), 1u);
  const auto& filters = ex.nodes[0].filters;
  const auto fit = std::find_if(filters.begin(), filters.end(), [](const FilterResult& f) { return f.plugin == "NodeResourcesFit"; });
  ASSERT_NE(fit, filters.end());
  EXPECT_FALSE(fit->passed);
  EXPECT_EQ(pod_named(pg, "loc")["state"], "pending");
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, LivePodsNeverPreemptedByLocal) {
  StrategyConfig pre;
  pre.name = "pre";
  pre.preemption = "greedy";
  Playground pg(no_nodes(), pre);
  pg.live_upsert_node(knode("u-n1", "n1", 1000, 1024));
  pg.live_upsert_pod(kpod("p1", "low", 800, 512, "n1"));  // priority 0
  const PodId high = pg.add_local_pod(local_pod(800, 512, 1000), "high");
  const Explanation ex = pg.schedule(high);
  EXPECT_FALSE(ex.chosen.has_value());
  EXPECT_FALSE(ex.preemption.has_value());
  EXPECT_EQ(pod_named(pg, "default/low")["node"], "n1");
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, BurstPredictionsSpread) {
  Playground pg(no_nodes(), StrategyConfig{});
  KubeList list;
  for (const char* n : {"n1", "n2", "n3"}) list.nodes.push_back(knode(std::string("u-") + n, n, 4000, 4096));
  for (const char* p : {"p1", "p2", "p3"}) list.pods.push_back(kpod(p, p, 1000, 1024));
  pg.live_replace_all(list);

  const auto preds = pg.predictions();
  ASSERT_EQ(preds.size(), 3u);
  std::set<std::string> nodes;
  for (const Prediction& p : preds) {
    nodes.insert(p.predicted_node);
    EXPECT_FALSE(p.real_node.has_value());
  }
  EXPECT_EQ(nodes, (std::set<std::string>{"n1", "n2", "n3"}));
  for (const char* p : {"p1", "p2", "p3"}) EXPECT_EQ(prediction_of(pg, p).pod_name, std::string("default/") + p);  // the UI's display name
  // Predictions live in the mirror only: the playground pods stay pending.
  EXPECT_EQ(pod_named(pg, "default/p1")["state"], "pending");
  EXPECT_TRUE(pod_named(pg, "default/p1")["waiting_for_node"].is_null());
  EXPECT_EQ(pg.agreement().decided, 0u);

  // Deleting p3 drops its prediction and frees its tentative node for the next pod.
  const std::string freed = prediction_of(pg, "p3").predicted_node;
  pg.live_delete_pod("p3");
  EXPECT_EQ(pg.predictions().size(), 2u);
  pg.live_upsert_pod(kpod("p4", "p4", 1000, 1024));
  EXPECT_EQ(prediction_of(pg, "p4").predicted_node, freed);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, AgreementExactAndTie) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  pg.live_upsert_node(knode("u-n2", "n2", 4000, 4096));
  auto other = [](const std::string& n) { return n == "n1" ? std::string("n2") : std::string("n1"); };

  // Equal nodes: the real scheduler picks the other one, which ksim scores the same -> tie.
  pg.live_upsert_pod(kpod("c", "c", 1000, 1024));
  const Prediction pc = prediction_of(pg, "c");
  pg.live_upsert_pod(kpod("c", "c", 1000, 1024, other(pc.predicted_node)));
  const Prediction pc2 = prediction_of(pg, "c");
  EXPECT_EQ(pc2.real_node, other(pc.predicted_node));
  EXPECT_EQ(pc2.real_node_score, pc.predicted_score);

  // The empty node is predicted and chosen -> exact.
  pg.live_upsert_pod(kpod("a", "a", 1000, 1024));
  const Prediction pa = prediction_of(pg, "a");
  EXPECT_EQ(pa.predicted_node, pc.predicted_node);  // c's real node is the busy one now
  pg.live_upsert_pod(kpod("a", "a", 1000, 1024, pa.predicted_node));

  // Make one node busier, predict the emptier one, then bind to the busier one -> neither.
  const std::string busy = pa.predicted_node;
  pg.live_upsert_pod(kpod("e", "e", 1000, 1024, busy));
  pg.live_upsert_pod(kpod("b", "b", 1000, 1024));
  const Prediction pb = prediction_of(pg, "b");
  EXPECT_EQ(pb.predicted_node, other(busy));
  pg.live_upsert_pod(kpod("b", "b", 1000, 1024, busy));
  const Prediction pb2 = prediction_of(pg, "b");
  ASSERT_TRUE(pb2.real_node_score.has_value());
  EXPECT_LT(*pb2.real_node_score, pb2.predicted_score);

  pg.live_upsert_pod(kpod("f", "f", 1000, 1024));  // still undecided
  EXPECT_EQ(pg.predictions().size(), 3u);           // b, c (disagreements) and f; a agreed, e was bound when first seen
  const Agreement ag = pg.agreement();
  EXPECT_EQ(ag.decided, 3u);
  EXPECT_EQ(ag.exact, 1u);
  EXPECT_EQ(ag.tie, 2u);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, RelistReconcilesByUid) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.add_local_node(knode("", "mine", 2000, 2048).spec, 5);
  const PodId loc = pg.add_local_pod(local_pod(100, 100), "loc");
  KubeList first;
  first.nodes = {knode("u1", "n1", 4000, 4096), knode("u2", "n2", 4000, 4096)};
  first.pods = {kpod("p1", "one", 500, 512, "n1"), kpod("p2", "two", 500, 512, "n2")};
  pg.live_replace_all(first);
  ASSERT_EQ(pg.state_json()["nodes"].size(), 3u);
  ASSERT_EQ(pg.state_json()["pods"].size(), 3u);

  KubeList second;
  second.nodes = {knode("u1", "n1", 8000, 4096)};
  second.pods = {kpod("p1", "one", 700, 512, "n1")};
  pg.live_replace_all(second);
  const json s = pg.state_json();
  ASSERT_EQ(s["nodes"].size(), 2u);  // n2 gone, "mine" kept
  EXPECT_EQ(node_named(pg, "n1")["allocatable"]["cpu_m"], 8000);
  EXPECT_EQ(node_named(pg, "mine")["origin"], "local");
  ASSERT_EQ(s["pods"].size(), 2u);  // two gone, loc kept
  const json one = pod_named(pg, "default/one");
  EXPECT_EQ(one["requests"]["cpu_m"], 700);
  EXPECT_EQ(one["node"], "n1");
  EXPECT_EQ(pod_named(pg, "loc")["id"], loc);
  EXPECT_EQ(node_named(pg, "n1")["allocated"]["cpu_m"], 700);

  // A finished pod is deleted.
  KubePod done = kpod("p1", "one", 700, 512, "n1");
  done.phase = "Succeeded";
  pg.live_upsert_pod(done);
  EXPECT_EQ(pg.state_json()["pods"].size(), 1u);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, NodeOnlyRelistLeavesPodsIntact) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_replace_nodes({knode("u1", "n1", 4000, 4096), knode("u2", "n2", 4000, 4096)});
  pg.live_replace_pods({kpod("p1", "one", 500, 512, "n1"), kpod("p2", "two", 500, 512)});
  ASSERT_EQ(pg.predictions().size(), 1u);

  pg.live_replace_nodes({knode("u1", "n1", 8000, 4096)});  // n2 gone, n1 grown
  const json s = pg.state_json();
  ASSERT_EQ(s["nodes"].size(), 1u);
  EXPECT_EQ(node_named(pg, "n1")["allocatable"]["cpu_m"], 8000);
  ASSERT_EQ(s["pods"].size(), 2u);
  EXPECT_EQ(pod_named(pg, "default/one")["node"], "n1");
  EXPECT_EQ(pod_named(pg, "default/two")["origin"], "live");
  EXPECT_EQ(pg.predictions().size(), 1u);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, PodOnlyRelistLeavesNodesIntact) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_replace_nodes({knode("u1", "n1", 4000, 4096), knode("u2", "n2", 4000, 4096)});
  pg.live_replace_pods({kpod("p1", "one", 500, 512, "n1"), kpod("p2", "two", 500, 512, "n2")});

  pg.live_replace_pods({kpod("p1", "one", 500, 512, "n1")});  // p2 gone
  const json s = pg.state_json();
  EXPECT_EQ(s["nodes"].size(), 2u);
  ASSERT_EQ(s["pods"].size(), 1u);
  EXPECT_EQ(pod_named(pg, "default/one")["node"], "n1");
  EXPECT_EQ(node_named(pg, "n2")["allocated"]["cpu_m"], 0);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, SnapshotOfOvercommittedNodeImportsWithOverflowPending) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 1000, 1024));
  pg.live_upsert_pod(kpod("p1", "x", 800, 512, "n1"));
  pg.live_upsert_pod(kpod("p2", "y", 800, 512, "n1"));  // over-committed
  const json snap = pg.export_snapshot();
  pg.live_clear();

  ASSERT_NO_THROW(pg.import_snapshot(snap));
  EXPECT_EQ(node_named(pg, "n1")["origin"], "local");
  EXPECT_EQ(pod_named(pg, "default/x")["node"], "n1");     // fits: bound
  EXPECT_EQ(pod_named(pg, "default/y")["state"], "pending");  // no longer fits: pending
  EXPECT_EQ(node_named(pg, "n1")["allocated"]["cpu_m"], 800);
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, LiveObjectsReadOnlyLocally) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  pg.live_upsert_pod(kpod("p1", "bound", 500, 512, "n1"));
  pg.live_upsert_pod(kpod("p2", "waiting", 500, 512));
  const PodId bound = id_of(pg, "default/bound");
  const PodId waiting = id_of(pg, "default/waiting");

  EXPECT_THROW(pg.remove_local_node("n1"), InputError);
  EXPECT_THROW(pg.remove_local_pod(bound), InputError);
  EXPECT_THROW(pg.schedule(waiting), InputError);
  EXPECT_THROW(pg.add_local_node(knode("", "n1", 1000, 1024).spec, std::nullopt), InputError);

  pg.reset_local();  // keeps live objects
  EXPECT_EQ(pg.state_json()["nodes"].size(), 1u);
  EXPECT_EQ(pg.state_json()["pods"].size(), 2u);
  EXPECT_EQ(pod_named(pg, "default/bound")["node"], "n1");
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}

TEST(PlaygroundLiveTest, LiveNodePriceIsEditable) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  EXPECT_TRUE(node_named(pg, "n1")["hourly_cost_cents"].is_null());  // live nodes start unpriced
  pg.set_node_price("n1", 42);
  EXPECT_EQ(node_named(pg, "n1")["hourly_cost_cents"], 42);
  pg.live_upsert_node(knode("u-n1", "n1", 2000, 4096));  // a sync update keeps the price
  EXPECT_EQ(node_named(pg, "n1")["hourly_cost_cents"], 42);
}

TEST(PlaygroundLiveTest, SnapshotImportRefusedWhileConnected) {
  Playground pg(no_nodes(), StrategyConfig{});
  const json snap = pg.export_snapshot();
  pg.set_sync_connected(true);
  const auto v = pg.version();
  EXPECT_THROW(pg.import_snapshot(snap), InputError);
  EXPECT_EQ(pg.version(), v);

  // Disconnected but live objects still there: refused too.
  pg.set_sync_connected(false);
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  const PodId loc = pg.add_local_pod(local_pod(500, 512), "loc");
  ASSERT_TRUE(pg.schedule(loc).chosen.has_value());
  EXPECT_THROW(pg.import_snapshot(snap), InputError);

  // live_clear drops live objects only; local pods on live nodes go back to pending.
  pg.live_clear();
  EXPECT_TRUE(pg.state_json()["nodes"].empty());
  EXPECT_EQ(pod_named(pg, "loc")["state"], "pending");
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
  EXPECT_NO_THROW(pg.import_snapshot(snap));
}

TEST(PlaygroundLiveTest, LiveCallsBumpVersionOnlyOnChange) {
  Playground pg(no_nodes(), StrategyConfig{});
  std::uint64_t v = pg.version();
  auto bumped = [&] {
    const bool ok = pg.version() == v + 1;
    v = pg.version();
    return ok;
  };
  auto same = [&] { return pg.version() == v; };
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  EXPECT_TRUE(bumped());
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));  // a status-only node update
  EXPECT_TRUE(same());
  pg.live_upsert_node(knode("u-n1", "n1", 8000, 4096));
  EXPECT_TRUE(bumped());
  pg.live_upsert_pod(kpod("p1", "p", 500, 512));
  EXPECT_TRUE(bumped());
  pg.live_upsert_pod(kpod("p1", "p", 500, 512));  // a status-only MODIFIED: nothing ksim models changed
  EXPECT_TRUE(same());
  pg.live_upsert_pod(kpod("p1", "p", 500, 512, "n1"));
  EXPECT_TRUE(bumped());
  pg.live_upsert_pod(kpod("p1", "p", 500, 512, "n1"));
  EXPECT_TRUE(same());
  pg.live_replace_nodes({knode("u-n1", "n1", 8000, 4096)});  // a relist that matches
  EXPECT_TRUE(same());
  pg.live_replace_pods({kpod("p1", "p", 500, 512, "n1")});
  EXPECT_TRUE(same());
  pg.live_delete_pod("p1");
  EXPECT_TRUE(bumped());
  pg.live_delete_pod("ghost");
  EXPECT_TRUE(same());
  KubePod done = kpod("ghost", "g", 500, 512, "n1");
  done.phase = "Succeeded";
  pg.live_upsert_pod(done);  // a finished pod ksim never saw
  EXPECT_TRUE(same());
  pg.live_delete_node("u-n1");
  EXPECT_TRUE(bumped());
  pg.live_delete_node("u-n1");
  EXPECT_TRUE(same());
  pg.live_replace_all({});
  EXPECT_TRUE(same());
  pg.live_replace_nodes({});
  EXPECT_TRUE(same());
  pg.live_replace_pods({});
  EXPECT_TRUE(same());
  pg.live_replace_nodes({knode("u-n1", "n1", 4000, 4096)});
  EXPECT_TRUE(bumped());
  pg.live_replace_nodes({});
  EXPECT_TRUE(bumped());
  pg.live_clear();  // forgets p1's decided prediction
  EXPECT_TRUE(bumped());
  pg.live_clear();  // always bumps: it marks a sync stop, which the UI must see
  EXPECT_TRUE(bumped());
}

// A sync that runs for days decides pods without end: only undecided predictions and the last
// 500 disagreements are kept, while the agreement counts cover every decided pod.
TEST(PlaygroundLiveTest, LongChurnKeepsPredictionsBounded) {
  Playground pg(no_nodes(), StrategyConfig{});
  pg.live_upsert_node(knode("u-n1", "n1", 4000, 4096));
  constexpr int kPods = 2000;
  for (int i = 0; i < kPods; ++i) {
    const std::string uid = "p" + std::to_string(i);
    pg.live_upsert_pod(kpod(uid, uid, 100, 100));  // predicted on n1, the only node
    pg.live_upsert_pod(kpod(uid, uid, 100, 100, i % 2 == 0 ? "n1" : "elsewhere"));  // even: exact, odd: disagree
    pg.live_delete_pod(uid);
  }
  pg.live_upsert_pod(kpod("last", "last", 100, 100));  // undecided
  const Agreement a = pg.agreement();
  EXPECT_EQ(a.decided, std::size_t{kPods});
  EXPECT_EQ(a.exact, std::size_t{kPods / 2});
  EXPECT_EQ(pg.predictions().size(), 501u) << "the undecided one and the last 500 disagreements";
  EXPECT_EQ(prediction_of(pg, "p" + std::to_string(kPods - 1)).real_node, "elsewhere");
  EXPECT_FALSE(prediction_of(pg, "last").real_node.has_value());
  EXPECT_EQ(pg.check_invariants(), std::nullopt);
}
