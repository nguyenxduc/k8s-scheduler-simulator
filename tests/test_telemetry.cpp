#include "ksim/telemetry.hpp"

#include "ksim/config.hpp"

#include <gtest/gtest.h>
#include <httplib.h>

#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace ksim;
using namespace std::chrono_literals;

TEST(JsonLogTest, OneObjectPerLineWithTheCallersFields) {
  std::ostringstream out;
  JsonLog log(out);
  log.info("bound", {{"pod", "default/a"}, {"node", "n\n1"}});
  log.warn("odd name", {{"pod", "\xff"}});  // not UTF-8
  std::istringstream lines(out.str());
  std::string first, second, rest;
  std::getline(lines, first);
  std::getline(lines, second);
  EXPECT_FALSE(std::getline(lines, rest));
  const auto j = nlohmann::json::parse(first);
  EXPECT_EQ(j["level"], "info");
  EXPECT_EQ(j["msg"], "bound");
  EXPECT_EQ(j["pod"], "default/a");
  EXPECT_EQ(j["node"], "n\n1");
  const std::string ts = j["ts"];
  EXPECT_EQ(ts.size(), std::string("2026-01-01T00:00:00.000Z").size()) << ts;
  EXPECT_EQ(nlohmann::json::parse(second)["level"], "warn");
}

TEST(JsonLogTest, LinesFromManyThreadsDoNotMix) {
  std::ostringstream out;
  JsonLog log(out);
  {
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&] {
        for (int i = 0; i < 50; ++i) log.info("x", {{"i", i}});
      });
    }
  }
  std::istringstream lines(out.str());
  int n = 0;
  for (std::string line; std::getline(lines, line); ++n) EXPECT_TRUE(nlohmann::json::accept(line)) << line;
  EXPECT_EQ(n, 200);
}

TEST(DurationHistogramTest, BucketsAreCumulativeAndInclusive) {
  DurationHistogram h({0.001, 0.01});
  h.observe(500us);
  h.observe(1ms);  // on the bound: counts as <= 0.001
  h.observe(5ms);
  h.observe(2s);
  std::ostringstream out;
  h.write(out, "d_seconds");
  EXPECT_EQ(out.str(),
            "d_seconds_bucket{le=\"0.001\"} 2\n"
            "d_seconds_bucket{le=\"0.01\"} 3\n"
            "d_seconds_bucket{le=\"+Inf\"} 4\n"
            "d_seconds_sum 2.0065\n"
            "d_seconds_count 4\n");
}

TEST(MetricsServerTest, ServesMetricsAndHealth) {
  int calls = 0;
  MetricsServer server("127.0.0.1", 0, [&] { return "ksim_calls " + std::to_string(++calls) + "\n"; });
  httplib::Client client("127.0.0.1", server.bound_port());
  const auto metrics = client.Get("/metrics");
  ASSERT_TRUE(metrics);
  EXPECT_EQ(metrics->body, "ksim_calls 1\n");
  EXPECT_EQ(metrics->get_header_value("Content-Type"), "text/plain; version=0.0.4; charset=utf-8");
  EXPECT_EQ(client.Get("/healthz")->status, 200);
  EXPECT_EQ(client.Get("/other")->status, 404);
  EXPECT_THROW(MetricsServer("127.0.0.1", server.bound_port(), [] { return ""; }), InputError);
}

TEST(MetricsServerTest, ListensOnlyOnItsHost) {
  MetricsServer server("127.0.0.2", 0, [] { return ""; });
  EXPECT_TRUE(httplib::Client("127.0.0.2", server.bound_port()).Get("/healthz"));
  EXPECT_FALSE(httplib::Client("127.0.0.1", server.bound_port()).Get("/healthz"));
  EXPECT_THROW(MetricsServer("192.0.2.1", 0, [] { return ""; }), InputError);  // not an address of this machine
}
