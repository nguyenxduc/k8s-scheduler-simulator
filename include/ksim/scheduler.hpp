#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
#include "ksim/explain.hpp"
#include "ksim/framework.hpp"
#include "ksim/node_search.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ksim {

class ThreadPool;  // parallel filter/score (optional)

struct ScheduleResult {
  std::optional<NodeId> node;     // set when the pod was bound
  std::vector<PodId> preempted;   // pods evicted to make room
  bool dp_fallback = false;       // DP preemption fell back to greedy
};

// kube-default scoring without the explanation strings: what explain() reports as `chosen` and
// as (node, total) for every feasible, scored node, ascending id.
struct ScoredNodes {
  std::optional<NodeId> chosen;
  std::vector<std::pair<NodeId, std::int64_t>> totals;
};

// One scheduling decision per pod, in kube-scheduler's order:
// find feasible nodes (NodeSearch + filters) -> score -> pick -> bind.
class Scheduler {
 public:
  Scheduler(ClusterState& state, StrategyConfig config, NodeSearch& search, ThreadPool* pool = nullptr);

  // Starts as default_framework(); add your own plugins before the first decision.
  Framework& framework() { return framework_; }
  const Framework& framework() const { return framework_; }

  ScheduleResult schedule_one(PodId pod, SimTime now);  // binds on success
  // Result i belongs to input pod i.
  std::vector<ScheduleResult> schedule_batch(std::span<const PodId> pods, SimTime now);

  // What schedule_one would decide for `pod` right now, with every filter and score behind it.
  // Read-only: `chosen` and `preemption` come from the same code decide() runs.
  Explanation explain(PodId pod) const;
  // kube-default only (whatever the placement) and no preemption; same code as schedule_one.
  ScoredNodes feasible_totals(PodId pod) const;

  // Called with the wall-clock duration of every schedule_one decision.
  void set_decision_observer(std::function<void(std::chrono::nanoseconds)> observer) {
    observer_ = std::move(observer);
  }

 private:
  ScheduleResult decide(PodId pod, SimTime now);
  std::optional<PreemptionPlan> plan_for(const Pod& pod, bool& dp_fallback) const;
  std::size_t sample_limit() const;
  std::optional<NodeId> select_node(const Pod& pod) const;
  // Fills `totals` (if given) with every scored node, ascending id.
  std::optional<NodeId> select_scored(const Pod& pod, std::vector<std::pair<NodeId, std::int64_t>>* totals = nullptr) const;
  std::optional<NodeId> select_first_fit(const Pod& pod) const;
  std::optional<NodeId> select_best_fit(const Pod& pod) const;

  ClusterState& state_;
  StrategyConfig config_;
  NodeSearch& search_;
  ThreadPool* pool_;
  Framework framework_;
  std::function<void(std::chrono::nanoseconds)> observer_;
};

}  // namespace ksim
