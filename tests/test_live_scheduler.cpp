#include "ksim/live_scheduler.hpp"

#include "fake_kube_api.hpp"
#include "ksim/kube_sync.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace ksim;
using ksim::test::FakeKubeApi;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

template <class F>
bool eventually(F f, std::chrono::milliseconds timeout = 5s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (f()) return true;
    std::this_thread::sleep_for(1ms);
  }
  return f();
}

KubeNode node(const std::string& name, std::int64_t cpu_m = 1000) {
  KubeNode n;
  n.uid = "uid-" + name;
  n.spec.name = name;
  n.spec.allocatable = {cpu_m, 1024};
  return n;
}

KubePod pod(const std::string& name, std::int64_t cpu_m = 1000) {
  KubePod p;
  p.uid = "uid-" + name;
  p.name = name;
  p.ns = "default";
  p.phase = "Pending";
  p.scheduler_name = "cpp-scheduler";
  p.pod.requests = {cpu_m, 1};
  return p;
}

KubePod on(KubePod p, const std::string& node_name) {
  p.phase = "Running";
  p.node_name = node_name;
  return p;
}

// Stands in for the API server's side of binding: records requests, and can refuse or stall them.
struct FakeBinder {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<BindRequest> requests;
  int refusals = 0;
  bool stalled = false;

  BindResult operator()(const BindRequest& r) {
    std::unique_lock lock(mu);
    requests.push_back(r);
    cv.wait(lock, [&] { return !stalled; });
    if (refusals > 0) {
      --refusals;
      return {false, "refused"};
    }
    return {true, ""};
  }
  void stall(bool on) {
    {
      std::lock_guard lock(mu);
      stalled = on;
    }
    cv.notify_all();
  }
  // "pod>node" in the order the requests arrived.
  std::vector<std::string> seen() {
    std::lock_guard lock(mu);
    std::vector<std::string> out;
    for (const BindRequest& r : requests) out.push_back(r.pod + ">" + r.node);
    return out;
  }
};

using Strings = std::vector<std::string>;

class LiveSchedulerTest : public ::testing::Test {
 protected:
  static LiveSchedulerOptions options() {
    LiveSchedulerOptions o;
    o.strategy.backoff = {5, 20};
    o.bind_workers = 2;
    return o;
  }
  ~LiveSchedulerTest() override {
    binder.stall(false);
    sched.stop();
    EXPECT_EQ(sched.check_invariants(), std::nullopt);
  }
  bool metric(const std::string& line) { return sched.metrics_text().find(line + "\n") != std::string::npos; }
  bool sees(const Strings& expected) {
    return eventually([&] { return binder.seen() == expected; });
  }

  FakeBinder binder;
  std::ostringstream logged;  // read only after stop()
  JsonLog log{logged};
  LiveScheduler sched{options(), [this](const BindRequest& r) { return binder(r); }, log};
};

}  // namespace

// A renamed metric would otherwise leave an empty panel that nobody notices.
TEST_F(LiveSchedulerTest, ExportsEveryMetricTheGrafanaDashboardShows) {
  std::ifstream file(std::string(KSIM_SOURCE_DIR) + "/monitoring/grafana/ksim.json");
  const json dashboard = json::parse(file);
  const std::string metrics = sched.metrics_text();
  const std::regex name("ksim_[a-z_]+");
  int seen = 0;
  for (const json& panel : dashboard.at("panels")) {
    for (const json& target : panel.at("targets")) {
      const std::string expr = target.at("expr");
      for (std::sregex_iterator it(expr.begin(), expr.end(), name), end; it != end; ++it, ++seen) {
        const std::string line = "\n" + it->str();
        EXPECT_TRUE(metrics.find(line + "{") != std::string::npos || metrics.find(line + " ") != std::string::npos) << it->str() << " in " << expr;
      }
    }
  }
  EXPECT_GT(seen, 10);
}

TEST_F(LiveSchedulerTest, BindsAPendingPodToANodeWithRoom) {
  sched.live_replace_nodes({node("small", 500), node("big", 2000)});
  sched.live_replace_pods({pod("a")});
  sched.start();
  ASSERT_TRUE(sees({"a>big"}));
  EXPECT_EQ(binder.requests[0].uid, "uid-a");
  EXPECT_EQ(binder.requests[0].ns, "default");
  EXPECT_TRUE(eventually([&] { return metric("ksim_bind_requests_total{result=\"ok\"} 1"); }));
  EXPECT_TRUE(metric("ksim_schedule_attempts_total{result=\"scheduled\"} 1"));
  EXPECT_TRUE(metric("ksim_scheduling_duration_seconds_count 1"));
  EXPECT_TRUE(metric("ksim_bind_duration_seconds_count 1"));
}

TEST_F(LiveSchedulerTest, HigherPriorityGoesFirst) {
  KubePod low = pod("low"), high = pod("high");
  high.pod.priority = 10;
  sched.live_replace_nodes({node("n")});  // room for one
  sched.live_replace_pods({low, high});
  sched.start();
  EXPECT_TRUE(sees({"high>n"}));
  EXPECT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unschedulable\"} 1"); }));
}

TEST_F(LiveSchedulerTest, LeavesOtherPodsAlone) {
  KubePod other = pod("other"), deleting = pod("deleting"), volume = pod("volume");
  other.scheduler_name = "default-scheduler";
  deleting.deleting = true;
  volume.unsupported = {"volume claims"};
  sched.live_replace_nodes({node("n", 8000)});
  sched.live_replace_pods({other, deleting, volume, pod("mine")});
  sched.start();
  ASSERT_TRUE(sees({"mine>n"}));
  EXPECT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unsupported\"} 1"); }));
  volume.unsupported.clear();  // e.g. its scheduling gate was removed
  sched.live_upsert_pod(volume);
  EXPECT_TRUE(sees({"mine>n", "volume>n"}));
  EXPECT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unsupported\"} 0"); }));
  sched.stop();
  EXPECT_NE(logged.str().find("left pending"), std::string::npos);
}

TEST_F(LiveSchedulerTest, NeverPreempts) {
  KubePod vip = pod("vip");
  vip.pod.priority = 1000;
  sched.live_replace_nodes({node("n")});
  sched.live_replace_pods({on(pod("low"), "n"), vip});
  sched.start();
  EXPECT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unschedulable\"} 1"); }));
  EXPECT_EQ(binder.seen(), Strings{});
}

// The next decision must see the first pod's room as taken before the API server has answered.
TEST_F(LiveSchedulerTest, AnUnansweredBindingAlreadyHoldsItsRoom) {
  binder.stall(true);
  sched.live_replace_nodes({node("n1"), node("n2")});
  sched.live_replace_pods({pod("a"), pod("b"), pod("c")});
  sched.start();
  ASSERT_TRUE(eventually([&] { return binder.seen().size() == 2; }));
  const Strings seen = binder.seen();
  EXPECT_EQ(std::set<std::string>(seen.begin(), seen.end()), (std::set<std::string>{"a>n1", "b>n2"}));
  EXPECT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unschedulable\"} 1"); }));  // c
}

TEST_F(LiveSchedulerTest, ARefusedBindingGivesTheRoomBackAndIsRetried) {
  binder.refusals = 2;
  sched.live_replace_nodes({node("n")});
  sched.live_replace_pods({pod("a")});
  sched.start();
  EXPECT_TRUE(sees({"a>n", "a>n", "a>n"}));
  EXPECT_TRUE(eventually([&] { return metric("ksim_bind_requests_total{result=\"ok\"} 1"); }));
  EXPECT_TRUE(metric("ksim_bind_requests_total{result=\"error\"} 2"));
}

TEST_F(LiveSchedulerTest, FreedRoomWakesWaitingPods) {
  sched.live_replace_nodes({node("n")});
  sched.live_replace_pods({on(pod("running"), "n"), pod("a")});
  sched.start();
  ASSERT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unschedulable\"} 1"); }));
  sched.live_delete_pod("uid-running");
  EXPECT_TRUE(sees({"a>n"}));
}

TEST_F(LiveSchedulerTest, ANewNodeWakesWaitingPods) {
  sched.live_replace_nodes({});
  sched.live_replace_pods({pod("a")});
  sched.start();
  ASSERT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unschedulable\"} 1"); }));
  sched.live_upsert_node(node("n"));
  EXPECT_TRUE(sees({"a>n"}));
  EXPECT_TRUE(eventually([&] { return metric("ksim_nodes 1"); }));
}

// Pods can be reported before their node: once it appears they must count against it.
TEST_F(LiveSchedulerTest, PodsOnAnUnknownNodeCountWhenItArrives) {
  sched.live_replace_nodes({});
  sched.live_replace_pods({on(pod("running", 700), "n"), pod("a", 600)});
  sched.start();
  sched.live_upsert_node(node("n"));
  ASSERT_TRUE(eventually([&] { return metric("ksim_nodes 1"); }));
  sched.live_upsert_node(node("m"));
  EXPECT_TRUE(sees({"a>m"}));
}

// A list or event from before our binding still shows the pod without a node.
TEST_F(LiveSchedulerTest, AStaleViewDoesNotUndoABinding) {
  sched.live_replace_nodes({node("n")});
  sched.live_replace_pods({pod("a")});
  sched.start();
  ASSERT_TRUE(sees({"a>n"}));
  ASSERT_TRUE(eventually([&] { return metric("ksim_bind_requests_total{result=\"ok\"} 1"); }));
  KubePod relabelled = pod("a");
  relabelled.pod.labels["touched"] = "yes";
  sched.live_replace_pods({relabelled, pod("b")});
  EXPECT_TRUE(eventually([&] { return metric("ksim_pending_pods{queue=\"unschedulable\"} 1"); }));  // b: n is taken
  EXPECT_EQ(binder.seen(), (Strings{"a>n"}));
}

// Someone else placed the pod while our request was in flight: the API server's answer wins.
TEST_F(LiveSchedulerTest, AConfirmedNodeBeatsAnAssumedOne) {
  binder.stall(true);
  binder.refusals = 1;
  sched.live_replace_nodes({node("n1"), node("n2")});
  sched.live_replace_pods({pod("a")});
  sched.start();
  ASSERT_TRUE(sees({"a>n1"}));
  sched.live_upsert_pod(on(pod("a"), "n2"));
  sched.live_upsert_pod(pod("b"));  // n1 is free again, n2 is not
  binder.stall(false);
  EXPECT_TRUE(sees({"a>n1", "b>n1"}));
}

TEST_F(LiveSchedulerTest, LosingANodeKeepsItsPodsOffTheQueue) {
  sched.live_replace_nodes({node("n")});
  sched.live_replace_pods({pod("a")});
  sched.start();
  ASSERT_TRUE(sees({"a>n"}));
  sched.live_delete_node("uid-n");
  sched.live_upsert_node(node("m"));
  sched.live_upsert_pod(pod("b"));
  EXPECT_TRUE(sees({"a>n", "b>m"}));  // a is bound to n until Kubernetes deletes it
}

TEST_F(LiveSchedulerTest, StopFinishesQueuedBindings) {
  binder.stall(true);
  sched.live_replace_nodes({node("n", 8000)});
  sched.live_replace_pods({pod("a"), pod("b"), pod("c"), pod("d")});
  sched.start();
  // Two in flight, two queued. The depth alone also reads 2 before any worker has taken one.
  ASSERT_TRUE(eventually([&] { return binder.seen().size() == 2 && metric("ksim_bind_queue_depth 2"); }));
  std::thread later([&] {
    std::this_thread::sleep_for(20ms);
    binder.stall(false);
  });
  EXPECT_EQ(sched.stop(5s), 0u);
  later.join();
  EXPECT_EQ(binder.seen().size(), 4u);
  EXPECT_TRUE(metric("ksim_bind_requests_total{result=\"ok\"} 4"));
}

TEST_F(LiveSchedulerTest, StopDropsWhatDoesNotFitTheDrainLimit) {
  binder.stall(true);
  sched.live_replace_nodes({node("n", 8000)});
  sched.live_replace_pods({pod("a"), pod("b"), pod("c"), pod("d")});
  sched.start();
  // Two in flight, two queued. The depth alone also reads 2 before any worker has taken one.
  ASSERT_TRUE(eventually([&] { return binder.seen().size() == 2 && metric("ksim_bind_queue_depth 2"); }));
  std::thread later([&] {
    std::this_thread::sleep_for(100ms);
    binder.stall(false);
  });
  EXPECT_EQ(sched.stop(10ms), 2u);
  later.join();
  EXPECT_EQ(binder.seen().size(), 2u);
  EXPECT_TRUE(metric("ksim_bind_requests_total{result=\"dropped\"} 2"));
}

// Two threads feed random churn while decisions run on a parallel scorer and some bindings are
// refused. No node may ever be promised more than it has. Meant for ThreadSanitizer too.
TEST(LiveSchedulerStress, ChurnNeverOvercommitsANode) {
  constexpr int kNodes = 80, kPods = 400;  // enough nodes for the parallel path
  std::ostringstream logged;
  JsonLog log(logged);
  LiveSchedulerOptions options;
  options.strategy.backoff = {1, 4};
  options.strategy.threads = 4;
  std::mutex mu;
  std::map<std::string, std::string> bound;  // pod uid -> node, as the API server would hold it
  std::atomic<int> calls{0};
  std::optional<LiveScheduler> sched;
  sched.emplace(
      options,
      [&](const BindRequest& r) -> BindResult {
        if (++calls % 7 == 0) return {false, "refused"};
        {
          std::lock_guard lock(mu);
          EXPECT_TRUE(bound.emplace(r.uid, r.node).second) << r.pod << " bound twice";
        }
        const int index = std::stoi(r.pod);
        sched->live_upsert_pod(on(pod(r.pod, 100 + 100 * (index % 3)), r.node));  // the watch confirms
        return {true, ""};
      },
      log);
  std::vector<KubeNode> nodes;
  for (int i = 0; i < kNodes; ++i) nodes.push_back(node("n" + std::to_string(i)));
  sched->live_replace_nodes(nodes);
  sched->start();
  {
    std::jthread pods([&] {
      for (int i = 0; i < kPods; ++i) sched->live_upsert_pod(pod(std::to_string(i), 100 + 100 * (i % 3)));
    });
    std::jthread heartbeats([&] {
      std::mt19937 rng(1);
      for (int i = 0; i < 200; ++i) {
        KubeNode n = nodes[rng() % kNodes];
        n.spec.labels["beat"] = std::to_string(i);
        sched->live_upsert_node(n);
      }
    });
  }
  // 400 pods of 200m on average fill 80 of 80 cores: all fit only if nothing leaks.
  EXPECT_TRUE(eventually([&] {
    std::lock_guard lock(mu);
    return bound.size() >= kPods * 9 / 10;
  }, 20s));
  sched->stop();
  EXPECT_EQ(sched->check_invariants(), std::nullopt);
  std::map<std::string, int> used;
  for (const auto& [uid, node_name] : bound) used[node_name] += 100 + 100 * (std::stoi(uid.substr(4)) % 3);
  for (const auto& [name, cpu] : used) EXPECT_LE(cpu, 1000) << name;
}

// ---- through real HTTP: list, watch and binding against the fake API server ----

namespace {

json node_json(const std::string& name) {
  return {{"kind", "Node"},
          {"metadata", {{"uid", "uid-" + name}, {"name", name}, {"resourceVersion", "1"}}},
          {"status", {{"allocatable", {{"cpu", "4"}, {"memory", "8Gi"}, {"pods", "110"}}}}}};
}

json pod_json(const std::string& name, const std::string& scheduler) {
  return {{"kind", "Pod"},
          {"metadata", {{"uid", "uid-" + name}, {"name", name}, {"namespace", "demo"}, {"resourceVersion", "1"}}},
          {"spec",
           {{"schedulerName", scheduler},
            {"containers", json::array({{{"name", "c"}, {"resources", {{"requests", {{"cpu", "1"}}}}}}})}}},
          {"status", {{"phase", "Pending"}}}};
}

}  // namespace

TEST(LiveSchedulerHttp, BindsThroughTheApiAndWritesNothingElse) {
  FakeKubeApi api;
  api.set_list("nodes", {node_json("n1")}, "10");
  api.set_list("pods", {pod_json("mine", "cpp-scheduler"), pod_json("theirs", "default-scheduler")}, "10");
  api.fail_bindings(500, 1);
  std::ostringstream logged;
  JsonLog log(logged);
  KubeBinder binder(api.url());
  LiveSchedulerOptions options;
  options.strategy.backoff = {5, 20};
  LiveScheduler sched(options, [&](const BindRequest& r) { return binder.bind(r); }, log);
  KubeSync sync(sched, api.url(), 5ms);
  sched.start();
  sync.start();
  EXPECT_TRUE(eventually([&] { return sched.metrics_text().find("ksim_bind_requests_total{result=\"ok\"} 1\n") != std::string::npos; }));
  sched.stop();
  sync.stop();

  const auto bindings = api.bindings();
  ASSERT_EQ(bindings.size(), 2u);  // the refused one, then its retry
  for (const auto& b : bindings) {
    EXPECT_EQ(b.ns, "demo");
    EXPECT_EQ(b.pod, "mine");
    EXPECT_EQ(b.body, (json{{"apiVersion", "v1"},
                            {"kind", "Binding"},
                            {"metadata", {{"name", "mine"}, {"uid", "uid-mine"}}},
                            {"target", {{"apiVersion", "v1"}, {"kind", "Node"}, {"name", "n1"}}}}));
  }
  EXPECT_NE(logged.str().find("HTTP 500: refused by the test"), std::string::npos) << logged.str();
  for (const auto& r : api.log()) {
    EXPECT_TRUE(r.method == "GET" || (r.method == "POST" && r.target.ends_with("/binding"))) << r.method << ' ' << r.target;
  }
}

TEST(LiveSchedulerHttp, AnUnreachableApiIsAFailedBinding) {
  std::string url;
  {
    FakeKubeApi gone;
    url = gone.url();
  }
  KubeBinder binder(url);
  const BindResult r = binder.bind({"ns", "pod", "uid", "node"});
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(r.error.empty());
}
