#include "ksim/server.hpp"

#include "fake_kube_api.hpp"

#include <httplib.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using ksim::ServeOptions;
using ksim::Server;
using ksim::test::FakeKubeApi;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

const std::filesystem::path kSrc = KSIM_SOURCE_DIR;

ServeOptions options() {
  ServeOptions o;
  o.port = 0;
  o.web_dir = kSrc / "web";
  o.cluster = kSrc / "examples" / "cluster.json";
  o.strategy = kSrc / "examples" / "strategy-default.json";
  return o;
}

std::string slurp(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream s;
  s << in.rdbuf();
  return s.str();
}

// A server on an ephemeral port, running on its own thread, and a client for it.
struct Running {
  Server server;
  std::thread thread;
  httplib::Client cli;

  explicit Running(ServeOptions o = options())
      : server(std::move(o)), thread([this] { server.run(); }), cli("127.0.0.1", server.bound_port()) {
    cli.set_read_timeout(60s);
    cli.set_write_timeout(60s);
  }
  ~Running() {
    server.stop();
    thread.join();
  }

  json get(const std::string& path, int expect = 200) {
    auto r = cli.Get(path);
    return check(r, expect);
  }
  json post(const std::string& path, const json& body, int expect = 200) {
    auto r = cli.Post(path, body.dump(), "application/json");
    return check(r, expect);
  }
  json post_raw(const std::string& path, const std::string& body, int expect) {
    auto r = cli.Post(path, body, "application/json");
    return check(r, expect);
  }
  json put(const std::string& path, const std::string& body, int expect = 200) {
    auto r = cli.Put(path, body, "application/json");
    return check(r, expect);
  }
  json del(const std::string& path, int expect = 200) {
    auto r = cli.Delete(path, httplib::Headers{{"Content-Type", "application/json"}});
    return check(r, expect);
  }

  static json check(const httplib::Result& r, int expect) {
    if (!r) {
      ADD_FAILURE() << "no response: " << httplib::to_string(r.error());
      return nullptr;
    }
    EXPECT_EQ(r->status, expect) << r->body;
    if (r->body.empty()) return nullptr;
    EXPECT_EQ(r->get_header_value("Content-Type"), "application/json") << r->body;
    json j = json::parse(r->body, nullptr, false);
    EXPECT_FALSE(j.is_discarded()) << r->body;
    if (expect >= 400) {
      EXPECT_TRUE(j.contains("error") && j["error"].is_string() && !j["error"].get<std::string>().empty()) << r->body;
    }
    return j;
  }
};

template <class F>
bool eventually(F f, std::chrono::milliseconds timeout = 5s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < end) {
    if (f()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return f();
}

const json* find_named(const json& list, const std::string& name) {
  for (const json& o : list) {
    if (o["name"] == name) return &o;
  }
  return nullptr;
}

json kube_node(const std::string& uid, const std::string& name) {
  return {{"kind", "Node"},
          {"metadata", {{"uid", uid}, {"name", name}, {"resourceVersion", "1"}}},
          {"status", {{"allocatable", {{"cpu", "4"}, {"memory", "8Gi"}}}}}};
}

json kube_pod(const std::string& uid, const std::string& name, const std::string& node) {
  return {{"kind", "Pod"},
          {"metadata", {{"uid", uid}, {"name", name}, {"namespace", "default"}, {"resourceVersion", "1"}}},
          {"spec",
           {{"nodeName", node},
            {"containers", json::array({{{"name", "c"}, {"resources", {{"requests", {{"cpu", "100m"}, {"memory", "64Mi"}}}}}}})}}},
          {"status", {{"phase", "Running"}}}};
}

}  // namespace

TEST(ServerTest, StateAndSince304) {
  Running s;
  const json st = s.get("/api/state");
  ASSERT_TRUE(st.is_object());
  EXPECT_EQ(st["nodes"].size(), 25u);  // examples/cluster.json: 20 small + 5 large
  EXPECT_TRUE(st["pods"].is_array());
  EXPECT_EQ(st["strategy"]["name"], "kube-default");
  EXPECT_EQ(st["sync"]["state"], "disconnected");
  EXPECT_TRUE(st["disagreements"].is_array());
  EXPECT_EQ(st["agreement"]["decided"], 0);
  const auto v = st["version"].get<std::uint64_t>();

  auto r = s.cli.Get("/api/state?since=" + std::to_string(v));
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 304);
  EXPECT_TRUE(r->body.empty());

  s.post("/api/pods", {{"name", "p"}, {"cpu_m", 100}, {"mem_mib", 64}});
  const json after = s.get("/api/state?since=" + std::to_string(v));
  EXPECT_GT(after["version"].get<std::uint64_t>(), v);
  EXPECT_EQ(after["pods"].size(), 1u);

  s.get("/api/state?since=abc", 400);
  s.get("/api/state?since=-1", 400);
}

TEST(ServerTest, AddScheduleExplainHistory) {
  Running s;
  const json big = s.post("/api/nodes", {{"name", "n-big"},
                                         {"cpu_m", 64000},
                                         {"mem_mib", 262144},
                                         {"labels", {{"disk", "ssd"}}},
                                         {"taints", json::array()},
                                         {"hourly_cost_cents", nullptr}});
  ASSERT_TRUE(big["id"].is_number_integer());
  s.post("/api/nodes", {{"type", "small"}});
  const json pod = s.post("/api/pods", {{"name", "web"},
                                        {"cpu_m", 500},
                                        {"mem_mib", 512},
                                        {"priority", 10},
                                        {"labels", {{"app", "web"}}},
                                        {"node_selector", {{"disk", "ssd"}}},
                                        {"tolerations", json::array({{{"key", "k"}, {"value", "v"}}})},
                                        {"anti_affinity", {{"key", "app"}, {"value", "web"}, {"topology", "hostname"}}}});
  const std::string id = std::to_string(pod["id"].get<std::uint32_t>());

  const json ex = s.post("/api/pods/" + id + "/explain", json::object());
  EXPECT_EQ(ex["strategy"], "kube-default");
  EXPECT_EQ(ex["chosen"], big["id"]);
  EXPECT_EQ(ex["chosen_name"], "n-big");
  ASSERT_EQ(ex["nodes"].size(), 27u);
  for (const json& n : ex["nodes"]) {
    EXPECT_EQ(n["filters"].size(), 5u);
    EXPECT_TRUE(n["name"].is_string());
    EXPECT_TRUE(n.contains("feasible") && n.contains("scored") && n.contains("total") && n.contains("placement_note"));
  }
  const json chosen_row = ex["nodes"][big["id"].get<std::size_t>()];
  EXPECT_TRUE(chosen_row["feasible"].get<bool>());
  EXPECT_FALSE(chosen_row["scores"].empty());
  EXPECT_FALSE(ex["nodes"][0]["feasible"].get<bool>());  // small-0 lacks disk=ssd
  EXPECT_TRUE(ex["preemption"].is_null());
  EXPECT_EQ(s.get("/api/state")["pods"][0]["state"], "pending");  // explain does not bind

  const json sched = s.post("/api/pods/" + id + "/schedule", json::object());
  EXPECT_EQ(sched["chosen_name"], "n-big");
  const json st = s.get("/api/state");
  EXPECT_EQ(st["pods"][0]["state"], "running");
  EXPECT_EQ(st["pods"][0]["node"], "n-big");

  const json hist = s.get("/api/pods/" + id + "/history");
  ASSERT_EQ(hist.size(), 1u);
  EXPECT_GT(hist[0]["wall_ms"].get<std::int64_t>(), 0);
  EXPECT_EQ(hist[0]["strategy"], "kube-default");
  EXPECT_EQ(hist[0]["explanation"]["chosen_name"], "n-big");

  s.post("/api/pods/" + id + "/explain", json::object(), 400);  // already running

  // A pod nothing can hold: failure is reported, chosen is null.
  const json huge = s.post("/api/pods", {{"name", "huge"}, {"cpu_m", 1000000}, {"mem_mib", 1}});
  const json fail = s.post("/api/pods/" + std::to_string(huge["id"].get<std::uint32_t>()) + "/schedule", json::object());
  EXPECT_TRUE(fail["chosen"].is_null());
  EXPECT_FALSE(fail["failure"].get<std::string>().empty());

  s.put("/api/nodes/n-big/price", R"({"hourly_cost_cents": 123})");
  EXPECT_EQ((*find_named(s.get("/api/state")["nodes"], "n-big"))["hourly_cost_cents"], 123);
  s.put("/api/nodes/n-big/price", R"({"hourly_cost_cents": null})");
  EXPECT_TRUE((*find_named(s.get("/api/state")["nodes"], "n-big"))["hourly_cost_cents"].is_null());

  s.del("/api/pods/" + id);
  s.del("/api/nodes/n-big");
  EXPECT_EQ(find_named(s.get("/api/state")["nodes"], "n-big"), nullptr);
}

TEST(ServerTest, StrategySnapshotResetImport) {
  Running s;
  s.put("/api/strategy", slurp(kSrc / "examples" / "strategy-firstfit.json"));
  EXPECT_EQ(s.get("/api/state")["strategy"]["name"], "first-fit");

  s.post("/api/pods", {{"name", "a"}, {"cpu_m", 100}, {"mem_mib", 64}});
  const json snap = s.get("/api/snapshot");
  EXPECT_EQ(snap["format_version"], 1);
  EXPECT_EQ(snap["pods"].size(), 1u);

  s.post("/api/reset", json::object());
  json st = s.get("/api/state");
  EXPECT_TRUE(st["nodes"].empty());
  EXPECT_TRUE(st["pods"].empty());

  s.post("/api/snapshot", snap);
  st = s.get("/api/state");
  EXPECT_EQ(st["nodes"].size(), 25u);
  EXPECT_EQ(st["pods"].size(), 1u);

  s.post("/api/reset", json::object());
  s.post_raw("/api/import/kubectl", slurp(kSrc / "tests" / "data" / "kube" / "list.json"), 200);
  EXPECT_FALSE(s.get("/api/state")["nodes"].empty());
}

TEST(ServerTest, BadJson400AndOversized413) {
  Running s;
  s.post_raw("/api/pods", "{not json", 400);
  s.post_raw("/api/pods", "", 400);
  s.post_raw("/api/pods", "[]", 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", "lots"}, {"mem_mib", 1}}, 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", -1}, {"mem_mib", 1}}, 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", 1.5}, {"mem_mib", 1}}, 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", 1}, {"mem_mib", 1}, {"priority", 1LL << 40}}, 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", 1}, {"mem_mib", 1}, {"labels", {{"a", 1}}}}, 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", 1}, {"mem_mib", 1}, {"tolerations", json::array({{{"key", "a"}}})}}, 400);
  s.post("/api/pods", {{"name", "x"}, {"cpu_m", 1}, {"mem_mib", 1}, {"anti_affinity", {{"key", "a"}, {"value", "b"}, {"topology", "rack"}}}}, 400);
  s.post("/api/pods", {{"cpu_m", 1}, {"mem_mib", 1}}, 400);  // no name
  s.post("/api/nodes", {{"type", 5}}, 400);
  s.post("/api/nodes", {{"type", "no-such-type"}}, 400);
  s.post("/api/nodes", {{"name", ""}, {"cpu_m", 1}, {"mem_mib", 1}}, 400);
  s.post("/api/nodes", {{"name", "n"}, {"cpu_m", 1}, {"mem_mib", 1}, {"hourly_cost_cents", "cheap"}}, 400);
  s.post("/api/nodes", {{"name", "small-0"}, {"cpu_m", 1}, {"mem_mib", 1}}, 400);  // name taken
  s.put("/api/nodes/small-0/price", R"({"hourly_cost_cents": -5})", 400);
  s.put("/api/nodes/small-0/price", R"({})", 400);
  s.put("/api/strategy", R"({"placement": "nope"})", 400);
  s.put("/api/strategy", "nope", 400);
  s.post_raw("/api/snapshot", R"({"format_version": 99})", 400);
  s.post_raw("/api/import/kubectl", R"({"kind":"List","items":"x"})", 400);
  s.post("/api/sync/start", {{"proxy_url", 5}}, 400);
  s.post("/api/sync/start", {{"proxy_url", "https://example.com"}}, 400);
  s.post("/api/sync/start", json::object(), 400);  // no --kube-proxy either
  s.post("/api/simulate", {{"trace", "sample"}, {"strategies", json::array()}}, 400);
  s.post("/api/simulate", {{"trace", "generate"}, {"generate_pods", 0}, {"strategies", json::array({"strategy-default"})}}, 400);
  s.post("/api/simulate", {{"trace", "generate"}, {"generate_pods", 100001}, {"strategies", json::array({"strategy-default"})}}, 400);
  s.post("/api/simulate", {{"trace", "sample"}, {"strategies", json::array({"../CMakeLists"})}}, 400);
  s.post("/api/simulate", {{"trace", "sample"}, {"strategies", json::array({"no-such-strategy"})}}, 400);
  s.post("/api/simulate", {{"trace", "sample"}, {"strategies", json::array({123})}}, 400);
  s.post("/api/simulate", {{"trace", "sample"}, {"strategies", json::array({json{{"placement", "nope"}}})}}, 400);
  s.post("/api/simulate", {{"trace", "sample"}, {"use_playground_nodes", "yes"}, {"strategies", json::array({"strategy-default"})}}, 400);
  s.post("/api/simulate", {{"trace", 1}, {"strategies", json::array({"strategy-default"})}}, 400);

  // Nesting deep enough to overflow the stack of a recursive copy or dump is refused up front.
  const std::string deep = std::string(200000, '[') + std::string(200000, ']');
  s.post_raw("/api/simulate", R"({"trace":"sample","strategies":[{"x":)" + deep + "}]}", 400);
  s.post_raw("/api/snapshot", R"({"format_version":1,"strategy":{"x":)" + deep + R"(},"nodes":[],"pods":[]})", 400);
  s.put("/api/strategy", R"({"x":)" + deep + "}", 400);
  s.post_raw("/api/import/kubectl", R"({"kind":"List","items":)" + deep + "}", 400);
  s.post_raw("/api/pods", R"({"name":"x","cpu_m":1,"mem_mib":1,"labels":)" + std::string(65, '[') + std::string(65, ']') + "}", 400);
  // Brackets inside strings are not nesting.
  s.post("/api/pods", {{"name", std::string(1000, '[') + "\\\"" + std::string(1000, '{')}, {"cpu_m", 1}, {"mem_mib", 1}});

  // Pod ids are digits only and in range.
  s.post("/api/pods/abc/schedule", json::object(), 400);
  s.post("/api/pods/-1/explain", json::object(), 400);
  s.post("/api/pods/1e3/explain", json::object(), 400);
  s.post("/api/pods/99999999999/explain", json::object(), 400);
  s.del("/api/pods/+1", 400);

  // 60 MB: refused with 413, and the server keeps serving.
  const std::string huge(60u * 1024 * 1024, ' ');
  auto r = s.cli.Post("/api/import/kubectl", huge, "application/json");
  ASSERT_TRUE(r) << httplib::to_string(r.error());
  EXPECT_EQ(r->status, 413);
  const json err = json::parse(r->body, nullptr, false);
  ASSERT_FALSE(err.is_discarded()) << r->body;
  EXPECT_TRUE(err["error"].is_string());
  s.get("/api/state");
}

TEST(ServerTest, ForeignHostOriginAndContentTypeRejected) {
  Running s;
  const std::string port = std::to_string(s.server.bound_port());
  auto status = [](const httplib::Result& r) { return r ? r->status : -1; };
  auto forbidden = [](const httplib::Result& r) {
    ASSERT_TRUE(r);
    EXPECT_EQ(r->status, 403) << r->body;
    const json j = json::parse(r->body, nullptr, false);
    EXPECT_TRUE(!j.is_discarded() && j.contains("error") && j["error"].is_string()) << r->body;
  };

  // DNS rebinding: a foreign Host is refused, for the API and the static files alike.
  forbidden(s.cli.Get("/api/state", httplib::Headers{{"Host", "evil.example:" + port}}));
  forbidden(s.cli.Get("/", httplib::Headers{{"Host", "evil.example:" + port}}));
  forbidden(s.cli.Get("/api/state", httplib::Headers{{"Host", "127.0.0.1:1"}}));  // wrong port
  forbidden(s.cli.Get("/api/state", httplib::Headers{{"Host", "localhost.evil.example:" + port}}));
  EXPECT_EQ(status(s.cli.Get("/api/state", httplib::Headers{{"Host", "localhost:" + port}})), 200);
  EXPECT_EQ(status(s.cli.Get("/api/state", httplib::Headers{{"Host", "LocalHost:" + port}})), 200);
  EXPECT_EQ(status(s.cli.Get("/api/state", httplib::Headers{{"Host", "[::1]:" + port}})), 200);
  EXPECT_EQ(status(s.cli.Get("/api/state")), 200);  // 127.0.0.1:port

  // CSRF: writes must be JSON (a cross-site page cannot send that without a preflight)...
  forbidden(s.cli.Post("/api/reset", "{}", "text/plain"));
  forbidden(s.cli.Post("/api/reset", "a=b", "application/x-www-form-urlencoded"));
  forbidden(s.cli.Post("/api/reset", httplib::Headers{}, "", ""));
  forbidden(s.cli.Delete("/api/pods/0"));
  forbidden(s.cli.Put("/api/strategy", "{}", "text/plain"));
  EXPECT_EQ(status(s.cli.Post("/api/reset", "{}", "Application/JSON; charset=utf-8")), 200);
  // ...and come from our own origin when they say where they come from.
  forbidden(s.cli.Post("/api/reset", httplib::Headers{{"Origin", "http://evil.example"}}, "{}", "application/json"));
  forbidden(s.cli.Post("/api/reset", httplib::Headers{{"Origin", "null"}}, "{}", "application/json"));
  forbidden(s.cli.Post("/api/reset", httplib::Headers{{"Origin", "http://localhost:1"}}, "{}", "application/json"));
  EXPECT_EQ(status(s.cli.Post("/api/reset", httplib::Headers{{"Origin", "http://localhost:" + port}}, "{}", "application/json")), 200);
  EXPECT_EQ(status(s.cli.Post("/api/reset", httplib::Headers{{"Origin", "http://127.0.0.1:" + port}}, "{}", "application/json")), 200);
}

TEST(ServerTest, UnknownIds404) {
  Running s;
  s.post("/api/pods/12345/schedule", json::object(), 404);
  s.post("/api/pods/12345/explain", json::object(), 404);
  s.get("/api/pods/12345/history", 404);
  s.del("/api/pods/12345", 404);
  s.del("/api/nodes/ghost", 404);
  s.put("/api/nodes/ghost/price", R"({"hourly_cost_cents": 1})", 404);
  s.get("/api/jobs/job-999", 404);
  s.del("/api/jobs/job-999", 404);
  s.get("/api/nope", 404);
  s.post("/api/nope", json::object(), 404);
}

TEST(ServerTest, PathTraversalRejected) {
  Running s;
  auto index = s.cli.Get("/");
  ASSERT_TRUE(index);
  EXPECT_EQ(index->status, 200);
  EXPECT_NE(index->get_header_value("Content-Type").find("text/html"), std::string::npos);
  EXPECT_EQ(index->body, slurp(kSrc / "web" / "index.html"));
  auto direct = s.cli.Get("/index.html");
  ASSERT_TRUE(direct);
  EXPECT_EQ(direct->status, 200);

  for (const char* path : {"/../CMakeLists.txt", "/..%2fCMakeLists.txt", "/%2e%2e/CMakeLists.txt", "/%2e%2e%2fCMakeLists.txt",
                           "/..%5cCMakeLists.txt", "//etc/passwd", "/%2fetc/passwd", "/web/../CMakeLists.txt",
                           "/no-such-file.js"}) {
    auto r = s.cli.Get(path);
    if (!r) continue;  // the client refused to send it: also fine
    EXPECT_TRUE(r->status == 400 || r->status == 403 || r->status == 404) << path << " -> " << r->status;
    EXPECT_EQ(r->body.find("cmake_minimum_required"), std::string::npos) << path;
    EXPECT_EQ(r->body.find("root:"), std::string::npos) << path;
  }
}

TEST(ServerTest, SimulateJobLifecycle) {
  Running s;
  const json strategy = json::parse(slurp(kSrc / "examples" / "strategy-firstfit.json"));
  const json start = s.post("/api/simulate", {{"trace", "generate"},
                                              {"generate_pods", 200},
                                              {"use_playground_nodes", false},
                                              {"strategies", json::array({"strategy-default", strategy})}});
  const std::string id = start["id"].get<std::string>();
  json job;
  ASSERT_TRUE(eventually([&] { job = s.get("/api/jobs/" + id); return job["state"] != "running"; }, 120s));
  ASSERT_EQ(job["state"], "done") << job.dump();
  EXPECT_EQ(job["id"], id);
  EXPECT_DOUBLE_EQ(job["progress"].get<double>(), 1.0);
  EXPECT_TRUE(job["unpriced_nodes"].empty());
  ASSERT_EQ(job["rows"].size(), 2u);
  EXPECT_EQ(job["rows"][0]["strategy"], "kube-default");
  EXPECT_EQ(job["rows"][1]["strategy"], "first-fit");
  for (const json& row : job["rows"]) {
    EXPECT_EQ(row["summary"]["pods_total"], 200);
    EXPECT_TRUE(row["summary"].contains("pods_scheduled") && row["summary"].contains("wall"));
    EXPECT_TRUE(row["cost_usd"].is_number());
    ASSERT_FALSE(row["timeline"].empty());
    EXPECT_TRUE(row["timeline"][0].contains("time_ms") && row["timeline"][0].contains("cpu_util"));
  }
  s.del("/api/jobs/" + id);  // cancelling a finished job is harmless

  // A long job: a second start is refused while it runs, and cancel ends it.
  const std::string slow = s.post("/api/simulate", {{"trace", "alibaba"}, {"strategies", json::array({"strategy-default", "strategy-firstfit"})}})["id"].get<std::string>();
  s.post("/api/simulate", {{"trace", "sample"}, {"strategies", json::array({"strategy-default"})}}, 400);
  s.del("/api/jobs/" + slow);
  ASSERT_TRUE(eventually([&] { job = s.get("/api/jobs/" + slow); return job["state"] != "running"; }, 120s));
  EXPECT_EQ(job["state"], "cancelled");

  // Playground nodes without a price: cost is unknown.
  s.post("/api/nodes", {{"name", "free"}, {"cpu_m", 4000}, {"mem_mib", 16384}});
  const std::string pg_job =
      s.post("/api/simulate", {{"trace", "generate"}, {"generate_pods", 50}, {"use_playground_nodes", true}, {"strategies", json::array({"strategy-default"})}})["id"].get<std::string>();
  ASSERT_TRUE(eventually([&] { job = s.get("/api/jobs/" + pg_job); return job["state"] != "running"; }, 120s));
  ASSERT_EQ(job["state"], "done") << job.dump();
  EXPECT_TRUE(job["rows"][0]["cost_usd"].is_null());
  EXPECT_EQ(job["unpriced_nodes"], json::array({"free"}));
}

TEST(ServerTest, ConcurrentReadsDuringSync) {
  FakeKubeApi api;
  api.set_list("nodes", {kube_node("n0", "live-0")}, "1");
  api.set_list("pods", {}, "1");
  Running s;
  s.post("/api/sync/start", {{"proxy_url", api.url()}});
  s.post("/api/sync/start", {{"proxy_url", api.url()}}, 400);  // already running
  ASSERT_TRUE(eventually([&] { return s.get("/api/state")["sync"]["state"] == "watching"; }));

  std::atomic<bool> done{false};
  std::atomic<int> reads{0}, bad{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&] {
      httplib::Client c("127.0.0.1", s.server.bound_port());
      while (!done) {
        auto r = c.Get("/api/state");
        if (!r || r->status != 200 || json::parse(r->body, nullptr, false).is_discarded()) ++bad;
        ++reads;
      }
    });
  }
  constexpr int kEvents = 100;
  for (int i = 1; i <= kEvents; ++i) {
    api.push_event("nodes", "ADDED", kube_node("n" + std::to_string(i), "live-" + std::to_string(i)));
    api.push_event("pods", "ADDED", kube_pod("p" + std::to_string(i), "pod-" + std::to_string(i), "live-" + std::to_string(i)));
  }
  const bool all = eventually([&] {
    const json st = s.get("/api/state");
    return st["nodes"].size() == 25u + kEvents + 1 && st["pods"].size() == std::size_t{kEvents};
  });
  done = true;
  for (auto& t : readers) t.join();
  EXPECT_TRUE(all);
  EXPECT_EQ(bad, 0);
  EXPECT_GT(reads, 0);

  // While a sync runs the answer is never 304: its status can change without a version bump.
  // An unchanged playground gets a small body with the sync status and agreement only.
  const json st = s.get("/api/state");
  EXPECT_EQ(st["sync"]["nodes"], kEvents + 1);
  const auto v = st["version"].get<std::uint64_t>();
  const json same = s.get("/api/state?since=" + std::to_string(v));
  EXPECT_EQ(same["unchanged"], true);
  EXPECT_EQ(same["version"], v);
  EXPECT_EQ(same["sync"]["nodes"], kEvents + 1);
  EXPECT_EQ(same["agreement"]["decided"], 0);
  EXPECT_FALSE(same.contains("nodes"));
  EXPECT_FALSE(same.contains("pods"));
  EXPECT_FALSE(s.get("/api/state?since=" + std::to_string(v - 1)).contains("unchanged"));

  s.post("/api/sync/stop", json::object());
  EXPECT_EQ(s.get("/api/state")["sync"]["state"], "disconnected");
  EXPECT_EQ(s.get("/api/state")["nodes"].size(), 25u);  // live objects dropped
  s.post("/api/sync/stop", json::object());  // no sync: no-op
  for (const auto& req : api.log()) EXPECT_EQ(req.method, "GET") << req.target;
}

// The state carries agreement counts and the disagreements only, newest first, with pod names.
TEST(ServerTest, DisagreementsCarryPodName) {
  FakeKubeApi api;
  json pending = kube_pod("p1", "web-1", "");
  pending["spec"].erase("nodeName");
  pending["status"]["phase"] = "Pending";
  api.set_list("nodes", {kube_node("n0", "live-0")}, "1");
  api.set_list("pods", {pending}, "1");
  Running s;
  s.post("/api/sync/start", {{"proxy_url", api.url()}});
  ASSERT_TRUE(eventually([&] { return s.get("/api/state")["sync"]["state"] == "watching"; }));
  EXPECT_FALSE(s.get("/api/state").contains("predictions"));
  api.push_event("pods", "MODIFIED", kube_pod("p1", "web-1", "elsewhere"));  // the real scheduler chose another node
  ASSERT_TRUE(eventually([&] { return s.get("/api/state")["disagreements"].size() == 1u; }));
  const json st = s.get("/api/state");
  EXPECT_EQ(st["agreement"]["decided"], 1);
  EXPECT_EQ(st["agreement"]["exact"], 0);
  const json p = st["disagreements"][0];
  EXPECT_EQ(p["pod_uid"], "p1");
  EXPECT_EQ(p["pod_name"], "default/web-1");
  EXPECT_EQ(p["predicted_node"], "live-0");
  EXPECT_EQ(p["real_node"], "elsewhere");
  s.post("/api/sync/stop", json::object());
}

// Stopping a sync that never loaded anything (HTTP 403 from the proxy) must still reach the UI:
// a poll with the version from before the stop gets the full state, not 304 over a stale status.
TEST(ServerTest, StopAfterFailedSyncIsNot304) {
  FakeKubeApi api;
  api.fail_list_page("nodes", 0, 403);
  api.fail_list_page("pods", 0, 403);
  Running s;
  s.post("/api/sync/start", {{"proxy_url", api.url()}});
  ASSERT_TRUE(eventually([&] { return s.get("/api/state")["sync"]["state"] == "reconnecting"; }));
  const auto v = s.get("/api/state")["version"].get<std::uint64_t>();
  s.post("/api/sync/stop", json::object());
  auto r = s.cli.Get("/api/state?since=" + std::to_string(v));
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 200);
  const json st = json::parse(r->body, nullptr, false);
  ASSERT_TRUE(st.is_object()) << r->body;
  EXPECT_EQ(st["sync"]["state"], "disconnected");
}

TEST(ServerTest, ExplainMarksSampledOutNodes) {
  Running s;  // 25 nodes from cluster.json; 80 more makes 105, above the sampling floor of 100
  for (int i = 0; i < 80; ++i) s.post("/api/nodes", {{"type", "small"}});
  json strategy = s.get("/api/state")["strategy"];
  strategy["sample_percent"] = 50;
  s.put("/api/strategy", strategy.dump());
  const json pod = s.post("/api/pods", {{"name", "tiny"}, {"cpu_m", 100}, {"mem_mib", 64}});
  const json ex = s.post("/api/pods/" + std::to_string(pod["id"].get<std::uint32_t>()) + "/explain", json::object());
  ASSERT_EQ(ex["nodes"].size(), 105u);
  std::size_t sampled_out = 0;
  for (const json& n : ex["nodes"]) {
    ASSERT_TRUE(n.contains("sampled_out") && n["sampled_out"].is_boolean()) << n["name"];
    const bool expected = n["feasible"].get<bool>() && !n["scored"].get<bool>();
    EXPECT_EQ(n["sampled_out"].get<bool>(), expected) << n["name"];
    if (n["sampled_out"].get<bool>()) ++sampled_out;
  }
  EXPECT_EQ(sampled_out, 5u);  // the limit is max(100, 105 * 50%) = 100 scored nodes

  // first-fit never scores, but nothing was sampled out
  strategy["placement"] = "first-fit";
  s.put("/api/strategy", strategy.dump());
  const json ff = s.post("/api/pods/" + std::to_string(pod["id"].get<std::uint32_t>()) + "/explain", json::object());
  for (const json& n : ff["nodes"]) EXPECT_EQ(n.value("sampled_out", true), false) << n["name"];
}

TEST(ServerTest, KubeProxyFlagStartsSync) {
  FakeKubeApi api;
  api.set_list("nodes", {kube_node("n0", "live-0")}, "1");
  api.set_list("pods", {}, "1");
  ServeOptions o = options();
  o.kube_proxy = api.url();
  Running s(o);
  ASSERT_TRUE(eventually([&] { return s.get("/api/state")["sync"]["state"] == "watching"; }));
  s.post("/api/sync/stop", json::object());
  s.post("/api/sync/start", json::object());  // falls back to --kube-proxy
  ASSERT_TRUE(eventually([&] { return s.get("/api/state")["sync"]["state"] == "watching"; }));
}

TEST(ServerTest, BadOptionsThrow) {
  ServeOptions o = options();
  o.cluster = kSrc / "no-such-cluster.json";
  EXPECT_THROW(Server{o}, ksim::InputError);
  o = options();
  o.web_dir = kSrc / "no-such-web-dir";
  EXPECT_THROW(Server{o}, ksim::InputError);
}

// QA: a node named "a/b" could be created but never deleted or priced (the route did not match).
TEST(ServerTest, NodeNameWithSlashCanBeDeletedAndPriced) {
  Running s;
  s.post("/api/nodes", {{"name", "a/b"}, {"cpu_m", 1}, {"mem_mib", 1}});
  s.post("/api/nodes", {{"name", "x/price"}, {"cpu_m", 1}, {"mem_mib", 1}});
  s.put("/api/nodes/a%2Fb/price", R"({"hourly_cost_cents":5})");
  EXPECT_EQ((*find_named(s.get("/api/state")["nodes"], "a/b"))["hourly_cost_cents"], 5);
  s.del("/api/nodes/a%2Fb");
  s.del("/api/nodes/x%2Fprice");
  const json nodes = s.get("/api/state")["nodes"];
  EXPECT_EQ(find_named(nodes, "a/b"), nullptr);
  EXPECT_EQ(find_named(nodes, "x/price"), nullptr);
}

TEST(ServerTest, WrongMethodIs405) {
  Running s;
  auto r = s.cli.Get("/api/nodes");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 405);
  EXPECT_EQ(r->get_header_value("Allow"), "POST");
  s.post("/api/state", json::object(), 405);
  s.get("/api/reset", 405);
  s.put("/api/snapshot", "{}", 405);
  s.get("/api/no-such-route", 404);
  s.get("/api/pods/1", 405);  // DELETE only
}

TEST(ServerTest, LongUrlIs414) {
  Running s;
  s.get("/api/jobs/" + std::string(20000, 'a'), 414);
}

// QA: ~300 connections that stall mid-request held every worker for the read timeout, so the
// API answered nothing for tens of seconds.
TEST(ServerTest, StalledConnectionsDoNotStarveRequests) {
  Running s;
  const int port = s.server.bound_port();
  std::vector<socket_t> socks;
  for (int i = 0; i < 300; ++i) {
    const socket_t sock = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof addr), 0);
    const std::string partial = "POST /api/nodes HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                                "\r\nContent-Type: application/json\r\nContent-Length: 1000\r\n\r\n{";
    if (i % 2 == 0) ::send(sock, partial.data(), static_cast<int>(partial.size()), 0);
    socks.push_back(sock);
  }
  std::this_thread::sleep_for(200ms);  // let the server accept them all
  httplib::Client cli("127.0.0.1", port);
  cli.set_read_timeout(3s);
  const auto start = std::chrono::steady_clock::now();
  const auto r = cli.Get("/api/state");
  const auto took = std::chrono::steady_clock::now() - start;
  for (socket_t sock : socks) httplib::detail::close_socket(sock);
  ASSERT_TRUE(r) << httplib::to_string(r.error());
  EXPECT_EQ(r->status, 200);
  EXPECT_LT(took, 2s);
}

// QA: a second `ksim serve` on the same port bound too (SO_REUSEPORT) and requests alternated.
TEST(ServerTest, SecondServerOnTheSamePortFails) {
  Running s;
  ServeOptions o = options();
  o.port = s.server.bound_port();
  try {
    Server second{o};
    ADD_FAILURE() << "a second server bound the same port";
  } catch (const ksim::InputError& e) {
    EXPECT_NE(std::string(e.what()).find("cannot listen"), std::string::npos) << e.what();
  }
}

// Review: a restart must rebind the port at once, though the last run's connections sit in
// TIME_WAIT (proves the Windows socket options on the Windows CI runner).
TEST(ServerTest, RestartRightAfterCloseRebinds) {
  int port = 0;
  {
    Running s;
    port = s.server.bound_port();
    s.get("/api/state");
  }
  ServeOptions o = options();
  o.port = port;
  Running again{o};
  EXPECT_EQ(again.server.bound_port(), port);
  again.get("/api/state");
}

// QA: malformed kubectl documents were accepted as empty or zero objects, or failed with raw
// JSON-library text.
TEST(ServerTest, KubectlImportRejectsMalformedShapes) {
  Running s;
  const json node = kube_node("n1", "n1");
  const json pod = kube_pod("p1", "p1", "n1");
  auto with = [](json o, const json::json_pointer& at, const json& v) {
    o[at] = v;
    return o;
  };
  const std::vector<json> bad = {
      json::array({nullptr}),
      json::array({5}),
      json::array({{{"kind", "Service"}, {"metadata", {{"name", "svc"}}}}}),
      json::array({with(node, "/spec/taints"_json_pointer, "x")}),
      json::array({with(node, "/spec/taints"_json_pointer, json::array({nullptr}))}),
      json::array({with(node, "/status/allocatable"_json_pointer, "x")}),
      json::array({with(pod, "/spec/containers"_json_pointer, "x")}),
      json::array({with(pod, "/spec/tolerations"_json_pointer, {{"key", "a"}})}),
      json::array({with(pod, "/spec/containers/0/resources/requests"_json_pointer, "x")}),
      json::array({with(node, "/metadata/name"_json_pointer, nullptr)}),
      json::array({with(node, "/metadata/labels"_json_pointer, {{"a", 1}})}),
  };
  for (const json& items : bad) {
    const json err = s.post("/api/import/kubectl", {{"kind", "List"}, {"items", items}}, 400);
    EXPECT_EQ(err.value("error", "").find("json.exception"), std::string::npos) << err;
  }
  EXPECT_TRUE(s.get("/api/state")["pods"].empty()) << "nothing imported";
}

TEST(ServerTest, StrategyRejectsUnknownKeys) {
  Running s;
  s.put("/api/strategy", R"({"bogus":1})", 400);
  s.put("/api/strategy", R"({"placment":"best-fit"})", 400);
  s.put("/api/strategy", R"({"score_weights":{"zz":1}})", 400);
  s.put("/api/strategy", R"({"dp":{"units":1}})", 400);
  s.put("/api/strategy", R"({"backoff":{"min_ms":1}})", 400);
  EXPECT_EQ(s.get("/api/state")["strategy"]["name"], "kube-default") << "unchanged";
}
