#include "ksim/histogram.hpp"
#include "ksim/metrics.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <sstream>
#include <string>
#include <vector>

using namespace ksim;

TEST(HistogramTest, Percentiles) {
  LogHistogram h;
  for (std::uint64_t v = 1; v <= 10000; ++v) h.record(v);
  EXPECT_EQ(h.count(), 10000u);
  EXPECT_NEAR(static_cast<double>(h.percentile(50)), 5000.0, 5000.0 * 0.06);
  EXPECT_NEAR(static_cast<double>(h.percentile(99)), 9900.0, 9900.0 * 0.06);
}

TEST(HistogramTest, SmallValuesExact) {
  LogHistogram h;
  for (std::uint64_t v = 0; v < 10; ++v) h.record(v);
  EXPECT_EQ(h.percentile(100), 9u);
  EXPECT_EQ(h.percentile(0), 0u);
}

TEST(HistogramTest, Empty) {
  LogHistogram h;
  EXPECT_EQ(h.percentile(99), 0u);
  EXPECT_EQ(h.count(), 0u);
}

TEST(MetricsTest, PendingP99NearestRank) {
  ClusterState state{std::vector<NodeType>{}};
  Metrics m;
  for (SimTime w = 1; w <= 100; ++w) m.on_pod_bound_first_time(w);
  Summary s = m.finish(state, 0, 0);
  EXPECT_EQ(s.pending_ms_p99, 99);
  EXPECT_DOUBLE_EQ(s.pending_ms_mean, 50.5);
}

TEST(MetricsTest, EmptyRunHasZeroUtilization) {
  ClusterState state{std::vector<NodeType>{}};
  Metrics m;
  Summary s = m.finish(state, 0, 0);
  EXPECT_EQ(s.cpu_util_avg, 0.0);
  EXPECT_EQ(s.mem_util_avg, 0.0);
  EXPECT_FALSE(std::isnan(s.pending_ms_mean));
  EXPECT_EQ(s.pods_total, 0u);
  EXPECT_EQ(s.pending_ms_p99, 0);
}

TEST(MetricsTest, UtilizationIsTimeWeighted) {
  ClusterState state{std::vector<NodeType>{}};
  Metrics m;
  m.accumulate(100, {1000, 0}, {2000, 1000});  // 50% cpu for 100 ms
  m.accumulate(300, {2000, 0}, {2000, 1000});  // 100% cpu for 300 ms
  Summary s = m.finish(state, 400, 0);
  EXPECT_DOUBLE_EQ(s.cpu_util_avg, (1000.0 * 100 + 2000.0 * 300) / (2000.0 * 400));
  EXPECT_DOUBLE_EQ(s.mem_util_avg, 0.0);
}

TEST(MetricsTest, CostFromLifetime) {
  NodeType t;
  t.name = "small";
  t.allocatable = {1000, 1000};
  t.hourly_cost_cents = 20;
  ClusterState state{std::vector<NodeType>{t}};
  state.add_node(0, 0);
  Metrics m;
  Summary s = m.finish(state, 3'600'000, 0);
  EXPECT_DOUBLE_EQ(s.cost_dollars, 0.20);
}

TEST(MetricsTest, CountsPods) {
  NodeType t;
  t.name = "n";
  t.allocatable = {1000, 1000};
  ClusterState state{std::vector<NodeType>{t}};
  state.add_node(0, 0);
  Pod p;
  p.requests = {500, 500};
  p.duration_ms = 1;
  PodId a = state.add_pod(p);
  state.add_pod(p);  // stays pending
  state.bind(a, 0, 0);
  state.finish(a);
  Metrics m;
  m.on_alive_count(3);
  m.on_alive_count(2);
  Summary s = m.finish(state, 10, 0);
  EXPECT_EQ(s.pods_total, 2u);
  EXPECT_EQ(s.pods_scheduled, 1u);
  EXPECT_EQ(s.pods_unschedulable, 1u);
  EXPECT_EQ(s.nodes_peak, 3u);
  EXPECT_EQ(s.sim_end_ms, 10);
}

TEST(MetricsTest, JsonWithoutWallOmitsWall) {
  Summary s;
  s.pods_total = 7;
  s.wall.total_ms = 12.5;
  const std::string with = summary_to_json(s);
  const std::string without = summary_to_json_without_wall(s);
  EXPECT_NE(with.find("\"wall\""), std::string::npos);
  EXPECT_EQ(without.find("\"wall\""), std::string::npos);
  EXPECT_NE(without.find("\"pods_total\": 7"), std::string::npos) << without;
  EXPECT_NE(summary_to_text(s).find("pods_total: 7"), std::string::npos);
}

TEST(MetricsTest, TimelineCsv) {
  std::ostringstream out;
  std::vector<TimelineRow> rows = {{0, 2, 0.5, 0.25, 3, 4}};
  write_timeline_csv(out, rows);
  EXPECT_EQ(out.str(),
            "time_ms,alive_nodes,cpu_util,mem_util,pending_pods,running_pods\n"
            "0,2,0.5000,0.2500,3,4\n");
}
