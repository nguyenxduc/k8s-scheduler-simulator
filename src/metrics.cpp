#include "ksim/metrics.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <numeric>
#include <ostream>
#include <sstream>

namespace ksim {

void Metrics::accumulate(SimTime dt_ms, Resources allocated, Resources allocatable) {
  if (dt_ms <= 0) return;
  const auto dt = static_cast<double>(dt_ms);
  cpu_used_ms_ += static_cast<double>(allocated.cpu_m) * dt;
  mem_used_ms_ += static_cast<double>(allocated.mem_mib) * dt;
  cpu_cap_ms_ += static_cast<double>(allocatable.cpu_m) * dt;
  mem_cap_ms_ += static_cast<double>(allocatable.mem_mib) * dt;
}

Summary Metrics::finish(const ClusterState& state, SimTime end_ms, double wall_total_ms) {
  Summary s;
  s.pods_total = state.pod_count();
  for (PodId p = 0; p < state.pod_count(); ++p) {
    const Pod& pod = state.pod(p);
    if (pod.first_bind_ms) ++s.pods_scheduled;
    if (pod.state == PodState::Pending) ++s.pods_unschedulable;
  }
  if (!waits_.empty()) {
    std::vector<SimTime> sorted = waits_;
    std::sort(sorted.begin(), sorted.end());
    s.pending_ms_mean = static_cast<double>(std::accumulate(sorted.begin(), sorted.end(), std::int64_t{0})) /
                        static_cast<double>(sorted.size());
    // Nearest rank: the smallest value with at least 99% of samples at or below it.
    const std::size_t rank = (sorted.size() * 99 + 99) / 100;
    s.pending_ms_p99 = sorted[std::max<std::size_t>(rank, 1) - 1];
  }
  s.preemptions = preempted_;
  s.dp_fallbacks = dp_fallbacks_;
  s.cpu_util_avg = cpu_cap_ms_ > 0 ? cpu_used_ms_ / cpu_cap_ms_ : 0.0;
  s.mem_util_avg = mem_cap_ms_ > 0 ? mem_used_ms_ / mem_cap_ms_ : 0.0;
  s.nodes_peak = std::max(nodes_peak_, state.alive_node_count());
  s.nodes_added = nodes_added_;
  s.nodes_removed = nodes_removed_;
  std::int64_t cents_ms = 0;  // integer sum keeps the cost exact
  for (NodeId n = 0; n < state.node_count(); ++n) {
    const Node& node = state.node(n);
    const SimTime until = node.removed_ms >= 0 ? node.removed_ms : end_ms;
    if (node.type_index == kNoNodeType) continue;  // live nodes carry no price
    cents_ms += std::max<SimTime>(0, until - node.added_ms) * state.types()[node.type_index].hourly_cost_cents;
  }
  s.cost_dollars = static_cast<double>(cents_ms) / 3'600'000.0 / 100.0;
  s.sim_end_ms = end_ms;
  s.wall.total_ms = wall_total_ms;
  s.wall.decision_us_p50 = decision_ns_.percentile(50) / 1000;
  s.wall.decision_us_p99 = decision_ns_.percentile(99) / 1000;
  return s;
}

namespace {

nlohmann::ordered_json to_json(const Summary& s, bool with_wall) {
  nlohmann::ordered_json j;
  j["pods_total"] = s.pods_total;
  j["pods_scheduled"] = s.pods_scheduled;
  j["pods_unschedulable"] = s.pods_unschedulable;
  j["preemptions"] = s.preemptions;
  j["dp_fallbacks"] = s.dp_fallbacks;
  j["pending_ms_mean"] = s.pending_ms_mean;
  j["pending_ms_p99"] = s.pending_ms_p99;
  j["cpu_util_avg"] = s.cpu_util_avg;
  j["mem_util_avg"] = s.mem_util_avg;
  j["nodes_peak"] = s.nodes_peak;
  j["nodes_added"] = s.nodes_added;
  j["nodes_removed"] = s.nodes_removed;
  j["cost_dollars"] = s.cost_dollars;
  j["sim_end_ms"] = s.sim_end_ms;
  if (with_wall) {
    j["wall"] = {{"total_ms", s.wall.total_ms},
                 {"decision_us_p50", s.wall.decision_us_p50},
                 {"decision_us_p99", s.wall.decision_us_p99}};
  }
  return j;
}

}  // namespace

std::string summary_to_json(const Summary& s) { return to_json(s, true).dump(2); }
std::string summary_to_json_without_wall(const Summary& s) { return to_json(s, false).dump(2); }

std::string summary_to_text(const Summary& s) {
  std::ostringstream out;
  const auto j = to_json(s, false);
  for (const auto& [key, value] : j.items()) out << key << ": " << value.dump() << '\n';
  out << "wall_total_ms: " << s.wall.total_ms << '\n';
  out << "decision_us_p50: " << s.wall.decision_us_p50 << '\n';
  out << "decision_us_p99: " << s.wall.decision_us_p99 << '\n';
  return out.str();
}

void write_timeline_csv(std::ostream& out, std::span<const TimelineRow> rows) {
  out << "time_ms,alive_nodes,cpu_util,mem_util,pending_pods,running_pods\n";
  char buf[64];
  for (const TimelineRow& r : rows) {
    out << r.time_ms << ',' << r.alive_nodes << ',';
    std::snprintf(buf, sizeof buf, "%.4f,%.4f", r.cpu_util, r.mem_util);
    out << buf << ',' << r.pending_pods << ',' << r.running_pods << '\n';
  }
}

}  // namespace ksim
