#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
#include "ksim/explain.hpp"
#include "ksim/kube_mapping.hpp"
#include "ksim/kube_sink.hpp"
#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ksim {

enum class Origin { Local, Live };

// One scheduling attempt on a playground pod.
struct Attempt {
  std::int64_t wall_ms = 0;  // wall clock, ms since the Unix epoch
  std::string strategy;
  Explanation explanation;   // exactly what was applied
};

// What ksim (kube-default, default weights, live objects only) predicted for a live pod first
// seen Pending, against the node the real scheduler chose.
struct Prediction {
  std::string pod_uid;
  std::string pod_name;        // "namespace/name" when the prediction was made, for display
  std::string predicted_node;  // empty when ksim found no feasible node
  std::int64_t predicted_score = 0;
  std::optional<std::string> real_node;
  std::optional<std::int64_t> real_node_score;  // ksim's score for real_node at prediction time; nullopt if infeasible or unscored
};

struct Agreement {
  std::size_t decided = 0;  // predictions with a real node, since sync started
  std::size_t exact = 0;    // real node == predicted node
  std::size_t tie = 0;      // real node's ksim score == predicted score
};

// The interactive cluster behind the web UI. Pods have no duration: they run until deleted,
// and time never advances. Every public method takes one internal mutex, so HTTP handlers
// can call it from several threads. Bad input throws InputError.
class Playground : public KubeSink {
 public:
  static constexpr std::size_t kMaxHistory = 20;
  static constexpr std::size_t kMaxDisagreements = 500;  // decided predictions kept for display

  // `base` supplies node types and prices; nodes from initial_count are Local.
  Playground(ClusterConfig base, StrategyConfig strategy);

  std::uint64_t version() const;  // +1 on every mutation that changed something
  nlohmann::json state_json() const;
  // For display: nullopt for a removed node or a retired pod.
  std::optional<std::string> node_name(NodeId id) const;
  std::optional<std::string> pod_name(PodId id) const;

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
  void reset_local();  // retire local pods, remove local nodes; live objects stay

  nlohmann::json export_snapshot() const;
  void import_snapshot(const nlohmann::json& snapshot);  // replaces everything; atomic
  void import_kubectl(const nlohmann::json& list);       // adds to what is there; atomic

  // Live objects, fed by KubeSync. Identity is the Kubernetes uid. Sync wins: live nodes may be
  // over-committed (live pods are force-bound), local pods give way newest first, a live node
  // takes over the name of a local node. Each call takes the lock and bumps version if anything
  // changed (a status-only update changes nothing ksim models).
  void live_upsert_node(const KubeNode& node) override;
  void live_delete_node(const std::string& uid) override;  // unknown uid: no-op
  void live_upsert_pod(const KubePod& pod) override;       // Succeeded/Failed phase -> delete
  void live_delete_pod(const std::string& uid) override;   // unknown uid: no-op
  // Relist of one kind: reconciles it by uid (a uid missing from the list is deleted), leaving
  // the other kind alone. Pods first seen Pending are predicted in list order. An object that
  // fails the checks is skipped (its old copy, if any, stays); returns why each was skipped.
  std::vector<std::string> live_replace_nodes(const std::vector<KubeNode>& nodes) override;
  std::vector<std::string> live_replace_pods(const std::vector<KubePod>& pods) override;
  std::vector<std::string> live_replace_all(const KubeList& list);  // nodes, then pods, under one lock
  void live_clear() override;  // on sync stop: drops every live object and prediction; always bumps version

  // Undecided predictions and the last kMaxDisagreements disagreements, sorted by pod uid.
  std::vector<Prediction> predictions() const;
  std::vector<Prediction> disagreements() const;  // decided, real node != predicted; newest first
  Agreement agreement() const;  // counts every decided prediction, kept or not
  void set_sync_connected(bool connected) override;  // import_snapshot refuses while true

  // nullopt when both the playground state and the live mirror are consistent.
  std::optional<std::string> check_invariants() const;

 private:
  struct NodeMeta {
    Origin origin = Origin::Local;
    std::optional<std::int64_t> price;
    std::string uid;  // live only
  };
  struct PodMeta {
    Origin origin = Origin::Local;
    std::string name;
    std::vector<Attempt> history;  // not a deque: an empty one allocates nothing
    std::string uid;  // live only
  };
  struct LiveNode {
    NodeId main = 0;    // in state_
    NodeId mirror = 0;  // in mirror_
  };
  struct LivePod {
    PodId main = 0;
    PodId mirror = 0;
    std::optional<std::string> node_name;  // the real binding
  };
  struct PredictionRecord {
    Prediction p;
    std::vector<std::pair<NodeId, std::int64_t>> scored;  // mirror node -> total, ascending
  };

  void rebuild_scheduler(StrategyConfig strategy);
  std::optional<NodeId> alive_node(const std::string& name) const;
  NodeId require_local_node(const std::string& name) const;
  PodId require_pod(PodId id) const;  // exists and not retired
  NodeId add_node_locked(const NodeSpec& spec, std::optional<std::int64_t> price);
  PodId add_pod_locked(Pod pod, std::string name);
  void clear_locked();  // forget everything; keeps strategy and base
  void retire_pod(PodId id);  // retire in state_ and free its meta
  void reset_mirror();
  NodeId track_node(NodeId id, NodeMeta meta);
  std::vector<PodId> drop_node(NodeId id);  // fail_node + name index; returns the released pods
  void make_room(NodeId node, Resources need);  // unbind local pods, newest first, until need fits
  // These four return whether anything changed.
  bool upsert_node_locked(const KubeNode& kn);
  bool remove_live_node(const std::string& uid);
  bool upsert_pod_locked(const KubePod& kp);
  bool remove_live_pod(const std::string& uid);
  LivePod new_live_pod(const std::string& uid, const KubePod& kp);  // pending pod in both states
  void unwait(const std::string& uid, const LivePod& lp);
  void place_live_pod(const std::string& uid);  // bind to its real node in both states, or wait for it
  void predict(const std::string& uid);
  // Both add why each skipped object was skipped to `skipped`, and return whether anything changed.
  bool replace_nodes_locked(const std::vector<KubeNode>& nodes, std::vector<std::string>& skipped);
  bool replace_pods_locked(const std::vector<KubePod>& pods, std::vector<std::string>& skipped);
  void record_real_node(const std::string& uid, const std::string& node);

  mutable std::mutex mu_;
  ClusterConfig base_;
  StrategyConfig strategy_;
  std::unique_ptr<ClusterState> state_;
  std::unique_ptr<NodeSearch> search_;
  std::unique_ptr<Scheduler> sched_;
  std::vector<NodeMeta> node_meta_;  // indexed by NodeId
  std::vector<PodMeta> pod_meta_;    // indexed by PodId
  std::unordered_map<std::string, NodeId> node_by_name_;  // alive nodes of state_
  std::uint64_t version_ = 0;

  // Live objects only, for predictions (spec rule 1).
  std::unique_ptr<ClusterState> mirror_;
  std::unique_ptr<NodeSearch> mirror_search_;
  std::unique_ptr<Scheduler> mirror_sched_;
  std::unordered_map<std::string, NodeId> mirror_by_name_;  // alive nodes of mirror_
  std::unordered_map<std::string, LiveNode> live_nodes_;    // by uid
  std::unordered_map<std::string, LivePod> live_pods_;      // by uid
  std::unordered_map<std::string, std::set<std::string>> waiting_;  // node name -> uids of live pods naming it
  std::unordered_map<std::string, PredictionRecord> predictions_;  // undecided only, by pod uid
  std::deque<Prediction> disagreements_;  // oldest first, at most kMaxDisagreements
  Agreement agreement_;
  bool sync_connected_ = false;
};

}  // namespace ksim
