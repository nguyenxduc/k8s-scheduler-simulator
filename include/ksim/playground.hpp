#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
#include "ksim/explain.hpp"
#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ksim {

enum class Origin { Local, Live };

// One scheduling attempt on a playground pod.
struct Attempt {
  std::int64_t wall_ms = 0;  // wall clock, ms since the Unix epoch
  std::string strategy;
  Explanation explanation;   // exactly what was applied
};

// The interactive cluster behind the web UI. Pods have no duration: they run until deleted,
// and time never advances. Every public method takes one internal mutex, so HTTP handlers
// can call it from several threads. Bad input throws InputError.
class Playground {
 public:
  static constexpr std::size_t kMaxHistory = 20;

  // `base` supplies node types and prices; nodes from initial_count are Local.
  Playground(ClusterConfig base, StrategyConfig strategy);

  std::uint64_t version() const;  // +1 on every successful mutation
  nlohmann::json state_json() const;

  NodeId add_local_node(const NodeSpec& spec, std::optional<std::int64_t> hourly_cost_cents);
  NodeId add_local_node_of_type(const std::string& type_name);
  void remove_local_node(const std::string& name);  // its pods go back to pending
  void set_node_price(const std::string& name, std::optional<std::int64_t> cents);  // nullopt = unpriced

  PodId add_local_pod(Pod pod, std::string name);
  void remove_local_pod(PodId id);  // retire

  Explanation schedule(PodId id);  // explain, apply preemption and bind if chosen, record an Attempt
  Explanation explain(PodId id) const;
  std::vector<Attempt> history(PodId id) const;  // oldest first, at most kMaxHistory

  // Running pods stay where they are; only later decisions use the new strategy.
  void set_strategy(StrategyConfig strategy);
  void reset_local();  // retire local pods, remove local nodes

  nlohmann::json export_snapshot() const;
  void import_snapshot(const nlohmann::json& snapshot);  // replaces everything; atomic
  void import_kubectl(const nlohmann::json& list);       // adds to what is there; atomic

 private:
  struct NodeMeta {
    Origin origin = Origin::Local;
    std::optional<std::int64_t> price;
  };
  struct PodMeta {
    Origin origin = Origin::Local;
    std::string name;
    std::deque<Attempt> history;
  };

  void rebuild_scheduler(StrategyConfig strategy);
  std::optional<NodeId> alive_node(const std::string& name) const;
  NodeId require_local_node(const std::string& name) const;
  PodId require_pod(PodId id) const;  // exists and not retired
  NodeId add_node_locked(const NodeSpec& spec, std::optional<std::int64_t> price);
  PodId add_pod_locked(Pod pod, std::string name);
  void clear_locked();  // forget everything; keeps strategy and base

  mutable std::mutex mu_;
  ClusterConfig base_;
  StrategyConfig strategy_;
  std::unique_ptr<ClusterState> state_;
  std::unique_ptr<NodeSearch> search_;
  std::unique_ptr<Scheduler> sched_;
  std::vector<NodeMeta> node_meta_;  // indexed by NodeId
  std::vector<PodMeta> pod_meta_;    // indexed by PodId
  std::uint64_t version_ = 0;
};

}  // namespace ksim
