#include "cli.hpp"

#include "fake_kube_api.hpp"
#include "ksim/trace.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

const std::string kSrc = KSIM_SOURCE_DIR;

struct CliRun {
  int code;
  std::string out;
  std::string err;
};

CliRun cli(std::vector<std::string> args) {
  std::vector<std::string_view> views(args.begin(), args.end());
  std::ostringstream out, err;
  const int code = ksim::run_cli(views, out, err);
  return {code, out.str(), err.str()};
}

class CliTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir = fs::temp_directory_path() /
          ("ksim_cli_" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    fs::remove_all(dir);
    fs::create_directories(dir);
  }
  void TearDown() override { fs::remove_all(dir); }
  std::string path(const char* name) const { return (dir / name).string(); }
  std::string gen_trace(int pods) {
    const std::string trace = path("trace.csv");
    EXPECT_EQ(cli({"gen", "--out", trace, "--pods", std::to_string(pods)}).code, 0);
    return trace;
  }
  fs::path dir;
};

}  // namespace

TEST_F(CliTest, GenWritesTrace) {
  EXPECT_EQ(ksim::load_trace(gen_trace(50)).size(), 50u);
}

TEST_F(CliTest, RunPrintsSummary) {
  const std::string trace = gen_trace(200);
  CliRun r = cli({"run", "--cluster", kSrc + "/examples/cluster.json", "--trace", trace, "--strategy",
                  kSrc + "/examples/strategy-default.json", "--check-invariants"});
  EXPECT_EQ(r.code, 0) << r.err;
  EXPECT_NE(r.out.find("pods_scheduled: 200"), std::string::npos) << r.out;
}

TEST_F(CliTest, RunWritesOutDir) {
  const std::string trace = gen_trace(20);
  const std::string out = path("results");
  CliRun r = cli({"run", "--cluster", kSrc + "/examples/cluster.json", "--trace", trace, "--strategy",
                  kSrc + "/examples/strategy-default.json", "--out", out});
  EXPECT_EQ(r.code, 0) << r.err;
  EXPECT_TRUE(fs::exists(fs::path(out) / "summary.json"));
  EXPECT_TRUE(fs::exists(fs::path(out) / "timeline.csv"));
}

TEST_F(CliTest, UnknownFlagExit2) {
  CliRun r = cli({"run", "--bogus", "x"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find("--bogus"), std::string::npos) << r.err;
  EXPECT_EQ(cli({"explode"}).code, 2);
  EXPECT_EQ(cli({}).code, 2);
  EXPECT_EQ(cli({"gen", "--out"}).code, 2);  // missing value
}

TEST_F(CliTest, MissingRequiredFlagExit2) {
  CliRun r = cli({"run", "--cluster", kSrc + "/examples/cluster.json"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find("--trace"), std::string::npos) << r.err;
}

TEST_F(CliTest, HelpExit0) {
  CliRun r = cli({"--help"});
  EXPECT_EQ(r.code, 0);
  EXPECT_NE(r.out.find("ksim run"), std::string::npos);
}

TEST_F(CliTest, ServeUsageListed) {
  EXPECT_NE(cli({"--help"}).out.find("ksim serve [--port N] [--host ADDR]"), std::string::npos);
  for (std::vector<std::string> bad : std::vector<std::vector<std::string>>{
           {"serve", "--bogus"}, {"serve", "--port"}, {"serve", "--port", "x"}, {"serve", "--port", "70000"}, {"serve", "--port", "-1"}}) {
    CliRun r = cli(bad);
    EXPECT_EQ(r.code, 2);
    EXPECT_NE(r.err.find("ksim serve"), std::string::npos) << r.err;  // usage follows the error
  }
  CliRun r = cli({"serve", "--port", "0", "--cluster", path("missing.json"), "--strategy", kSrc + "/examples/strategy-default.json",
                  "--web-dir", kSrc + "/web"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find("missing.json"), std::string::npos) << r.err;
}

TEST_F(CliTest, ScheduleChecksItsFlags) {
  EXPECT_NE(cli({"--help"}).out.find("ksim schedule --api URL"), std::string::npos);
  const std::string api = "http://127.0.0.1:1";
  for (const std::vector<std::string>& bad : std::vector<std::vector<std::string>>{
           {"schedule"},
           {"schedule", "--api", "https://example.com:443"},
           {"schedule", "--api", api, "--threads", "0"},
           {"schedule", "--api", api, "--bind-workers", "0"},
           {"schedule", "--api", api, "--metrics-port", "70000"},
           {"schedule", "--api", api, "--metrics-host", ""},
           {"schedule", "--api", api, "--drain-ms", "-1"},
           {"schedule", "--api", api, "--scheduler-name", ""},
           {"schedule", "--api", api, "--scheduler-name", "default-scheduler"},
           {"schedule", "--api", api, "--strategy", path("missing.json")}}) {
    EXPECT_EQ(cli(bad).code, 2) << bad.back();
  }
}

// Both long-running commands must end by themselves, with exit code 0, on SIGINT and SIGTERM.
TEST_F(CliTest, SignalsStopTheLongRunningCommands) {
  using namespace std::chrono_literals;
  ksim::test::FakeKubeApi api;
  api.set_list("nodes", {}, "1");
  api.set_list("pods", {}, "1");
  const std::vector<std::string> schedule = {"schedule", "--api", api.url(), "--metrics-host", "127.0.0.2", "--metrics-port", "0"};
  const std::vector<std::string> serve = {"serve", "--port", "0", "--cluster", kSrc + "/examples/cluster.json", "--strategy",
                                          kSrc + "/examples/strategy-default.json", "--web-dir", kSrc + "/web", "--kube-proxy", api.url()};
  for (const auto& [args, signal] : {std::pair{schedule, SIGTERM}, std::pair{serve, SIGINT}}) {
    const std::uint64_t before = api.streams("pods");
    auto done = std::async(std::launch::async, [&args = args] { return cli(args); });
    while (api.streams("pods") == before && done.wait_for(2ms) != std::future_status::ready) {
    }  // it is up, and its handlers were installed before the sync began
    std::raise(signal);
    ASSERT_EQ(done.wait_for(10s), std::future_status::ready) << args[0];
    const CliRun r = done.get();
    EXPECT_EQ(r.code, 0) << r.err;
    if (args[0] == "schedule") {
      EXPECT_NE(r.err.find("\"msg\":\"stopped\""), std::string::npos) << r.err;
      EXPECT_NE(r.out.find("metrics on http://127.0.0.2:"), std::string::npos) << r.out;
    }
  }
}

TEST_F(CliTest, CompareTable) {
  const std::string trace = gen_trace(100);
  CliRun r = cli({"compare", "--cluster", kSrc + "/examples/cluster.json", "--trace", trace, "--strategy",
                  kSrc + "/examples/strategy-default.json", "--strategy", kSrc + "/examples/strategy-dp.json"});
  ASSERT_EQ(r.code, 0) << r.err;
  std::istringstream lines(r.out);
  std::string header, first, second;
  std::getline(lines, header);
  std::getline(lines, first);
  std::getline(lines, second);
  EXPECT_EQ(header.rfind("strategy", 0), 0u) << r.out;
  EXPECT_NE(header.find("decision_p99_us"), std::string::npos) << r.out;
  EXPECT_EQ(first.rfind("kube-default", 0), 0u) << r.out;
  EXPECT_EQ(second.rfind("dp", 0), 0u) << r.out;
}

TEST_F(CliTest, CompareNeedsTwo) {
  const std::string trace = gen_trace(10);
  CliRun r = cli({"compare", "--cluster", kSrc + "/examples/cluster.json", "--trace", trace, "--strategy",
                  kSrc + "/examples/strategy-default.json"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find("at least two"), std::string::npos) << r.err;
}

TEST_F(CliTest, BadTraceExit2) {
  CliRun r = cli({"run", "--cluster", kSrc + "/examples/cluster.json", "--trace", kSrc + "/tests/data/bad-trace.csv",
                  "--strategy", kSrc + "/examples/strategy-default.json"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find(":3:"), std::string::npos) << r.err;
}

// QA: an --out that cannot be created failed as "internal error" (exit 1), and only after the
// whole simulation had run.
TEST_F(CliTest, RunOutThatCannotBeWrittenFailsBeforeRunning) {
  const std::string trace = gen_trace(20);
  const std::string file = path("afile");
  std::ofstream(file) << "x";
  fs::create_directories(path("partial") + "/summary.json");  // a directory where a result file goes
  for (const std::string& out : {file, file + "/sub", path("partial"), std::string()}) {
    CliRun r = cli({"run", "--cluster", kSrc + "/examples/cluster.json", "--trace", trace, "--strategy",
                    kSrc + "/examples/strategy-default.json", "--out", out});
    EXPECT_EQ(r.code, 2) << out << ": " << r.err;
    EXPECT_EQ(r.out.find("pods_scheduled"), std::string::npos) << "ran before failing: " << out;
    EXPECT_EQ(r.err.find("internal error"), std::string::npos) << r.err;
  }
  EXPECT_FALSE(fs::exists(path("partial") + "/timeline.csv")) << "no partial results";
}

// Review: --out was opened (and truncated) before the run, so a run failing mid-way emptied the
// previous results.
TEST_F(CliTest, RunFailingMidwayKeepsPreviousResults) {
  const std::string trace = gen_trace(20);
  const std::string out = path("results");
  fs::create_directories(out);
  std::ofstream(out + "/summary.json") << "old summary";
  std::ofstream(out + "/timeline.csv") << "old timeline";
  const std::string events = path("events.csv");
  std::ofstream(events) << "time_ms,action,target\n1000,fail,no-such-node\n";
  CliRun r = cli({"run", "--cluster", kSrc + "/examples/cluster.json", "--trace", trace, "--strategy",
                  kSrc + "/examples/strategy-default.json", "--node-events", events, "--out", out});
  EXPECT_EQ(r.code, 2) << r.err;
  EXPECT_NE(r.err.find("no live node"), std::string::npos) << r.err;
  auto content = [](const std::string& file) {
    std::ifstream in(file);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  EXPECT_EQ(content(out + "/summary.json"), "old summary");
  EXPECT_EQ(content(out + "/timeline.csv"), "old timeline");
}

// QA: gen wrote durations that run then rejected (above the trace limit of 2^41 ms).
TEST_F(CliTest, GenRefusesTracesRunCannotRead) {
  CliRun r = cli({"gen", "--out", path("t.csv"), "--pods", "10", "--rate-per-s", "1", "--mean-duration-ms", "4000000000000"});
  EXPECT_EQ(r.code, 2) << r.err;
  const std::string ok = path("ok.csv");
  r = cli({"gen", "--out", ok, "--pods", "2000", "--mean-duration-ms", std::to_string(ksim::kMaxTimeMs / 64)});
  EXPECT_EQ(r.code, 0) << r.err;
  EXPECT_EQ(ksim::load_trace(ok).size(), 2000u);
}

// QA: a directory given as a JSON or trace file said "empty input" / "expected header".
TEST_F(CliTest, DirectoryInsteadOfFileSaysSo) {
  const std::string trace = gen_trace(5);
  CliRun r = cli({"run", "--cluster", dir.string(), "--trace", trace, "--strategy", kSrc + "/examples/strategy-default.json"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find("is a directory"), std::string::npos) << r.err;
  r = cli({"run", "--cluster", kSrc + "/examples/cluster.json", "--trace", dir.string(), "--strategy",
           kSrc + "/examples/strategy-default.json"});
  EXPECT_EQ(r.code, 2);
  EXPECT_NE(r.err.find("is a directory"), std::string::npos) << r.err;
}
