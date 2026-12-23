#include "ksim/simulator.hpp"

#include "ksim/autoscaler.hpp"
#include "ksim/plugins.hpp"
#include "ksim/thread_pool.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <stdexcept>

namespace ksim {

namespace {

double ratio(std::int64_t used, std::int64_t total) {
  return total > 0 ? static_cast<double>(used) / static_cast<double>(total) : 0.0;
}

}  // namespace

Simulator::Simulator(SimInput input, StrategyConfig strategy, SimOptions options)
    : input_(std::move(input)),
      strategy_(std::move(strategy)),
      options_(options),
      state_(input_.cluster.node_types),
      queue_(state_, strategy_.backoff) {
  search_ = make_node_search(strategy_.search, state_);
  state_.set_node_listener([this](NodeId n) { search_->update(n); });
  if (strategy_.threads > 1) pool_ = std::make_unique<ThreadPool>(strategy_.threads);
  scheduler_ = std::make_unique<Scheduler>(state_, strategy_, *search_, pool_.get());
  scheduler_->set_decision_observer([this](std::chrono::nanoseconds d) { metrics_.on_decision(d); });
}

Simulator::~Simulator() = default;

Summary Simulator::run() {
  if (ran_) throw std::logic_error("Simulator::run called twice");
  ran_ = true;
  const auto wall_start = std::chrono::steady_clock::now();

  for (std::uint32_t t = 0; t < state_.types().size(); ++t) {
    for (std::uint32_t k = 0; k < state_.types()[t].initial_count; ++k) watch_idle(state_.add_node(t, 0), 0);
  }
  metrics_.on_alive_count(state_.alive_node_count());

  for (Pod& pod : input_.pods) {
    const PodId id = state_.add_pod(pod);
    events_.push(pod.arrival_ms, EventType::PodArrival, id);
  }
  first_bind_recorded_.assign(state_.pod_count(), false);

  for (std::uint32_t i = 0; i < input_.node_events.size(); ++i) {
    const NodeEvent& ne = input_.node_events[i];
    if (ne.action == NodeEvent::Action::Fail) {
      events_.push(ne.time_ms, EventType::NodeFail, i);  // node name resolved when applied
      continue;
    }
    std::optional<std::uint32_t> type;
    for (std::uint32_t t = 0; t < state_.types().size(); ++t) {
      if (state_.types()[t].name == ne.target) type = t;
    }
    if (!type) throw InputError("node-events: unknown node type '" + ne.target + "'");
    events_.push(ne.time_ms, EventType::NodeAdd, *type);
  }

  SimTime last_t = 0;
  SimTime last_arrival = 0;
  for (const Pod& pod : input_.pods) last_arrival = std::max(last_arrival, pod.arrival_ms);
  double reported = 0;
  // Idle checks only remove nodes and never create work: once they are all that is left, the
  // workload is over and the run ends, so an empty tail is not billed or averaged in.
  while (events_.size() > idle_checks_queued_) {
    if (options_.cancel && options_.cancel->load(std::memory_order_relaxed)) throw Cancelled();
    const SimTime t = events_.top().time;
    if (options_.on_progress && last_arrival > 0) {
      const double p = std::min(1.0, static_cast<double>(t) / static_cast<double>(last_arrival));
      if (p >= reported + 0.01) options_.on_progress(reported = p);
    }
    sample_until(t);
    metrics_.accumulate(t - last_t, state_.total_allocated(), state_.total_allocatable());
    last_t = t;

    bool cluster_changed = false;
    while (!events_.empty() && events_.top().time == t) apply(events_.pop(), t, cluster_changed);
    if (cluster_changed) queue_.on_cluster_change(t);
    scheduling_pass(t);
    if (auto next = queue_.next_backoff_ready()) schedule_cycle_at(*next);

    metrics_.on_alive_count(state_.alive_node_count());
    if (options_.check_invariants) {
      if (auto violation = state_.check_invariants()) {
        throw std::logic_error("invariant violated at t=" + std::to_string(t) + ": " + *violation);
      }
    }
  }

  if (options_.on_progress) options_.on_progress(1.0);
  const double wall_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wall_start).count();
  return metrics_.finish(state_, last_t, wall_ms);
}

void Simulator::apply(const Event& e, SimTime now, bool& cluster_changed) {
  switch (e.type) {
    case EventType::PodArrival:
      queue_.add(e.target);
      break;
    case EventType::PodFinish: {
      const Pod& pod = state_.pod(e.target);
      // A finish scheduled for an earlier run of a preempted or evicted pod is stale.
      if (pod.state != PodState::Running || pod.generation != e.generation) break;
      const NodeId node = *pod.node;
      state_.finish(e.target);
      watch_idle(node, now);
      cluster_changed = true;
      break;
    }
    case EventType::NodeFail: {
      const std::string& name = input_.node_events[e.target].target;
      auto node = state_.find_node(name);
      if (!node || !state_.node(*node).alive) throw InputError("node-events: no live node named '" + name + "'");
      for (PodId p : state_.fail_node(*node, now)) queue_.add(p);
      break;
    }
    case EventType::NodeAdd:
      watch_idle(state_.add_node(e.target, now), now);
      metrics_.on_node_added();
      cluster_changed = true;
      break;
    case EventType::SchedulingCycle:
      pending_cycles_.erase(now);  // the scheduling pass after this batch does the work
      break;
    case EventType::NodeIdleCheck: {
      // The node generation changes on every bind and release, so an unchanged generation
      // means the node stayed empty for the whole idle period.
      --idle_checks_queued_;
      const Node& node = state_.node(e.target);
      if (node.alive && node.pods.empty() && node.generation == e.generation &&
          state_.alive_node_count() > input_.cluster.autoscaler.min_nodes) {
        state_.remove_node(e.target, now);
        metrics_.on_node_removed();
      }
      break;
    }
    case EventType::AutoscalerTick:
      tick_pending_ = false;
      if (autoscale(now)) queue_.activate_waiting();  // retried in this instant's pass
      break;
  }
}

void Simulator::watch_idle(NodeId node, SimTime now) {
  if (!input_.cluster.autoscaler.enabled || !state_.node(node).pods.empty()) return;
  events_.push(now + input_.cluster.autoscaler.idle_ms, EventType::NodeIdleCheck, node, state_.node(node).generation);
  ++idle_checks_queued_;
}

bool Simulator::autoscale(SimTime now) {
  const AutoscalerConfig& cfg = input_.cluster.autoscaler;
  const std::uint32_t alive = state_.alive_node_count();
  std::uint32_t cap = cfg.max_nodes > alive ? cfg.max_nodes - alive : 0;
  const auto& types = state_.types();
  // Group waiting pods by the node types they could land on and plan each group over only
  // those types, so a pod no type can host (selector, taint) buys nothing.
  std::map<std::vector<std::uint32_t>, std::vector<Resources>> groups;
  for (PodId p : queue_.waiting()) {
    const Pod& pod = state_.pod(p);
    // A pod in backoff may already fit where churn freed room; do not buy for it.
    // shortcut: scans every node per waiting pod; fine at autoscaler fleet sizes (hundreds).
    const Framework::ForPod plugins = scheduler_->framework().for_pod(pod);
    bool fits_now = false;
    for (NodeId n = 0; n < state_.node_count() && !fits_now; ++n) fits_now = plugins.passes(state_, pod, n);
    if (fits_now) continue;
    std::vector<std::uint32_t> hosts;
    for (std::uint32_t t = 0; t < types.size(); ++t) {
      if (type_can_host(types[t], pod)) hosts.push_back(t);
    }
    if (!hosts.empty()) groups[hosts].push_back(pod.requests);
  }
  bool added = false;
  for (const auto& [hosts, pending] : groups) {
    std::vector<NodeType> subset;
    for (std::uint32_t t : hosts) subset.push_back(types[t]);
    const ScaleUpPlan plan = plan_scale_up(subset, pending, strategy_.autoscaler, strategy_.dp, cap);
    if (plan.dp_fallback) metrics_.on_dp_fallback();
    for (std::uint32_t i = 0; i < plan.add_per_type.size(); ++i) {
      for (std::uint32_t k = 0; k < plan.add_per_type[i]; ++k) {
        watch_idle(state_.add_node(hosts[i], now), now);  // no provisioning delay
        metrics_.on_node_added();
        added = true;
        --cap;
      }
    }
  }
  return added;
}

void Simulator::scheduling_pass(SimTime now) {
  const std::vector<PodId> ready = queue_.pop_ready(now);
  if (ready.empty()) return;
  const std::vector<ScheduleResult> results = scheduler_->schedule_batch(ready, now);
  bool requeued = false;
  for (std::size_t i = 0; i < ready.size(); ++i) {
    const PodId p = ready[i];
    const ScheduleResult& r = results[i];
    if (r.dp_fallback) metrics_.on_dp_fallback();
    if (!r.preempted.empty()) {
      metrics_.on_preemption(r.preempted.size());
      for (PodId victim : r.preempted) queue_.add(victim);
      requeued = true;
    }
    if (!r.node) {
      queue_.mark_unschedulable(p);
      continue;
    }
    const Pod& pod = state_.pod(p);
    events_.push(now + pod.duration_ms, EventType::PodFinish, p, pod.generation);
    if (!first_bind_recorded_[p]) {
      first_bind_recorded_[p] = true;
      metrics_.on_pod_bound_first_time(now - pod.arrival_ms);
    }
  }
  // Preempted pods went back to the active queue; give them a pass at this same instant so
  // they are not stranded when no later event exists.
  if (requeued) schedule_cycle_at(now);
  // Pods still do not fit: ask the autoscaler. Ticks are armed only by a pass that ran and
  // a tick that adds nothing does not re-arm itself, so an impossible pod cannot loop forever.
  if (input_.cluster.autoscaler.enabled && queue_.unschedulable_count() > 0 && !tick_pending_) {
    tick_pending_ = true;
    events_.push(now + input_.cluster.autoscaler.tick_ms, EventType::AutoscalerTick, 0);
  }
}

void Simulator::schedule_cycle_at(SimTime when) {
  if (pending_cycles_.insert(when).second) events_.push(when, EventType::SchedulingCycle, 0);
}

void Simulator::sample_until(SimTime now) {
  constexpr SimTime kMaxTimelineRows = 1'000'000;
  while (next_sample_ <= now) {
    if (next_sample_ / strategy_.timeline_interval_ms >= kMaxTimelineRows) {
      throw InputError("timeline would exceed 1,000,000 rows; raise timeline_interval_ms or rebase the trace");
    }
    metrics_.add_timeline_row(snapshot(next_sample_));
    next_sample_ += strategy_.timeline_interval_ms;
  }
}

TimelineRow Simulator::snapshot(SimTime at) const {
  const Resources used = state_.total_allocated();
  const Resources cap = state_.total_allocatable();
  return TimelineRow{at,
                     state_.alive_node_count(),
                     ratio(used.cpu_m, cap.cpu_m),
                     ratio(used.mem_mib, cap.mem_mib),
                     queue_.pending_count(),
                     state_.running_pod_count()};
}

}  // namespace ksim
