#include "ksim/live_scheduler.hpp"

#include "ksim/kube_sync.hpp"

#include <httplib.h>

#include <algorithm>
#include <exception>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace ksim {
namespace {

using json = nlohmann::json;

StrategyConfig without_preemption(StrategyConfig s) {
  s.preemption = "none";
  return s;
}

// The API server explains a refusal in the `message` of a Status object.
std::string refusal(const httplib::Response& res) {
  std::string why = "HTTP " + std::to_string(res.status);
  const json body = json::parse(res.body, nullptr, false);
  if (body.is_object() && body.contains("message") && body["message"].is_string()) why += ": " + body["message"].get<std::string>();
  return why;
}

}  // namespace

// ---- KubeBinder ----

KubeBinder::KubeBinder(const std::string& proxy_url) {
  const ProxyAddress proxy = parse_proxy_url(proxy_url);
  host_ = proxy.host;
  port_ = proxy.port;
}

KubeBinder::~KubeBinder() = default;

BindResult KubeBinder::bind(const BindRequest& r) {
  std::unique_ptr<httplib::Client> client;
  {
    std::lock_guard lock(mu_);
    if (!idle_.empty()) {
      client = std::move(idle_.back());
      idle_.pop_back();
    }
  }
  if (!client) {
    client = std::make_unique<httplib::Client>(host_, port_);
    client->set_keep_alive(true);
    client->set_connection_timeout(5);
    client->set_read_timeout(5);
    client->set_write_timeout(5);
  }
  // The uid is a precondition: a pod deleted and recreated under the same name is refused, not bound.
  const json body = {{"apiVersion", "v1"},
                     {"kind", "Binding"},
                     {"metadata", {{"name", r.pod}, {"uid", r.uid}}},
                     {"target", {{"apiVersion", "v1"}, {"kind", "Node"}, {"name", r.node}}}};
  const std::string path =
      "/api/v1/namespaces/" + httplib::encode_uri_component(r.ns) + "/pods/" + httplib::encode_uri_component(r.pod) + "/binding";
  const auto res = client->Post(path, body.dump(), "application/json");
  if (!res) return {false, httplib::to_string(res.error())};  // and drop the connection
  {
    std::lock_guard lock(mu_);
    idle_.push_back(std::move(client));
  }
  if (res->status == 200 || res->status == 201) return {true, ""};
  return {false, refusal(*res)};
}

// ---- LiveScheduler: lifecycle ----

LiveScheduler::LiveScheduler(LiveSchedulerOptions options, BindFn bind, JsonLog& log)
    : opt_(std::move(options)),
      bind_(std::move(bind)),
      log_(log),
      search_(make_node_search(opt_.strategy.search, state_)),
      scorers_(opt_.strategy.threads),
      scheduler_(state_, without_preemption(opt_.strategy), *search_, &scorers_),
      queue_(state_, opt_.strategy.backoff),
      decision_time_({1e-5, 2.5e-5, 5e-5, 1e-4, 2.5e-4, 5e-4, 1e-3, 2.5e-3, 5e-3, 1e-2, 0.1}),
      bind_time_({1e-3, 2.5e-3, 5e-3, 1e-2, 2.5e-2, 5e-2, 0.1, 0.25, 0.5, 1, 5}),
      binders_(opt_.bind_workers) {
  state_.set_node_listener([this](NodeId n) { search_->update(n); });
  scheduler_.set_decision_observer([this](std::chrono::nanoseconds d) { decision_time_.observe(d); });
}

LiveScheduler::~LiveScheduler() { stop(); }

void LiveScheduler::start() { owner_ = std::thread(&LiveScheduler::loop, this); }

std::size_t LiveScheduler::stop(std::chrono::milliseconds drain) {
  {
    std::lock_guard lock(mu_);
    if (stopping_) return 0;
    stopping_ = true;
  }
  cv_.notify_all();
  if (owner_.joinable()) owner_.join();
  const std::size_t dropped = binders_.shutdown(drain);
  bind_dropped_ += dropped;
  apply_inbox();  // the last results; this thread is the owner now
  return dropped;
}

SimTime LiveScheduler::now() const {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - epoch_).count();
}

void LiveScheduler::post(std::function<void()> event) {
  {
    std::lock_guard lock(mu_);
    inbox_.push_back(std::move(event));
  }
  cv_.notify_all();
}

bool LiveScheduler::apply_inbox() {
  std::vector<std::function<void()>> events;
  bool stopping = false;
  {
    std::lock_guard lock(mu_);
    events.swap(inbox_);
    stopping = stopping_;
  }
  for (const auto& event : events) {
    try {
      event();
    } catch (const std::exception& e) {
      log_.warn("cluster event refused", {{"error", e.what()}});
    }
  }
  return !stopping;
}

void LiveScheduler::loop() {
  for (;;) {
    if (queue_.active_count() == 0) {
      std::unique_lock lock(mu_);
      const auto woken = [this] { return stopping_ || !inbox_.empty(); };
      if (const auto next = queue_.next_backoff_ready()) cv_.wait_until(lock, epoch_ + std::chrono::milliseconds(*next), woken);
      else cv_.wait(lock, woken);
    }
    if (!apply_inbox()) return;
    // shortcut: a pod that arrives while a batch is being placed waits for the next batch, even
    // with a higher priority; pop one pod at a time if batches ever take longer than a second.
    const std::vector<PodId> batch = queue_.pop_ready(now());
    for (std::size_t i = 0; i < batch.size(); ++i) {
      update_gauges(batch.size() - i);
      decide(batch[i]);
      if (!apply_inbox()) return;
    }
    update_gauges(0);
  }
}

void LiveScheduler::update_gauges(std::size_t in_hand) {
  pending_active_ = queue_.active_count() + in_hand;
  pending_backoff_ = queue_.backoff_count();
  pending_unschedulable_ = queue_.unschedulable_count();
  pending_unsupported_ = held_back_.size();
  nodes_ = state_.alive_node_count();
}

// ---- decisions and bindings ----

bool LiveScheduler::wants_node(const LivePod& pod) const {
  return pod.ours && !pod.node_name && !pod.assumed && pod.unsupported.empty();
}

void LiveScheduler::decide(PodId id) {
  const std::string& uid = uid_of_[id];
  const auto it = pods_.find(uid);
  // An event applied since the pod left the queue may have deleted, replaced or placed it.
  if (it == pods_.end() || it->second.id != id || !wants_node(it->second)) return;
  LivePod& pod = it->second;
  const ScheduleResult result = scheduler_.schedule_one(id, now());
  if (!result.node) {
    ++unschedulable_;
    queue_.mark_unschedulable(id);
    if (!pod.reported) log_.info("no node fits", {{"pod", pod.ns + "/" + pod.name}});
    pod.reported = true;
    return;
  }
  ++scheduled_;
  pod.assumed = state_.node(*result.node).name;
  pod.queued = false;
  binders_.submit([this, request = BindRequest{pod.ns, pod.name, uid, *pod.assumed}] {
    const auto start = std::chrono::steady_clock::now();
    BindResult outcome;
    try {
      outcome = bind_(request);
    } catch (const std::exception& e) {
      outcome = {false, e.what()};
    }
    bind_time_.observe(std::chrono::steady_clock::now() - start);
    ++(outcome.ok ? bind_ok_ : bind_failed_);
    post([this, request, outcome] { bound(request, outcome); });
  });
}

void LiveScheduler::bound(const BindRequest& request, const BindResult& result) {
  const std::string name = request.ns + "/" + request.pod;
  if (result.ok) {  // the pod stays assumed until the watch confirms it
    log_.info("bound", {{"pod", name}, {"node", request.node}});
    return;
  }
  log_.warn("binding failed", {{"pod", name}, {"node", request.node}, {"error", result.error}});
  const auto it = pods_.find(request.uid);
  if (it == pods_.end() || !it->second.assumed) return;  // deleted, or the watch says where it runs
  LivePod& pod = it->second;
  pod.assumed.reset();
  if (wants_node(pod)) {
    queue_.retry_later(pod.id, now());
    pod.queued = true;
  }
  settle(request.uid, pod);  // gives the node its room back
}

// ---- cluster events ----

void LiveScheduler::settle(const std::string& uid, LivePod& pod) {
  const std::optional<std::string>& target = pod.node_name ? pod.node_name : pod.assumed;
  const Pod& p = state_.pod(pod.id);
  if (p.state == PodState::Running && (!target || state_.node(*p.node).name != *target)) {
    state_.unbind(pod.id);
    queue_.on_cluster_change(now());
  }
  if (target && p.state == PodState::Pending) {
    if (const auto node = node_uid_by_name_.find(*target); node != node_uid_by_name_.end()) {
      state_.bind(pod.id, node_by_uid_.at(node->second), now(), /*force=*/true);  // the kubelet decides, not our fit check
    } else {
      waiting_[*target].insert(uid);
    }
  }
  if (wants_node(pod)) {
    if (!pod.queued) queue_.add(pod.id);
    pod.queued = true;
  } else if (pod.queued || pod.node_name) {
    queue_.remove(pod.id);
    pod.queued = false;
  }
  if (!pod.ours || pod.node_name || pod.unsupported.empty()) {
    held_back_.erase(uid);
  } else if (held_back_.insert(uid).second) {
    log_.warn("left pending: ksim does not model these rules", {{"pod", pod.ns + "/" + pod.name}, {"rules", pod.unsupported}});
  }
}

void LiveScheduler::upsert_pod(const KubePod& kp) {
  if (kp.phase == "Succeeded" || kp.phase == "Failed") return delete_pod(kp.uid);  // they hold no resources
  const auto [it, fresh] = pods_.try_emplace(kp.uid);
  LivePod& pod = it->second;
  const bool ours = kp.scheduler_name == opt_.scheduler_name && !kp.deleting;
  const bool same = !fresh && same_spec(state_.pod(pod.id), kp.pod);
  if (same && pod.node_name == kp.node_name && pod.ours == ours && pod.unsupported == kp.unsupported) return;  // status only
  if (!same) {
    // The engine cannot change a pod in place: replace it. settle() puts it back where it was.
    // shortcut: ClusterState never reuses ids, so a retired pod keeps ~200 bytes for the life of
    // the process; compact the state if a scheduler ever has to outlive millions of pods.
    Pod p = kp.pod;
    p.arrival_ms = fresh ? now() : state_.pod(pod.id).arrival_ms;
    if (!fresh) {
      queue_.remove(pod.id);
      state_.retire(pod.id);
      queue_.on_cluster_change(now());
    }
    pod.id = state_.add_pod(std::move(p));
    pod.queued = false;
    uid_of_.push_back(kp.uid);
  }
  pod.ns = kp.ns;
  pod.name = kp.name;
  pod.ours = ours;
  pod.unsupported = kp.unsupported;
  pod.node_name = kp.node_name;
  if (pod.node_name) pod.assumed.reset();  // confirmed, or placed elsewhere by someone else
  settle(kp.uid, pod);
}

void LiveScheduler::delete_pod(const std::string& uid) {
  const auto it = pods_.find(uid);
  if (it == pods_.end()) return;
  const LivePod& pod = it->second;
  const bool running = state_.pod(pod.id).state == PodState::Running;
  queue_.remove(pod.id);
  state_.retire(pod.id);
  held_back_.erase(uid);
  if (const auto& target = pod.node_name ? pod.node_name : pod.assumed; target && !running) {
    if (const auto w = waiting_.find(*target); w != waiting_.end()) {
      w->second.erase(uid);
      if (w->second.empty()) waiting_.erase(w);
    }
  }
  pods_.erase(it);
  if (running) queue_.on_cluster_change(now());
}

void LiveScheduler::upsert_node(const KubeNode& kn) {
  NodeSpec spec = kn.spec;
  spec.allow_overcommit = true;  // pods placed by others are bound as they are
  if (const auto it = node_by_uid_.find(kn.uid); it != node_by_uid_.end()) {
    if (same_node(state_.node(it->second), spec)) return;  // a heartbeat
    state_.update_node(it->second, spec);
  } else {
    if (const auto old = node_uid_by_name_.find(spec.name); old != node_uid_by_name_.end()) {
      delete_node(std::string(old->second));  // recreated under the same name; copied: the entry is erased
    }
    node_by_uid_[kn.uid] = state_.add_node(spec, now());
    node_uid_by_name_[spec.name] = kn.uid;
    if (auto w = waiting_.extract(spec.name)) {
      for (const std::string& uid : w.mapped()) {
        if (const auto pod = pods_.find(uid); pod != pods_.end()) settle(uid, pod->second);
      }
    }
  }
  queue_.on_cluster_change(now());
}

void LiveScheduler::delete_node(const std::string& uid) {
  const auto it = node_by_uid_.find(uid);
  if (it == node_by_uid_.end()) return;
  const NodeId node = it->second;
  node_by_uid_.erase(it);
  node_uid_by_name_.erase(state_.node(node).name);
  // Kubernetes deletes its pods too; until the watch says so (or the node returns) they wait.
  for (PodId p : state_.fail_node(node, now())) settle(uid_of_[p], pods_.at(uid_of_[p]));
}

// ---- KubeSink: any thread ----

std::vector<std::string> LiveScheduler::live_replace_nodes(const std::vector<KubeNode>& nodes) {
  post([this, nodes] {
    std::unordered_set<std::string> listed;
    for (const KubeNode& n : nodes) listed.insert(n.uid);
    std::vector<std::string> gone;
    for (const auto& entry : node_by_uid_) {
      if (!listed.contains(entry.first)) gone.push_back(entry.first);
    }
    for (const std::string& uid : gone) delete_node(uid);
    for (const KubeNode& n : nodes) upsert_node(n);
  });
  return {};
}

std::vector<std::string> LiveScheduler::live_replace_pods(const std::vector<KubePod>& pods) {
  post([this, pods] {
    std::unordered_set<std::string> listed;
    for (const KubePod& p : pods) listed.insert(p.uid);
    std::vector<std::string> gone;
    for (const auto& entry : pods_) {
      if (!listed.contains(entry.first)) gone.push_back(entry.first);
    }
    for (const std::string& uid : gone) delete_pod(uid);
    for (const KubePod& p : pods) upsert_pod(p);
  });
  return {};
}

void LiveScheduler::live_upsert_node(const KubeNode& node) {
  post([this, node] { upsert_node(node); });
}
void LiveScheduler::live_upsert_pod(const KubePod& pod) {
  post([this, pod] { upsert_pod(pod); });
}
void LiveScheduler::live_delete_node(const std::string& uid) {
  post([this, uid] { delete_node(uid); });
}
void LiveScheduler::live_delete_pod(const std::string& uid) {
  post([this, uid] { delete_pod(uid); });
}

// ---- metrics ----

std::optional<std::string> LiveScheduler::check_invariants() const { return state_.check_invariants(); }

std::string LiveScheduler::metrics_text() const {
  std::ostringstream out;
  const auto head = [&](const char* name, const char* type, const char* help) {
    out << "# HELP " << name << ' ' << help << "\n# TYPE " << name << ' ' << type << '\n';
  };
  const auto seconds = [](std::chrono::nanoseconds d) { return std::chrono::duration<double>(d).count(); };

  head("ksim_schedule_attempts_total", "counter", "Decisions, by whether a node was found.");
  out << "ksim_schedule_attempts_total{result=\"scheduled\"} " << scheduled_ << '\n';
  out << "ksim_schedule_attempts_total{result=\"unschedulable\"} " << unschedulable_ << '\n';
  head("ksim_scheduling_duration_seconds", "histogram", "Time to decide on one pod, without the binding.");
  decision_time_.write(out, "ksim_scheduling_duration_seconds");
  head("ksim_bind_requests_total", "counter", "Bindings, by outcome; dropped ones were never sent.");
  out << "ksim_bind_requests_total{result=\"ok\"} " << bind_ok_ << '\n';
  out << "ksim_bind_requests_total{result=\"error\"} " << bind_failed_ << '\n';
  out << "ksim_bind_requests_total{result=\"dropped\"} " << bind_dropped_ << '\n';
  head("ksim_bind_duration_seconds", "histogram", "Round trip of one binding request.");
  bind_time_.write(out, "ksim_bind_duration_seconds");
  head("ksim_bind_queue_depth", "gauge", "Bindings waiting for a free worker.");
  out << "ksim_bind_queue_depth " << binders_.queued() << '\n';
  head("ksim_pending_pods", "gauge", "Pods of this scheduler without a node; unsupported ones are left alone on purpose.");
  out << "ksim_pending_pods{queue=\"active\"} " << pending_active_ << '\n';
  out << "ksim_pending_pods{queue=\"backoff\"} " << pending_backoff_ << '\n';
  out << "ksim_pending_pods{queue=\"unschedulable\"} " << pending_unschedulable_ << '\n';
  out << "ksim_pending_pods{queue=\"unsupported\"} " << pending_unsupported_ << '\n';
  head("ksim_nodes", "gauge", "Nodes known from the watch.");
  out << "ksim_nodes " << nodes_ << '\n';
  head("ksim_worker_threads", "gauge", "Size of each worker pool.");
  out << "ksim_worker_threads{pool=\"score\"} " << scorers_.size() << '\n';
  out << "ksim_worker_threads{pool=\"bind\"} " << binders_.size() << '\n';
  head("ksim_worker_busy_seconds_total", "counter", "Thread time spent working; divide its rate by the threads for utilization.");
  out << "ksim_worker_busy_seconds_total{pool=\"score\"} " << seconds(scorers_.busy()) << '\n';
  out << "ksim_worker_busy_seconds_total{pool=\"bind\"} " << seconds(binders_.busy()) << '\n';
  return out.str();
}

}  // namespace ksim
