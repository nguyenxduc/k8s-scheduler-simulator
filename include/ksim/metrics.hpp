#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/histogram.hpp"

#include <algorithm>
#include <chrono>
#include <iosfwd>
#include <span>
#include <string>
#include <vector>

namespace ksim {

struct TimelineRow {
  SimTime time_ms = 0;
  std::uint32_t alive_nodes = 0;
  double cpu_util = 0;
  double mem_util = 0;
  std::uint64_t pending_pods = 0;
  std::uint64_t running_pods = 0;
};

struct Summary {
  std::uint64_t pods_total = 0;
  std::uint64_t pods_scheduled = 0;
  std::uint64_t pods_unschedulable = 0;
  std::uint64_t preemptions = 0;  // pods evicted
  std::uint64_t dp_fallbacks = 0;
  double pending_ms_mean = 0;  // simulated wait from arrival to first bind
  SimTime pending_ms_p99 = 0;
  double cpu_util_avg = 0;  // time-weighted allocated / allocatable
  double mem_util_avg = 0;
  std::uint32_t nodes_peak = 0;
  std::uint32_t nodes_added = 0;
  std::uint32_t nodes_removed = 0;
  double cost_dollars = 0;
  SimTime sim_end_ms = 0;
  // Wall-clock fields vary between runs and machines; everything else is deterministic.
  struct Wall {
    double total_ms = 0;
    std::uint64_t decision_us_p50 = 0;
    std::uint64_t decision_us_p99 = 0;
  } wall;
};

class Metrics {
 public:
  void on_pod_bound_first_time(SimTime wait_ms) { waits_.push_back(wait_ms); }
  void on_decision(std::chrono::nanoseconds wall) { decision_ns_.record(static_cast<std::uint64_t>(wall.count())); }
  void on_preemption(std::size_t victims) { preempted_ += victims; }
  void on_dp_fallback() { ++dp_fallbacks_; }
  void on_node_added() { ++nodes_added_; }
  void on_node_removed() { ++nodes_removed_; }
  void on_alive_count(std::uint32_t alive) { nodes_peak_ = std::max(nodes_peak_, alive); }
  // Adds `dt_ms` of the cluster in its current state to the time-weighted utilization.
  void accumulate(SimTime dt_ms, Resources allocated, Resources allocatable);
  void add_timeline_row(const TimelineRow& row) { timeline_.push_back(row); }

  Summary finish(const ClusterState& state, SimTime end_ms, double wall_total_ms);
  const std::vector<TimelineRow>& timeline() const { return timeline_; }

 private:
  std::vector<SimTime> waits_;
  LogHistogram decision_ns_;
  std::uint64_t preempted_ = 0;
  std::uint64_t dp_fallbacks_ = 0;
  std::uint32_t nodes_added_ = 0;
  std::uint32_t nodes_removed_ = 0;
  std::uint32_t nodes_peak_ = 0;
  double cpu_used_ms_ = 0, cpu_cap_ms_ = 0, mem_used_ms_ = 0, mem_cap_ms_ = 0;
  std::vector<TimelineRow> timeline_;
};

std::string summary_to_json(const Summary& s);
std::string summary_to_json_without_wall(const Summary& s);
std::string summary_to_text(const Summary& s);
void write_timeline_csv(std::ostream& out, std::span<const TimelineRow> rows);

}  // namespace ksim
