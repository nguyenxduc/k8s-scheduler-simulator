#include "ksim/kube_sync.hpp"

#include "fake_kube_api.hpp"
#include "ksim/config.hpp"
#include "ksim/playground.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace ksim;
using ksim::test::FakeKubeApi;
using nlohmann::json;
using namespace std::chrono_literals;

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

json node_json(const std::string& uid, const std::string& name, const std::string& rv, const std::string& cpu = "4") {
  return {{"kind", "Node"},
          {"metadata", {{"uid", uid}, {"name", name}, {"resourceVersion", rv}}},
          {"status", {{"allocatable", {{"cpu", cpu}, {"memory", "8Gi"}}}}}};
}

json pod_json(const std::string& uid, const std::string& name, const std::string& rv,
              std::optional<std::string> node = std::nullopt) {
  json spec = {{"containers", json::array({{{"name", "c"}, {"resources", {{"requests", {{"cpu", "100m"}, {"memory", "64Mi"}}}}}}})}};
  if (node) spec["nodeName"] = *node;
  return {{"kind", "Pod"},
          {"metadata", {{"uid", uid}, {"name", name}, {"namespace", "default"}, {"resourceVersion", rv}}},
          {"spec", spec},
          {"status", {{"phase", node ? "Running" : "Pending"}}}};
}

template <class F>
bool eventually(F f, std::chrono::milliseconds timeout = 3s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (f()) return true;
    std::this_thread::sleep_for(2ms);
  }
  return f();
}

std::vector<json> many_nodes(const std::string& prefix, int n, const std::string& rv) {
  std::vector<json> out;
  for (int i = 0; i < n; ++i) out.push_back(node_json(prefix + std::to_string(i), prefix + "-" + std::to_string(i), rv));
  return out;
}

// Names of live objects in the playground (pods are "namespace/name").
std::set<std::string> live(const Playground& pg, const char* kind) {
  std::set<std::string> out;
  const json s = pg.state_json();  // keep the temporary alive for the loop
  for (const json& o : s[kind]) {
    if (o["origin"] == "live") out.insert(o["name"].get<std::string>());
  }
  return out;
}

std::int64_t node_cpu(const Playground& pg, const std::string& name) {
  const json s = pg.state_json();
  for (const json& n : s["nodes"]) {
    if (n["name"] == name) return n["allocatable"]["cpu_m"].get<std::int64_t>();
  }
  return -1;
}

// A fake with one node and one pod listed at version 10, and a sync watching both.
struct Fixture {
  FakeKubeApi api;
  Playground pg{no_nodes(), StrategyConfig{}};
  std::optional<KubeSync> sync;

  Fixture() {
    api.set_list("nodes", {node_json("n1", "node-1", "10")}, "10");
    api.set_list("pods", {pod_json("p1", "pod-1", "10", "node-1")}, "10");
  }
  void start() {
    sync.emplace(pg, api.url(), 5ms);
    sync->start();
    ASSERT_TRUE(eventually([&] { return api.watches("nodes") == 1 && api.watches("pods") == 1; }));
    ASSERT_TRUE(eventually([&] { return sync->status().state == "watching"; }));
  }
};

}  // namespace

TEST(LineBufferTest, SplitsAcrossChunksAndJoinsMany) {
  LineBuffer b;
  const std::string event = R"({"type":"ADDED","object":{"metadata":{"name":"a"}}})";
  EXPECT_TRUE(b.feed(event.substr(0, 10)).empty());
  EXPECT_TRUE(b.feed(event.substr(10, 20)).empty());
  EXPECT_EQ(b.feed(event.substr(30) + "\n"), std::vector<std::string>{event});

  EXPECT_EQ(b.feed("one\ntwo\nthree\n"), (std::vector<std::string>{"one", "two", "three"}));
  EXPECT_EQ(b.feed("four\nfi"), std::vector<std::string>{"four"});
  EXPECT_EQ(b.feed("ve\n"), std::vector<std::string>{"five"});
  EXPECT_TRUE(b.feed("").empty());
}

// A stream that never sends a newline must not grow without bound.
TEST(LineBufferTest, LineLongerThanTheCapOverflows) {
  LineBuffer b(8);
  EXPECT_EQ(b.feed("12345678\n"), std::vector<std::string>{"12345678"});
  EXPECT_TRUE(b.feed("1234").empty());
  EXPECT_FALSE(b.overflowed());
  EXPECT_TRUE(b.feed("56789").empty());
  EXPECT_TRUE(b.overflowed());
  EXPECT_TRUE(b.feed("\nnext\n").empty()) << "stays stopped";

  LineBuffer one(8);
  EXPECT_TRUE(one.feed("ok\n123456789\n").size() <= 1);
  EXPECT_TRUE(one.overflowed()) << "a complete line in one chunk counts too";
}

TEST(KubeSyncTest, ListThenWatchAppliesEvents) {
  Fixture f;
  f.start();
  EXPECT_EQ(live(f.pg, "nodes"), std::set<std::string>{"node-1"});
  EXPECT_EQ(live(f.pg, "pods"), std::set<std::string>{"default/pod-1"});
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=10&allowWatchBookmarks=true&timeoutSeconds=50");
  EXPECT_EQ(f.api.last_watch("pods"), "/api/v1/pods?watch=true&resourceVersion=10&allowWatchBookmarks=true&timeoutSeconds=50");

  const std::uint64_t v0 = f.pg.version();
  // Review Focus 1: one event over three chunks, then several events in one chunk.
  const std::string added = json{{"type", "ADDED"}, {"object", node_json("n2", "node-2", "11")}}.dump() + "\n";
  f.api.push("nodes", added.substr(0, 7));
  std::this_thread::sleep_for(20ms);
  f.api.push("nodes", added.substr(7, 40));
  std::this_thread::sleep_for(20ms);
  f.api.push("nodes", added.substr(47));
  f.api.push("nodes", json{{"type", "MODIFIED"}, {"object", node_json("n1", "node-1", "12", "8")}}.dump() + "\n" +
                          json{{"type", "ADDED"}, {"object", node_json("n3", "node-3", "13")}}.dump() + "\n" +
                          json{{"type", "DELETED"}, {"object", node_json("n3", "node-3", "14")}}.dump() + "\n");
  f.api.push_event("pods", "ADDED", pod_json("p2", "pod-2", "15"));
  f.api.push_event("pods", "DELETED", pod_json("p1", "pod-1", "16", "node-1"));

  ASSERT_TRUE(eventually([&] {
    return live(f.pg, "nodes") == std::set<std::string>{"node-1", "node-2"} &&
           live(f.pg, "pods") == std::set<std::string>{"default/pod-2"} && node_cpu(f.pg, "node-1") == 8000 &&
           f.sync->status().node_rv == "14";
  }));
  std::this_thread::sleep_for(30ms);
  EXPECT_EQ(f.pg.version(), v0 + 6) << "each event applied exactly once";
  const SyncStatus s = f.sync->status();
  EXPECT_EQ(s.state, "watching");
  EXPECT_EQ(s.node_rv, "14");
  EXPECT_EQ(s.pod_rv, "16");
  EXPECT_EQ(s.nodes, 2u);
  EXPECT_EQ(s.pods, 1u);
  EXPECT_EQ(s.reconnects, 0u);
  EXPECT_GT(s.last_event_wall_ms, 0);
  EXPECT_EQ(f.pg.check_invariants(), std::nullopt);

  f.sync->stop();
  EXPECT_TRUE(live(f.pg, "nodes").empty());
  EXPECT_TRUE(live(f.pg, "pods").empty());
  EXPECT_EQ(f.sync->status().state, "disconnected");
}

TEST(KubeSyncTest, BookmarkUpdatesVersionOnly) {
  Fixture f;
  f.start();
  const std::uint64_t v0 = f.pg.version();
  f.api.push_event("nodes", "BOOKMARK", {{"kind", "Node"}, {"metadata", {{"resourceVersion", "50"}}}});
  ASSERT_TRUE(eventually([&] { return f.sync->status().node_rv == "50"; }));
  EXPECT_EQ(f.pg.version(), v0);
  EXPECT_EQ(live(f.pg, "nodes"), std::set<std::string>{"node-1"});
  EXPECT_EQ(f.sync->status().pod_rv, "10");
}

TEST(KubeSyncTest, GoneTriggersRelist) {
  Fixture f;
  f.start();

  // An ERROR event with code 410: relist and reconcile.
  f.api.set_list("nodes", {node_json("n2", "node-2", "20")}, "20");
  f.api.push_event("nodes", "ERROR", {{"kind", "Status"}, {"status", "Failure"}, {"reason", "Expired"}, {"code", 410}});
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 2; }));
  EXPECT_EQ(f.api.lists("nodes"), 2u);
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=20&allowWatchBookmarks=true&timeoutSeconds=50");
  EXPECT_EQ(live(f.pg, "nodes"), std::set<std::string>{"node-2"});

  // HTTP 410 on the watch request: relist too.
  f.api.set_list("nodes", {node_json("n3", "node-3", "30")}, "30");
  // The log shows the watch before its stream opens; dropping earlier would miss it.
  ASSERT_TRUE(eventually([&] { return f.api.streams("nodes") == 2; }));
  f.api.gone_next_watch("nodes");
  f.api.drop_watch("nodes");
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 4; }));
  EXPECT_EQ(f.api.lists("nodes"), 3u);
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=30&allowWatchBookmarks=true&timeoutSeconds=50");
  EXPECT_EQ(live(f.pg, "nodes"), std::set<std::string>{"node-3"});
  EXPECT_EQ(f.api.lists("pods"), 1u) << "the other kind does not relist";
  EXPECT_EQ(live(f.pg, "pods"), std::set<std::string>{"default/pod-1"});
  EXPECT_EQ(f.sync->status().node_rv, "30");
}

TEST(KubeSyncTest, DroppedConnectionReconnectsFromLastVersion) {
  Fixture f;
  f.start();
  f.api.push_event("nodes", "ADDED", node_json("n2", "node-2", "15"));
  ASSERT_TRUE(eventually([&] { return f.sync->status().node_rv == "15"; }));
  f.api.drop_watch("nodes");
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 2; }));
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=15&allowWatchBookmarks=true&timeoutSeconds=50");
  EXPECT_EQ(f.api.lists("nodes"), 1u) << "no relist after a dropped connection";
  EXPECT_EQ(f.sync->status().reconnects, 1u);
  EXPECT_EQ(live(f.pg, "nodes"), (std::set<std::string>{"node-1", "node-2"}));
}

TEST(KubeSyncTest, OnlyGetRequests) {
  Fixture f;
  f.api.set_list("nodes", many_nodes("a", 600, "10"), "10");  // two pages
  f.start();
  ASSERT_EQ(f.api.count("/api/v1/nodes?limit=500&continue="), 1u);
  f.api.push_event("pods", "ADDED", pod_json("p2", "pod-2", "11"));
  f.api.drop_watch("pods");
  ASSERT_TRUE(eventually([&] { return f.api.watches("pods") == 2; }));
  f.sync->stop();
  const auto log = f.api.log();
  ASSERT_GE(log.size(), 6u);
  for (const auto& r : log) EXPECT_EQ(r.method, "GET") << r.target;
}

TEST(KubeSyncTest, StopJoinsPromptly) {
  Fixture f;
  f.start();
  std::this_thread::sleep_for(50ms);  // let both watches sit idle
  const auto t0 = std::chrono::steady_clock::now();
  f.sync->stop();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 1s);
  EXPECT_EQ(f.sync->status().state, "disconnected");
  EXPECT_TRUE(live(f.pg, "nodes").empty());
  f.sync->stop();  // idempotent
  const auto t1 = std::chrono::steady_clock::now();
  f.sync.reset();  // destructor after stop
  EXPECT_LT(std::chrono::steady_clock::now() - t1, 1s);
}

TEST(KubeSyncTest, MalformedObjectsAreSkipped) {
  Fixture f;
  f.api.set_list("nodes", {node_json("n1", "node-1", "10"), json{{"kind", "Node"}, {"metadata", {{"uid", "bad"}}}}}, "10");
  f.start();
  EXPECT_EQ(live(f.pg, "nodes"), std::set<std::string>{"node-1"});
  f.api.push("nodes", "this is not json\n");
  f.api.push_event("nodes", "ADDED", {{"kind", "Node"}, {"metadata", {{"uid", "bad2"}, {"resourceVersion", "11"}}}});
  f.api.push_event("nodes", "ADDED", node_json("n2", "node-2", "12"));
  ASSERT_TRUE(eventually([&] { return live(f.pg, "nodes") == std::set<std::string>{"node-1", "node-2"}; }));
  const SyncStatus s = f.sync->status();
  EXPECT_EQ(s.reconnects, 0u);
  EXPECT_EQ(s.ignored.size(), 3u);
  EXPECT_EQ(f.api.watches("nodes"), 1u);
}

TEST(KubeSyncTest, RejectsAnythingButPlainHttpHostPort) {
  Playground pg(no_nodes(), StrategyConfig{});
  EXPECT_NO_THROW((KubeSync{pg, "http://127.0.0.1:8001"}));
  EXPECT_NO_THROW((KubeSync{pg, "http://localhost:8001/"}));
  EXPECT_NO_THROW((KubeSync{pg, "http://[::1]:8001"}));  // kubectl proxy --address ::1
  for (const char* bad : {"https://127.0.0.1:8001", "127.0.0.1:8001", "http://127.0.0.1:8001/api", "http://127.0.0.1",
                          "http://:8001", "http://127.0.0.1:0", "http://127.0.0.1:99999", "http://127.0.0.1:80x",
                          "http://[]:8001", "http://[::1:8001", "http://[::1]x:8001", "http://[a/b]:8001"}) {
    EXPECT_THROW((KubeSync{pg, bad}), InputError) << bad;
  }
}

TEST(KubeSyncTest, PaginatedListAppliesOnceAfterLastPage) {
  FakeKubeApi api;
  Playground pg(no_nodes(), StrategyConfig{});
  api.set_list("nodes", many_nodes("a", 1100, "7"), "7");
  api.set_list("pods", {}, "7");
  const std::uint64_t v0 = pg.version();
  KubeSync sync(pg, api.url(), 5ms);
  sync.start();
  ASSERT_TRUE(eventually([&] { return api.watches("nodes") == 1 && api.watches("pods") == 1; }));
  EXPECT_EQ(api.lists("nodes"), 3u);
  EXPECT_EQ(api.count("/api/v1/nodes?limit=500&continue="), 2u);
  EXPECT_EQ(api.count("/api/v1/pods?limit=500"), 1u);
  EXPECT_EQ(pg.version(), v0 + 1) << "one node replace, after the last page; the empty pod list changes nothing";
  EXPECT_EQ(live(pg, "nodes").size(), 1100u);
  EXPECT_EQ(api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=7&allowWatchBookmarks=true&timeoutSeconds=50");
  const SyncStatus s = sync.status();
  EXPECT_EQ(s.nodes, 1100u);
  EXPECT_EQ(s.node_rv, "7");
  EXPECT_EQ(s.reconnects, 0u);
  EXPECT_EQ(s.last_error, "");
}

TEST(KubeSyncTest, ExpiredContinueTokenRestartsFromFirstPage) {
  FakeKubeApi api;
  Playground pg(no_nodes(), StrategyConfig{});
  api.set_list("nodes", many_nodes("a", 600, "7"), "7");
  api.set_list("pods", {}, "7");
  api.fail_list_page("nodes", 1, 410, 1);
  KubeSync sync(pg, api.url(), 5ms);
  sync.start();
  ASSERT_TRUE(eventually([&] { return api.watches("nodes") == 1; }));
  EXPECT_EQ(api.lists("nodes"), 4u) << "page 0, page 1 (410), page 0, page 1";
  EXPECT_EQ(live(pg, "nodes").size(), 600u);
  EXPECT_EQ(sync.status().reconnects, 0u);
}

TEST(KubeSyncTest, FailedRelistKeepsLiveObjects) {
  Fixture f;
  f.api.set_list("nodes", many_nodes("a", 600, "10"), "10");
  f.start();
  ASSERT_EQ(live(f.pg, "nodes").size(), 600u);
  const std::uint64_t v0 = f.pg.version();

  f.api.set_list("nodes", many_nodes("b", 600, "20"), "20");
  f.api.fail_list_page("nodes", 1, 500);
  f.api.push_event("nodes", "ERROR", {{"kind", "Status"}, {"code", 410}});
  ASSERT_TRUE(eventually([&] { return f.sync->status().reconnects >= 2; }));
  SyncStatus s = f.sync->status();
  EXPECT_NE(s.last_error.find("500"), std::string::npos) << s.last_error;
  EXPECT_EQ(s.node_rv, "10");
  EXPECT_EQ(s.nodes, 600u);
  EXPECT_TRUE(s.ignored.empty());
  EXPECT_EQ(f.pg.version(), v0) << "a failed relist changes nothing";
  EXPECT_EQ(live(f.pg, "nodes").count("a-0"), 1u);
  EXPECT_EQ(f.api.watches("nodes"), 1u);

  f.api.fail_list_page("nodes", 1, 0, 0);  // heal
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 2; }));
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=20&allowWatchBookmarks=true&timeoutSeconds=50");
  const std::set<std::string> nodes = live(f.pg, "nodes");
  EXPECT_EQ(nodes.size(), 600u);
  EXPECT_EQ(nodes.count("b-0"), 1u);
  s = f.sync->status();
  EXPECT_EQ(s.node_rv, "20");
  EXPECT_EQ(s.last_error, "");
}

TEST(KubeSyncTest, EmptyListVersionIsAFailure) {
  Fixture f;
  f.api.set_list("nodes", {node_json("n1", "node-1", "10")}, "");
  f.sync.emplace(f.pg, f.api.url(), 5ms);
  f.sync->start();
  ASSERT_TRUE(eventually([&] { return f.sync->status().reconnects >= 1; }));
  EXPECT_NE(f.sync->status().last_error.find("resourceVersion"), std::string::npos) << f.sync->status().last_error;
  EXPECT_TRUE(live(f.pg, "nodes").empty());
  EXPECT_EQ(f.api.watches("nodes"), 0u);

  f.api.set_list("nodes", {node_json("n1", "node-1", "10")}, "10");
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 1; }));
  EXPECT_EQ(live(f.pg, "nodes"), std::set<std::string>{"node-1"});
}

// A server-side watch timeout ends the stream cleanly: watch again from the last version, with
// no error, no reconnect and no relist.
TEST(KubeSyncTest, WatchTimeoutIsNotAnError) {
  Fixture f;
  f.start();
  f.api.end_watch("nodes");
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 2; }));
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=10&allowWatchBookmarks=true&timeoutSeconds=50");
  const SyncStatus s = f.sync->status();
  EXPECT_EQ(s.last_error, "");
  EXPECT_EQ(s.reconnects, 0u);
  EXPECT_EQ(f.api.lists("nodes"), 1u);
  f.api.push_event("nodes", "ADDED", node_json("n2", "node-2", "11"));  // the new watch works
  ASSERT_TRUE(eventually([&] { return live(f.pg, "nodes").count("node-2") == 1; }));
}

// Pods listed before the first node list must not be predicted against an empty mirror.
TEST(KubeSyncTest, PodsWaitForTheFirstNodeList) {
  FakeKubeApi api;
  Playground pg(no_nodes(), StrategyConfig{});
  api.set_list("nodes", {node_json("n1", "node-1", "10")}, "10");
  api.set_list("pods", {pod_json("p1", "pending-1", "10")}, "10");  // Pending, fits node-1
  api.fail_list_page("nodes", 0, 500, 1);  // the first node list fails, so the pod list is in first
  KubeSync sync(pg, api.url(), 200ms);
  sync.start();
  ASSERT_TRUE(eventually([&] { return api.watches("nodes") == 1 && api.watches("pods") == 1; }));
  const auto preds = pg.predictions();
  ASSERT_EQ(preds.size(), 1u);
  EXPECT_EQ(preds[0].predicted_node, "node-1") << "predicted against an empty mirror";
}

// One object the playground refuses must not make every relist fail: the rest applies and the
// refused one is listed as ignored.
TEST(KubeSyncTest, RelistSkipsAnObjectThePlaygroundRefuses) {
  Fixture f;
  json huge = pod_json("p2", "huge", "10", "node-1");
  json c = huge["spec"]["containers"][0];
  c["resources"]["requests"]["memory"] = "4Pi";  // two of them: more than ksim's resource limit
  huge["spec"]["containers"] = json::array({c, c});
  f.api.set_list("pods", {pod_json("p1", "pod-1", "10", "node-1"), huge}, "10");
  f.start();
  EXPECT_EQ(live(f.pg, "pods"), std::set<std::string>{"default/pod-1"});
  const SyncStatus s = f.sync->status();
  EXPECT_EQ(s.last_error, "");
  EXPECT_EQ(s.reconnects, 0u);
  ASSERT_EQ(s.ignored.size(), 1u);
  EXPECT_NE(s.ignored[0].find("default/huge"), std::string::npos) << s.ignored[0];
}

// QA: a server answering every watch with an empty 200 made sync re-watch ~1000 times a second.
TEST(KubeSyncTest, WatchEndingAtOnceBacksOff) {
  FakeKubeApi api;
  api.set_list("nodes", {node_json("n1", "node-1", "10")}, "10");
  api.set_list("pods", {}, "10");
  api.end_watches_at_once("nodes");
  Playground pg{no_nodes(), StrategyConfig{}};
  KubeSync sync(pg, api.url(), 100ms);
  sync.start();
  ASSERT_TRUE(eventually([&] { return api.watches("nodes") >= 2; }));
  std::this_thread::sleep_for(500ms);  // the measurement window: 100 + 200 ms of backoff fit
  EXPECT_LE(api.watches("nodes"), 5u);
  EXPECT_EQ(api.lists("nodes"), 1u);
}

// QA: a watch line with no newline grew memory to 1.77 GB. It must end the stream with an error
// and watch again from the last version.
TEST(KubeSyncTest, OverlongWatchLineIsAnError) {
  Fixture f;
  f.start();
  const std::string chunk(1 << 20, 'x');
  for (int i = 0; i < 17; ++i) f.api.push("nodes", chunk);  // 17 MiB, no newline
  ASSERT_TRUE(eventually([&] { return f.api.watches("nodes") == 2; }, 10s));
  EXPECT_NE(f.sync->status().last_error.find("longer than"), std::string::npos) << f.sync->status().last_error;
  EXPECT_EQ(f.api.last_watch("nodes"), "/api/v1/nodes?watch=true&resourceVersion=10&allowWatchBookmarks=true&timeoutSeconds=50");
  EXPECT_EQ(f.api.lists("nodes"), 1u);
}

// QA: a frozen kubectl proxy kept the sync "watching" with no error for 70 s and more.
TEST(KubeSyncTest, SilentWatchTimesOut) {
  FakeKubeApi api;
  api.set_list("nodes", {node_json("n1", "node-1", "10")}, "10");
  api.set_list("pods", {}, "10");
  Playground pg{no_nodes(), StrategyConfig{}};
  KubeSync sync(pg, api.url(), 5ms, 300ms);
  sync.start();
  ASSERT_TRUE(eventually([&] { return api.watches("nodes") >= 2; }));
  EXPECT_GE(sync.status().reconnects, 1u);
  EXPECT_EQ(api.lists("nodes"), 1u) << "watches again from the last version";
}
