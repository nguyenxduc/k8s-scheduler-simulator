#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
#include "ksim/event_queue.hpp"
#include "ksim/metrics.hpp"
#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"
#include "ksim/scheduling_queue.hpp"
#include "ksim/trace.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <set>
#include <vector>

namespace ksim {

struct SimInput {
  ClusterConfig cluster;
  std::vector<Pod> pods;  // sorted by arrival_ms
  std::vector<NodeEvent> node_events;
};

// Thrown by Simulator::run when SimOptions::cancel was set.
struct Cancelled : std::runtime_error {
  Cancelled() : std::runtime_error("cancelled") {}
};

struct SimOptions {
  bool check_invariants = false;  // verify ClusterState after every time step (slow; for tests)
  std::function<void(double)> on_progress = nullptr;  // simulated time / last arrival, 0..1, at most every 1%; 1.0 at the end
  const std::atomic<bool>* cancel = nullptr;  // checked between event batches
};

// Discrete-event simulation: a clock jumps from event to event (arrivals, finishes, node
// changes) instead of ticking, so idle stretches cost nothing. After all events at time t
// are applied, one scheduling pass places every ready pod.
class Simulator {
 public:
  Simulator(SimInput input, StrategyConfig strategy, SimOptions options = {});
  ~Simulator();
  Simulator(const Simulator&) = delete;
  Simulator& operator=(const Simulator&) = delete;

  Summary run();  // call once
  const std::vector<TimelineRow>& timeline() const { return metrics_.timeline(); }
  const ClusterState& state() const { return state_; }

 private:
  void apply(const Event& e, SimTime now, bool& cluster_changed);
  void scheduling_pass(SimTime now);
  void schedule_cycle_at(SimTime when);
  void sample_until(SimTime now);
  TimelineRow snapshot(SimTime at) const;
  void watch_idle(NodeId node, SimTime now);
  bool autoscale(SimTime now);  // true if nodes were added

  SimInput input_;
  StrategyConfig strategy_;
  SimOptions options_;
  ClusterState state_;
  std::unique_ptr<NodeSearch> search_;
  std::unique_ptr<ThreadPool> pool_;  // declared before scheduler_, which borrows it
  std::unique_ptr<Scheduler> scheduler_;
  SchedulingQueue queue_;
  Metrics metrics_;
  EventQueue events_;
  std::set<SimTime> pending_cycles_;
  std::vector<bool> first_bind_recorded_;
  SimTime next_sample_ = 0;
  bool tick_pending_ = false;
  std::size_t idle_checks_queued_ = 0;
  bool ran_ = false;
};

}  // namespace ksim
