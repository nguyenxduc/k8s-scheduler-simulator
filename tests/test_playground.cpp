#include "ksim/playground.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace ksim;
using nlohmann::json;

namespace {

ClusterConfig base_config(std::uint32_t initial = 2) {
  ClusterConfig c;
  NodeType t;
  t.name = "small";
  t.allocatable = {4000, 16384};
  t.hourly_cost_cents = 20;
  t.initial_count = initial;
  c.node_types.push_back(t);
  return c;
}

StrategyConfig named(const std::string& name, const std::string& placement, const std::string& preemption = "none") {
  StrategyConfig s;
  s.name = name;
  s.placement = placement;
  s.preemption = preemption;
  return s;
}

Pod pod_of(std::int64_t cpu, std::int64_t mem, std::int32_t priority = 0) {
  Pod p;
  p.requests = {cpu, mem};
  p.priority = priority;
  return p;
}

NodeSpec spec_of(const std::string& name, std::int64_t cpu, std::int64_t mem) {
  NodeSpec s;
  s.name = name;
  s.allocatable = {cpu, mem};
  return s;
}

json strip_version(json j) {
  j.erase("version");
  return j;
}

const json* find_by(const json& arr, const char* key, const json& value) {
  for (const json& e : arr) {
    if (e.at(key) == value) return &e;
  }
  return nullptr;
}

}  // namespace

TEST(PlaygroundTest, InitialNodesAreLocalAndPriced) {
  Playground pg(base_config(), StrategyConfig{});
  const json s = pg.state_json();
  ASSERT_EQ(s["nodes"].size(), 2u);
  EXPECT_EQ(s["nodes"][0]["name"], "small-0");
  EXPECT_EQ(s["nodes"][0]["origin"], "local");
  EXPECT_EQ(s["nodes"][0]["hourly_cost_cents"], 20);
  EXPECT_EQ(s["strategy"]["name"], "default");
}

TEST(PlaygroundTest, ScheduleBindsAndRecordsHistory) {
  Playground pg(base_config(), StrategyConfig{});
  const PodId id = pg.add_local_pod(pod_of(500, 512), "web");
  const Explanation ex = pg.schedule(id);
  ASSERT_TRUE(ex.chosen.has_value());
  const auto hist = pg.history(id);
  ASSERT_EQ(hist.size(), 1u);
  EXPECT_EQ(hist[0].strategy, "default");
  EXPECT_EQ(hist[0].explanation.chosen, ex.chosen);
  EXPECT_GT(hist[0].wall_ms, 0);

  const json s = pg.state_json();
  const json* p = find_by(s["pods"], "id", id);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ((*p)["state"], "running");
  EXPECT_EQ((*p)["node"], s["nodes"][*ex.chosen]["name"]);
  EXPECT_EQ((*p)["name"], "web");
  EXPECT_EQ((*p)["origin"], "local");
}

TEST(PlaygroundTest, FailedAttemptIsRecordedAndPodStaysPending) {
  Playground pg(base_config(), StrategyConfig{});
  const PodId id = pg.add_local_pod(pod_of(99000, 512), "huge");
  const Explanation ex = pg.schedule(id);
  EXPECT_FALSE(ex.chosen.has_value());
  EXPECT_FALSE(ex.failure.empty());
  EXPECT_EQ(pg.history(id).size(), 1u);
  EXPECT_EQ((*find_by(pg.state_json()["pods"], "id", id))["state"], "pending");
}

TEST(PlaygroundTest, ScheduleAppliesPreemptionVictims) {
  ClusterConfig c = base_config(0);
  Playground pg(c, named("pre", "kube-default", "greedy"));
  pg.add_local_node(spec_of("only", 1000, 1024), std::nullopt);
  const PodId low = pg.add_local_pod(pod_of(800, 512, 0), "low");
  ASSERT_TRUE(pg.schedule(low).chosen.has_value());
  const PodId high = pg.add_local_pod(pod_of(800, 512, 10), "high");
  const Explanation ex = pg.schedule(high);
  ASSERT_TRUE(ex.preemption.has_value());
  const json s = pg.state_json();
  EXPECT_EQ((*find_by(s["pods"], "id", high))["state"], "running");
  EXPECT_EQ((*find_by(s["pods"], "id", low))["state"], "pending");
}

TEST(PlaygroundTest, HistoryCappedAt20) {
  Playground pg(base_config(), StrategyConfig{});
  const PodId id = pg.add_local_pod(pod_of(99000, 512), "huge");
  for (int i = 0; i < 25; ++i) pg.schedule(id);
  EXPECT_EQ(pg.history(id).size(), 20u);
}

TEST(PlaygroundTest, HistoryKeepsNewestLast) {
  Playground pg(base_config(), StrategyConfig{});
  const PodId id = pg.add_local_pod(pod_of(99000, 512), "huge");
  pg.schedule(id);
  pg.set_strategy(named("second", "first-fit"));
  pg.schedule(id);
  const auto hist = pg.history(id);
  ASSERT_EQ(hist.size(), 2u);
  EXPECT_EQ(hist[0].strategy, "default");
  EXPECT_EQ(hist[1].strategy, "second");
}

TEST(PlaygroundTest, StrategyChangeKeepsRunningPods) {
  Playground pg(base_config(), StrategyConfig{});  // kube-default spreads
  const PodId a = pg.add_local_pod(pod_of(500, 512), "a");
  const NodeId a_node = *pg.schedule(a).chosen;
  pg.set_strategy(named("pack", "best-fit"));
  EXPECT_EQ((*find_by(pg.state_json()["pods"], "id", a))["node"], pg.state_json()["nodes"][a_node]["name"]);

  const PodId b = pg.add_local_pod(pod_of(500, 512), "b");
  const Explanation ex = pg.schedule(b);
  EXPECT_EQ(ex.strategy, "pack");
  EXPECT_EQ(ex.chosen, a_node);  // best-fit packs onto the busier node
  EXPECT_EQ(pg.history(b)[0].strategy, "pack");
}

TEST(PlaygroundTest, RemoveNodeReturnsPodsToPending) {
  Playground pg(base_config(1), StrategyConfig{});
  const PodId id = pg.add_local_pod(pod_of(500, 512), "p");
  ASSERT_TRUE(pg.schedule(id).chosen.has_value());
  pg.remove_local_node("small-0");
  const json s = pg.state_json();
  EXPECT_TRUE(s["nodes"].empty());
  const json* p = find_by(s["pods"], "id", id);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ((*p)["state"], "pending");
  EXPECT_TRUE((*p)["node"].is_null());
  // The name is free again.
  EXPECT_NO_THROW(pg.add_local_node(spec_of("small-0", 1000, 1024), std::nullopt));
}

TEST(PlaygroundTest, NodeNamesAreUnique) {
  Playground pg(base_config(1), StrategyConfig{});
  EXPECT_THROW(pg.add_local_node(spec_of("small-0", 1000, 1024), std::nullopt), InputError);
  pg.add_local_node(spec_of("small-2", 1000, 1024), std::nullopt);  // type-made node would be "small-2"
  EXPECT_THROW(pg.add_local_node_of_type("small"), InputError);
  EXPECT_THROW(pg.add_local_node_of_type("nope"), InputError);
}

TEST(PlaygroundTest, PricesFollowTypesAndCanBeCleared) {
  Playground pg(base_config(0), StrategyConfig{});
  pg.add_local_node_of_type("small");
  pg.add_local_node(spec_of("custom", 1000, 1024), 7);
  pg.add_local_node(spec_of("free", 1000, 1024), std::nullopt);
  json s = pg.state_json();
  EXPECT_EQ(s["nodes"][0]["hourly_cost_cents"], 20);
  EXPECT_EQ(s["nodes"][1]["hourly_cost_cents"], 7);
  EXPECT_TRUE(s["nodes"][2]["hourly_cost_cents"].is_null());
  pg.set_node_price("small-0", std::nullopt);
  pg.set_node_price("free", 3);
  s = pg.state_json();
  EXPECT_TRUE(s["nodes"][0]["hourly_cost_cents"].is_null());
  EXPECT_EQ(s["nodes"][2]["hourly_cost_cents"], 3);
  EXPECT_THROW(pg.set_node_price("free", -1), InputError);
  EXPECT_THROW(pg.set_node_price("ghost", 1), InputError);
}

TEST(PlaygroundTest, BadInputThrowsInputError) {
  Playground pg(base_config(), StrategyConfig{});
  EXPECT_THROW(pg.add_local_node(spec_of("", 1000, 1024), std::nullopt), InputError);
  EXPECT_THROW(pg.add_local_node(spec_of("neg", -1, 1024), std::nullopt), InputError);
  EXPECT_THROW(pg.add_local_pod(pod_of(-1, 0), "p"), InputError);
  EXPECT_THROW(pg.schedule(99), InputError);
  EXPECT_THROW(pg.explain(99), InputError);
  EXPECT_THROW(pg.history(99), InputError);
  EXPECT_THROW(pg.remove_local_pod(99), InputError);
  EXPECT_THROW(pg.remove_local_node("ghost"), InputError);
  const PodId id = pg.add_local_pod(pod_of(1, 1), "p");
  pg.remove_local_pod(id);
  EXPECT_THROW(pg.schedule(id), InputError);  // retired
  EXPECT_THROW(pg.remove_local_pod(id), InputError);
}

TEST(PlaygroundTest, ExplainDoesNotMutate) {
  Playground pg(base_config(), StrategyConfig{});
  const PodId id = pg.add_local_pod(pod_of(500, 512), "p");
  const auto v = pg.version();
  const Explanation ex = pg.explain(id);
  EXPECT_TRUE(ex.chosen.has_value());
  EXPECT_EQ(pg.version(), v);
  EXPECT_TRUE(pg.history(id).empty());
  EXPECT_EQ((*find_by(pg.state_json()["pods"], "id", id))["state"], "pending");
}

TEST(PlaygroundTest, ResetLocalClearsEverything) {
  Playground pg(base_config(), StrategyConfig{});
  pg.schedule(pg.add_local_pod(pod_of(500, 512), "p"));
  pg.reset_local();
  const json s = pg.state_json();
  EXPECT_TRUE(s["nodes"].empty());
  EXPECT_TRUE(s["pods"].empty());
  EXPECT_NO_THROW(pg.add_local_node(spec_of("small-0", 1000, 1024), std::nullopt));
}

TEST(PlaygroundTest, SnapshotRoundTrip) {
  Playground pg(base_config(), named("pack", "best-fit", "greedy"));
  NodeSpec gpu = spec_of("gpu", 8000, 32768);
  gpu.labels = {{"disk", "ssd"}};
  gpu.taints = {{"dedicated", "gpu"}};
  gpu.schedulable = false;
  pg.add_local_node(gpu, 90);
  pg.add_local_node(spec_of("bare", 2000, 2048), std::nullopt);
  Pod fancy = pod_of(500, 512, 5);
  fancy.labels = {{"app", "web"}};
  fancy.node_selector = {{"zone", "a"}};
  fancy.tolerations = {{"dedicated", "gpu"}};
  fancy.anti_affinity = AntiAffinity{"hostname", {"app", "web"}};
  fancy.evictable = false;
  pg.schedule(pg.add_local_pod(fancy, "fancy"));
  pg.schedule(pg.add_local_pod(pod_of(300, 256), "plain"));
  pg.add_local_pod(pod_of(99000, 1), "pending");

  const json before = strip_version(pg.state_json());
  const json snap = pg.export_snapshot();
  EXPECT_TRUE(snap.contains("format_version"));
  pg.reset_local();
  ASSERT_NE(strip_version(pg.state_json()), before);
  pg.import_snapshot(json::parse(snap.dump()));
  EXPECT_EQ(strip_version(pg.state_json()), before);
}

TEST(PlaygroundTest, ImportSnapshotReplacesAndClearsHistory) {
  Playground a(base_config(), StrategyConfig{});
  a.add_local_pod(pod_of(100, 100), "from-a");
  const json snap = a.export_snapshot();
  Playground b(base_config(), StrategyConfig{});
  const PodId old = b.add_local_pod(pod_of(100, 100), "old");
  b.schedule(old);
  b.import_snapshot(snap);
  const json s = b.state_json();
  ASSERT_EQ(s["pods"].size(), 1u);
  EXPECT_EQ(s["pods"][0]["name"], "from-a");
  EXPECT_TRUE(b.history(0).empty());
}

TEST(PlaygroundTest, BadSnapshotIsRejectedAndLeavesStateUnchanged) {
  Playground pg(base_config(), StrategyConfig{});
  pg.schedule(pg.add_local_pod(pod_of(500, 512), "p"));
  const json good = pg.export_snapshot();
  const json before = pg.state_json();

  auto mutated = [&](auto&& edit) {
    json j = good;
    edit(j);
    return j;
  };
  const std::vector<json> bad = {
      json(5),
      json::array(),
      mutated([](json& j) { j["format_version"] = 99; }),
      mutated([](json& j) { j.erase("format_version"); }),
      mutated([](json& j) { j["nodes"] = "x"; }),
      mutated([](json& j) { j["nodes"][0]["name"] = 3; }),
      mutated([](json& j) { j["nodes"][0]["allocatable"]["cpu_m"] = "lots"; }),
      mutated([](json& j) { j["nodes"][0]["allocatable"]["cpu_m"] = -1; }),
      mutated([](json& j) { j["nodes"][1]["name"] = j["nodes"][0]["name"]; }),
      mutated([](json& j) { j["nodes"][0]["hourly_cost_cents"] = -5; }),
      mutated([](json& j) { j["nodes"][0]["labels"] = json::array(); }),
      mutated([](json& j) { j["pods"][0]["requests"]["mem_mib"] = 1.5; }),
      mutated([](json& j) { j["pods"][0]["priority"] = 99999999999LL; }),
      mutated([](json& j) { j["pods"][0]["node"] = "ghost"; }),
      mutated([](json& j) { j["strategy"]["placement"] = "bogus"; }),
      mutated([](json& j) { j["strategy"]["sample_percent"] = "x"; }),
  };
  for (std::size_t i = 0; i < bad.size(); ++i) {
    const auto v = pg.version();
    EXPECT_THROW(pg.import_snapshot(bad[i]), InputError) << "case " << i;
    EXPECT_EQ(pg.state_json(), before) << "case " << i;
    EXPECT_EQ(pg.version(), v) << "case " << i;
  }
}

TEST(PlaygroundTest, SnapshotPodThatNoLongerFitsStaysPending) {
  Playground pg(base_config(), StrategyConfig{});
  pg.schedule(pg.add_local_pod(pod_of(500, 512), "p"));
  json snap = pg.export_snapshot();
  snap["pods"][0]["requests"]["cpu_m"] = 1000000;  // does not fit its node any more
  ASSERT_NO_THROW(pg.import_snapshot(snap));
  const json p = pg.state_json()["pods"][0];
  EXPECT_EQ(p["state"], "pending");
  EXPECT_TRUE(p["node"].is_null());
}

TEST(PlaygroundTest, ImportKubectlList) {
  std::ifstream in(std::string(KSIM_SOURCE_DIR) + "/tests/data/kube/list.json");
  json list = json::parse(in);
  list["items"][2]["spec"]["nodeName"] = "n1";  // the pending pod is actually bound
  json lost = list["items"][2];                 // a bound pod whose node is not in the list
  lost["metadata"]["name"] = "lost";
  lost["metadata"]["uid"] = "u-p9";
  lost["spec"]["nodeName"] = "elsewhere";
  list["items"].push_back(lost);

  Playground pg(base_config(0), StrategyConfig{});
  pg.import_kubectl(list);
  const json s = pg.state_json();
  ASSERT_EQ(s["nodes"].size(), 1u);  // n1
  EXPECT_EQ(s["nodes"][0]["name"], "n1");
  EXPECT_EQ(s["nodes"][0]["origin"], "local");
  EXPECT_TRUE(s["nodes"][0]["hourly_cost_cents"].is_null());
  ASSERT_EQ(s["pods"].size(), 2u);  // the Succeeded pod is dropped
  EXPECT_EQ(s["pods"][0]["name"], "default/waiting");
  EXPECT_EQ(s["pods"][0]["state"], "running");
  EXPECT_EQ(s["pods"][0]["node"], "n1");
  EXPECT_EQ(s["pods"][1]["state"], "pending");

  // Importing the same list again would duplicate node n1: refused, nothing changes.
  const json before = pg.state_json();
  EXPECT_THROW(pg.import_kubectl(list), InputError);
  EXPECT_EQ(pg.state_json(), before);
  EXPECT_THROW(pg.import_kubectl(json::parse(R"({"kind":"List","items":"x"})")), InputError);
  EXPECT_EQ(pg.state_json(), before);
}

TEST(PlaygroundTest, VersionIncrementsOnEveryMutation) {
  Playground pg(base_config(0), StrategyConfig{});
  std::uint64_t v = pg.version();
  auto bumped = [&] {
    const bool ok = pg.version() == v + 1;
    v = pg.version();
    return ok;
  };
  pg.add_local_node(spec_of("a", 4000, 4096), std::nullopt);
  EXPECT_TRUE(bumped());
  pg.add_local_node_of_type("small");
  EXPECT_TRUE(bumped());
  pg.set_node_price("a", 5);
  EXPECT_TRUE(bumped());
  const PodId p = pg.add_local_pod(pod_of(100, 100), "p");
  EXPECT_TRUE(bumped());
  pg.schedule(p);
  EXPECT_TRUE(bumped());
  pg.set_strategy(named("x", "first-fit"));
  EXPECT_TRUE(bumped());
  pg.remove_local_pod(p);
  EXPECT_TRUE(bumped());
  pg.remove_local_node("a");
  EXPECT_TRUE(bumped());
  pg.import_snapshot(pg.export_snapshot());
  EXPECT_TRUE(bumped());
  pg.reset_local();
  EXPECT_TRUE(bumped());

  // Reads and failed mutations leave it alone.
  (void)pg.state_json();
  (void)pg.export_snapshot();
  EXPECT_THROW(pg.remove_local_node("ghost"), InputError);
  EXPECT_THROW(pg.add_local_pod(pod_of(-1, 0), "bad"), InputError);
  EXPECT_THROW(pg.import_snapshot(json(1)), InputError);
  EXPECT_EQ(pg.version(), v);
}

TEST(PlaygroundTest, ConcurrentCallsAreSafe) {
  Playground pg(base_config(4), StrategyConfig{});
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&pg, t] {
      for (int i = 0; i < 50; ++i) {
        const PodId id = pg.add_local_pod(pod_of(10, 10), "t" + std::to_string(t));
        pg.schedule(id);
        (void)pg.state_json();
      }
    });
  }
  for (auto& th : threads) th.join();
  EXPECT_EQ(pg.state_json()["pods"].size(), 200u);
}

// QA: a 0-CPU or 0-memory node plus a pod with no requests killed the server with SIGFPE.
TEST(PlaygroundTest, ZeroCapacityNodeDoesNotCrashAnyPlacement) {
  for (const char* placement : {"kube-default", "best-fit", "first-fit", "ffd-batch"}) {
    for (Resources cap : {Resources{0, 8000}, Resources{1000, 0}, Resources{0, 0}}) {
      Playground pg(base_config(0), named("s", placement));
      pg.add_local_node(spec_of("z", cap.cpu_m, cap.mem_mib), std::nullopt);
      const PodId id = pg.add_local_pod(pod_of(0, 0), "p");
      EXPECT_TRUE(pg.explain(id).chosen.has_value()) << placement;
      EXPECT_TRUE(pg.schedule(id).chosen.has_value()) << placement;
    }
  }
}

// The demo scenarios in web/scenarios/ promise outcomes in their UI hints; keep them true.
TEST(PlaygroundTest, DemoScenariosLoadAndMatchTheirHints) {
  const std::string dir = std::string(KSIM_SOURCE_DIR) + "/web/scenarios/";
  auto load = [&](const std::string& file, Playground& pg) {
    std::ifstream in(dir + file + ".json");
    ASSERT_TRUE(in) << file;
    pg.import_snapshot(json::parse(in));
    const json state = pg.state_json();  // keep it alive: the loop below borrows from it
    for (const json& p : state["pods"]) {  // every pod the file binds really runs
      if (!p["node"].is_null()) {
        EXPECT_EQ(p["state"], "running") << file << " " << p["name"];
      }
    }
  };
  auto id_of = [](const Playground& pg, const std::string& name) {
    const json state = pg.state_json();
    for (const json& p : state["pods"])
      if (p["name"] == name) return p["id"].get<PodId>();
    ADD_FAILURE() << "no pod " << name;
    return PodId{0};
  };
  auto chosen = [](const Playground& pg, PodId id) {
    const auto c = pg.explain(id).chosen;
    return c ? pg.node_name(*c).value_or("?") : std::string("none");
  };
  auto victims = [](const Playground& pg, PodId id) {
    std::vector<std::string> out;
    const auto plan = pg.explain(id).preemption;
    if (plan) {
      for (PodId v : plan->victims) out.push_back(pg.pod_name(v).value_or("?"));
    }
    return out;
  };
  auto with = [](Playground& pg, auto change) {
    StrategyConfig s = parse_strategy_config(pg.export_snapshot()["strategy"].dump(), "test");
    change(s);
    pg.set_strategy(s);
  };

  Playground pg(base_config(0), StrategyConfig{});
  load("1-filter-and-score", pg);
  EXPECT_EQ(chosen(pg, id_of(pg, "web-1")), "node-b");

  load("2-constraints", pg);
  EXPECT_EQ(chosen(pg, id_of(pg, "db-1")), "node-1");
  EXPECT_EQ(chosen(pg, id_of(pg, "gpu-job")), "node-2");
  EXPECT_EQ(chosen(pg, id_of(pg, "web-2")), "node-2");
  EXPECT_EQ(chosen(pg, id_of(pg, "web-3")), "node-3");

  load("3-spread-vs-pack", pg);
  const PodId a = id_of(pg, "pod-a");
  EXPECT_EQ(chosen(pg, a), "node-3");
  for (const char* placement : {"first-fit", "best-fit"}) {
    with(pg, [&](StrategyConfig& s) { s.placement = placement; });
    EXPECT_EQ(chosen(pg, a), "node-1") << placement;
  }

  load("4-preemption", pg);
  const PodId vip = id_of(pg, "vip");
  EXPECT_EQ(victims(pg, vip), std::vector<std::string>{"cache"});
  with(pg, [](StrategyConfig& s) { s.preemption = "greedy"; });
  EXPECT_EQ(victims(pg, vip), (std::vector<std::string>{"batch-a", "batch-b"}));
  with(pg, [](StrategyConfig& s) { s.preemption = "none"; });
  EXPECT_EQ(chosen(pg, vip), "none");

  load("5-no-feasible-node", pg);
  EXPECT_EQ(chosen(pg, id_of(pg, "huge")), "none");
  EXPECT_EQ(chosen(pg, id_of(pg, "needs-nvme")), "none");
}
