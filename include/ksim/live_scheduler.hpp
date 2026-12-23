#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
#include "ksim/kube_sink.hpp"
#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"
#include "ksim/scheduling_queue.hpp"
#include "ksim/task_pool.hpp"
#include "ksim/telemetry.hpp"
#include "ksim/thread_pool.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace httplib {
class Client;
}

namespace ksim {

struct BindRequest {
  std::string ns, pod, uid;
  std::string node;
};

struct BindResult {
  bool ok = false;
  std::string error;  // why not
};

// Posts bindings through `kubectl proxy`. bind() may be called from any number of threads.
class KubeBinder {
 public:
  explicit KubeBinder(const std::string& proxy_url);  // see parse_proxy_url()
  ~KubeBinder();
  BindResult bind(const BindRequest& request);

 private:
  std::string host_;
  int port_ = 0;
  std::mutex mu_;
  std::vector<std::unique_ptr<httplib::Client>> idle_;  // kept-alive connections, at most one per caller
};

struct LiveSchedulerOptions {
  std::string scheduler_name = "cpp-scheduler";
  StrategyConfig strategy;  // preemption is ignored: evicting is not something ksim does to a real cluster
  std::uint32_t bind_workers = 4;
};

// Places the pending pods of a real cluster that name this scheduler.
//
// One thread owns the cluster state. Everything else (the two watch threads, the bind workers)
// only appends to an inbox, which the owner swaps out under a short lock and applies between
// decisions. The filter and score workers read the state while the owner waits for them, so
// they need no lock.
//
// A chosen pod is bound in memory at once ("assumed") and the network call goes to a worker, so
// the next decision already sees the node as taken and never waits for the API server.
class LiveScheduler : public KubeSink {
 public:
  using BindFn = std::function<BindResult(const BindRequest&)>;  // called from the bind workers

  LiveScheduler(LiveSchedulerOptions options, BindFn bind, JsonLog& log);
  ~LiveScheduler() override;  // stop()
  LiveScheduler(const LiveScheduler&) = delete;
  LiveScheduler& operator=(const LiveScheduler&) = delete;

  void start();
  // Stops deciding, then lets queued bindings finish; those not started within `drain` are
  // dropped (the pods stay pending in the cluster). Returns how many were. Idempotent.
  std::size_t stop(std::chrono::milliseconds drain = std::chrono::seconds(5));

  std::string metrics_text() const;  // Prometheus text format; any thread
  std::optional<std::string> check_invariants() const;  // only after stop()

  // KubeSink. Each call only queues an event, so nothing is ever reported as skipped here: an
  // object the state refuses is logged.
  std::vector<std::string> live_replace_nodes(const std::vector<KubeNode>& nodes) override;
  std::vector<std::string> live_replace_pods(const std::vector<KubePod>& pods) override;
  void live_upsert_node(const KubeNode& node) override;
  void live_upsert_pod(const KubePod& pod) override;
  void live_delete_node(const std::string& uid) override;
  void live_delete_pod(const std::string& uid) override;
  void live_clear() override {}  // sync only stops when the scheduler does
  void set_sync_connected(bool) override {}

 private:
  struct LivePod {
    PodId id = 0;                            // in state_; changes when the pod's spec does
    std::string ns, name;
    std::optional<std::string> node_name;    // bound there, says the API server
    std::optional<std::string> assumed;      // bound there, say we; the API server has not confirmed it
    bool ours = false;                       // names this scheduler and is not being deleted
    bool queued = false;                     // handed to queue_
    bool reported = false;                   // its failure to find a node is in the log
    std::vector<std::string> unsupported;    // see KubePod
  };

  void post(std::function<void()> event);
  void loop();
  bool apply_inbox();  // false once stop() was called
  SimTime now() const;
  void update_gauges(std::size_t in_hand);

  // Everything below runs on the owner thread only.
  void decide(PodId id);
  void bound(const BindRequest& request, const BindResult& result);
  void upsert_node(const KubeNode& node);
  void delete_node(const std::string& uid);
  void upsert_pod(const KubePod& pod);
  void delete_pod(const std::string& uid);
  void settle(const std::string& uid, LivePod& pod);  // makes state_ and queue_ match what is known of the pod
  bool wants_node(const LivePod& pod) const;

  const LiveSchedulerOptions opt_;
  const BindFn bind_;
  JsonLog& log_;
  const std::chrono::steady_clock::time_point epoch_ = std::chrono::steady_clock::now();

  // Owner thread only (and stop(), once that thread has exited).
  ClusterState state_{std::vector<NodeType>{}};
  std::unique_ptr<NodeSearch> search_;
  ThreadPool scorers_;
  Scheduler scheduler_;
  SchedulingQueue queue_;
  std::unordered_map<std::string, NodeId> node_by_uid_;
  std::unordered_map<std::string, std::string> node_uid_by_name_;
  std::unordered_map<std::string, LivePod> pods_;                   // by uid
  std::vector<std::string> uid_of_;                                 // by PodId
  std::unordered_map<std::string, std::set<std::string>> waiting_;  // unknown node -> uids of the pods on it
  std::set<std::string> held_back_;                                 // our pending pods with an unsupported rule, by uid

  mutable std::mutex mu_;  // guards inbox_ and stopping_
  std::condition_variable cv_;
  std::vector<std::function<void()>> inbox_;
  bool stopping_ = false;

  // Metrics: written by their one owner, read by any thread.
  std::atomic<std::uint64_t> scheduled_{0}, unschedulable_{0}, bind_ok_{0}, bind_failed_{0}, bind_dropped_{0};
  std::atomic<std::size_t> pending_active_{0}, pending_backoff_{0}, pending_unschedulable_{0}, pending_unsupported_{0}, nodes_{0};
  DurationHistogram decision_time_, bind_time_;

  TaskPool binders_;
  std::thread owner_;
};

}  // namespace ksim
