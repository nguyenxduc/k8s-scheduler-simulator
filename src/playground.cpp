#include "ksim/playground.hpp"

#include "ksim/kube_mapping.hpp"

#include <algorithm>
#include <chrono>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ksim {
namespace {

using json = nlohmann::json;

constexpr int kSnapshotFormat = 1;

[[noreturn]] void fail(const std::string& message) { throw InputError(message); }

const char* origin_name(Origin o) { return o == Origin::Local ? "local" : "live"; }

// ---- validation of values that reach the engine ----

void check_resources(Resources r, const std::string& what) {
  auto ok = [](std::int64_t v) { return v >= 0 && v <= kMaxResource; };
  if (!ok(r.cpu_m) || !ok(r.mem_mib) || !ok(r.gpu)) fail(what + ": cpu_m, mem_mib and gpu must be between 0 and " + std::to_string(kMaxResource));
}

void check_price(std::optional<std::int64_t> cents) {
  if (cents && (*cents < 0 || *cents > kMaxResource)) fail("hourly_cost_cents must be between 0 and " + std::to_string(kMaxResource));
}

void check_spec(const NodeSpec& spec) {
  if (spec.name.empty()) fail("node name must not be empty");
  check_resources(spec.allocatable, "node '" + spec.name + "'");
}

void check_pod(const Pod& pod) {
  check_resources(pod.requests, "pod requests");
  if (pod.anti_affinity && pod.anti_affinity->topology_key != "hostname" && pod.anti_affinity->topology_key != "zone")
    fail("anti_affinity topology_key must be 'hostname' or 'zone'");
}

// ---- JSON out ----

json resources_json(Resources r) { return {{"cpu_m", r.cpu_m}, {"mem_mib", r.mem_mib}, {"gpu", r.gpu}}; }

json kv_list_json(const std::vector<KeyValue>& kvs) {
  json a = json::array();
  for (const KeyValue& kv : kvs) a.push_back({{"key", kv.key}, {"value", kv.value}});
  return a;
}

json strategy_json(const StrategyConfig& s) {
  return {{"name", s.name},
          {"placement", s.placement},
          {"search", s.search},
          {"sample_percent", s.sample_percent},
          {"score_weights",
           {{"least_allocated", s.score_weights.least_allocated},
            {"most_allocated", s.score_weights.most_allocated},
            {"balanced_allocation", s.score_weights.balanced_allocation},
            {"node_affinity", s.score_weights.node_affinity}}},
          {"preemption", s.preemption},
          {"autoscaler", s.autoscaler},
          {"dp",
           {{"preempt_cpu_unit_m", s.dp.preempt_cpu_unit_m},
            {"preempt_mem_unit_mib", s.dp.preempt_mem_unit_mib},
            {"autoscale_cpu_unit_m", s.dp.autoscale_cpu_unit_m},
            {"autoscale_mem_unit_mib", s.dp.autoscale_mem_unit_mib},
            {"max_cells", s.dp.max_cells}}},
          {"backoff", {{"initial_ms", s.backoff.initial_ms}, {"max_ms", s.backoff.max_ms}}},
          {"threads", s.threads},
          {"seed", s.seed},
          {"timeline_interval_ms", s.timeline_interval_ms}};
}

json node_common_json(const Node& n, const std::optional<std::int64_t>& price) {
  return {{"name", n.name},
          {"allocatable", resources_json(n.allocatable)},
          {"max_pods", n.max_pods},
          {"labels", n.labels},
          {"taints", kv_list_json(n.taints)},
          {"schedulable", n.schedulable},
          {"hourly_cost_cents", price ? json(*price) : json(nullptr)}};
}

json pod_common_json(const Pod& p, const std::string& name, const ClusterState& state) {
  json aff = nullptr;
  if (p.anti_affinity) {
    aff = {{"topology_key", p.anti_affinity->topology_key}, {"key", p.anti_affinity->match.key}, {"value", p.anti_affinity->match.value}};
  }
  return {{"name", name},
          {"requests", resources_json(p.requests)},
          {"priority", p.priority},
          {"labels", p.labels},
          {"node_selector", p.node_selector},
          {"node_affinity", format_node_affinity(p.node_affinity)},
          {"tolerations", kv_list_json(p.tolerations)},
          {"anti_affinity", aff},
          {"evictable", p.evictable},
          {"node", p.node ? json(state.node(*p.node).name) : json(nullptr)}};
}

// ---- JSON in: every shape and range is checked, nothing here throws a raw nlohmann error ----

const json& member(const json& obj, const char* key, std::string_view where) {
  if (!obj.is_object()) fail(std::string(where) + " must be an object");
  const auto it = obj.find(key);
  if (it == obj.end()) fail(std::string(where) + ": missing field '" + key + "'");
  return *it;
}

std::int64_t as_int(const json& j, const std::string& what, std::int64_t lo, std::int64_t hi) {
  if (!j.is_number_integer()) fail(what + " must be an integer");
  if (j.is_number_unsigned() && j.get<std::uint64_t>() > static_cast<std::uint64_t>(hi)) fail(what + " is out of range");
  const std::int64_t v = j.get<std::int64_t>();
  if (v < lo || v > hi) fail(what + " is out of range");
  return v;
}

std::string as_string(const json& j, const std::string& what) {
  if (!j.is_string()) fail(what + " must be a string");
  return j.get<std::string>();
}

bool as_bool(const json& j, const std::string& what) {
  if (!j.is_boolean()) fail(what + " must be true or false");
  return j.get<bool>();
}

Labels as_labels(const json& j, const std::string& what) {
  if (!j.is_object()) fail(what + " must be an object of strings");
  Labels out;
  for (const auto& [k, v] : j.items()) out[k] = as_string(v, what + "." + k);
  return out;
}

std::vector<KeyValue> as_kv_list(const json& j, const std::string& what) {
  if (!j.is_array()) fail(what + " must be an array");
  std::vector<KeyValue> out;
  for (const json& e : j) out.push_back({as_string(member(e, "key", what), what + ".key"), as_string(member(e, "value", what), what + ".value")});
  return out;
}

Resources as_resources(const json& j, const std::string& what) {
  Resources r{as_int(member(j, "cpu_m", what), what + ".cpu_m", 0, kMaxResource), as_int(member(j, "mem_mib", what), what + ".mem_mib", 0, kMaxResource)};
  if (const auto g = j.find("gpu"); g != j.end()) r.gpu = as_int(*g, what + ".gpu", 0, kMaxResource);  // absent in older snapshots
  return r;
}

struct NodeIn {
  NodeSpec spec;
  std::optional<std::int64_t> price;
};

struct PodIn {
  Pod pod;
  std::string name;
  std::optional<std::string> node;
};

NodeIn parse_node(const json& j) {
  NodeIn n;
  n.spec.name = as_string(member(j, "name", "node"), "node.name");
  if (n.spec.name.empty()) fail("node name must not be empty");
  const std::string where = "node '" + n.spec.name + "'";
  n.spec.allocatable = as_resources(member(j, "allocatable", where), where + ".allocatable");
  n.spec.labels = as_labels(member(j, "labels", where), where + ".labels");
  n.spec.taints = as_kv_list(member(j, "taints", where), where + ".taints");
  n.spec.schedulable = as_bool(member(j, "schedulable", where), where + ".schedulable");
  if (const auto m = j.find("max_pods"); m != j.end()) n.spec.max_pods = as_int(*m, where + ".max_pods", 0, kMaxResource);
  const json& price = member(j, "hourly_cost_cents", where);
  if (!price.is_null()) n.price = as_int(price, where + ".hourly_cost_cents", 0, kMaxResource);
  return n;
}

PodIn parse_pod(const json& j) {
  PodIn p;
  p.name = as_string(member(j, "name", "pod"), "pod.name");
  const std::string where = "pod '" + p.name + "'";
  p.pod.requests = as_resources(member(j, "requests", where), where + ".requests");
  p.pod.priority = static_cast<std::int32_t>(as_int(member(j, "priority", where), where + ".priority", INT32_MIN, INT32_MAX));
  p.pod.labels = as_labels(member(j, "labels", where), where + ".labels");
  p.pod.node_selector = as_labels(member(j, "node_selector", where), where + ".node_selector");
  if (const auto a = j.find("node_affinity"); a != j.end()) {  // absent in older snapshots
    p.pod.node_affinity = parse_node_affinity(as_string(*a, where + ".node_affinity"), where + ": ");
  }
  p.pod.tolerations = as_kv_list(member(j, "tolerations", where), where + ".tolerations");
  p.pod.evictable = as_bool(member(j, "evictable", where), where + ".evictable");
  const json& aff = member(j, "anti_affinity", where);
  if (!aff.is_null()) {
    const std::string w = where + ".anti_affinity";
    p.pod.anti_affinity = AntiAffinity{as_string(member(aff, "topology_key", w), w + ".topology_key"),
                                       {as_string(member(aff, "key", w), w + ".key"), as_string(member(aff, "value", w), w + ".value")}};
  }
  check_pod(p.pod);
  const json& node = member(j, "node", where);
  if (!node.is_null()) p.node = as_string(node, where + ".node");
  return p;
}

// Fields a live pod update can change that matter to scheduling.
bool same_spec(const Pod& a, const Pod& b) {
  return a.requests == b.requests && a.priority == b.priority && a.labels == b.labels && a.node_selector == b.node_selector &&
         a.node_affinity == b.node_affinity && a.tolerations == b.tolerations && a.anti_affinity == b.anti_affinity;
}

// Node fields a live node update can change.
bool same_node(const Node& n, const NodeSpec& s) {
  return n.allocatable == s.allocatable && n.labels == s.labels && n.taints == s.taints && n.schedulable == s.schedulable &&
         n.max_pods == s.max_pods;
}

// Total for `node` in an ascending (node, total) list, if it was scored.
std::optional<std::int64_t> total_on(const std::vector<std::pair<NodeId, std::int64_t>>& scored, NodeId node) {
  const auto it = std::lower_bound(scored.begin(), scored.end(), node, [](const auto& e, NodeId id) { return e.first < id; });
  if (it == scored.end() || it->first != node) return std::nullopt;
  return it->second;
}

std::int64_t wall_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

Playground::Playground(ClusterConfig base, StrategyConfig strategy) : base_(std::move(base)) {
  clear_locked();
  rebuild_scheduler(std::move(strategy));
  reset_mirror();
  for (std::uint32_t t = 0; t < base_.node_types.size(); ++t) {
    for (std::uint32_t i = 0; i < base_.node_types[t].initial_count; ++i) {
      track_node(state_->add_node(t, 0), {Origin::Local, base_.node_types[t].hourly_cost_cents, {}});
    }
  }
}

void Playground::clear_locked() {
  state_ = std::make_unique<ClusterState>(base_.node_types);
  node_meta_.clear();
  pod_meta_.clear();
  node_by_name_.clear();
  if (sched_) rebuild_scheduler(strategy_);  // the new state needs a new search and scheduler
}

void Playground::rebuild_scheduler(StrategyConfig strategy) {
  std::unique_ptr<NodeSearch> search;
  try {
    search = make_node_search(strategy.search, *state_);
  } catch (const std::invalid_argument& e) {
    fail(e.what());
  }
  auto sched = std::make_unique<Scheduler>(*state_, strategy, *search);
  state_->set_node_listener([s = search.get()](NodeId n) { s->update(n); });
  sched_ = std::move(sched);  // the old scheduler goes first: it points at the old search
  search_ = std::move(search);
  strategy_ = std::move(strategy);
}

void Playground::reset_mirror() {
  StrategyConfig s;  // kube-default with default weights, whatever the playground strategy is
  s.name = "kube-default";
  s.preemption = "none";  // every mirror pod is live, and live pods are never victims
  mirror_sched_.reset();
  mirror_search_.reset();
  mirror_ = std::make_unique<ClusterState>(std::vector<NodeType>{});
  mirror_search_ = make_node_search(s.search, *mirror_);
  mirror_->set_node_listener([x = mirror_search_.get()](NodeId n) { x->update(n); });
  mirror_sched_ = std::make_unique<Scheduler>(*mirror_, s, *mirror_search_);
  mirror_by_name_.clear();
}

std::optional<NodeId> Playground::alive_node(const std::string& name) const {
  const auto it = node_by_name_.find(name);
  if (it == node_by_name_.end()) return std::nullopt;
  return it->second;
}

void Playground::retire_pod(PodId id) {
  state_->retire(id);
  PodMeta freed;
  freed.origin = pod_meta_[id].origin;
  std::swap(pod_meta_[id], freed);  // swap, not assign: assigning a short string keeps the old buffer
}

NodeId Playground::track_node(NodeId id, NodeMeta meta) {
  node_meta_.push_back(std::move(meta));
  node_by_name_[state_->node(id).name] = id;
  return id;
}

std::vector<PodId> Playground::drop_node(NodeId id) {
  node_by_name_.erase(state_->node(id).name);
  return state_->fail_node(id, 0);
}

void Playground::make_room(NodeId node, Resources need) {
  while (!fits_in(need, state_->free(node))) {
    std::optional<PodId> newest;
    for (PodId p : state_->node(node).pods) {
      if (pod_meta_[p].origin == Origin::Local && (!newest || p > *newest)) newest = p;
    }
    if (!newest) return;  // only live pods left: sync wins and the node stays over-committed
    state_->unbind(*newest);
  }
}

NodeId Playground::require_local_node(const std::string& name) const {
  const auto id = alive_node(name);
  if (!id) throw NotFound("node '" + name + "' not found");
  if (node_meta_[*id].origin == Origin::Live) fail("node '" + name + "' is live; it is read-only");
  return *id;
}

PodId Playground::require_pod(PodId id) const {
  if (id >= state_->pod_count() || state_->pod(id).state == PodState::Succeeded) throw NotFound("pod " + std::to_string(id) + " not found");
  return id;
}

NodeId Playground::add_node_locked(const NodeSpec& spec, std::optional<std::int64_t> price) {
  check_spec(spec);
  check_price(price);
  if (alive_node(spec.name)) fail("node '" + spec.name + "' already exists");
  return track_node(state_->add_node(spec, 0), {Origin::Local, price, {}});
}

PodId Playground::add_pod_locked(Pod pod, std::string name) {
  check_pod(pod);
  // Playground pods run until deleted: drop any trace-style timing and runtime state.
  pod.arrival_ms = 0;
  pod.duration_ms = 0;
  pod.state = PodState::Pending;
  pod.node.reset();
  pod.generation = 0;
  pod.first_bind_ms.reset();
  const PodId id = state_->add_pod(std::move(pod));
  pod_meta_.push_back({Origin::Local, std::move(name), {}, {}});
  return id;
}

std::uint64_t Playground::version() const {
  std::lock_guard lock(mu_);
  return version_;
}

std::optional<std::string> Playground::node_name(NodeId id) const {
  std::lock_guard lock(mu_);
  if (id >= state_->node_count() || !state_->node(id).alive) return std::nullopt;
  return state_->node(id).name;
}

std::optional<std::string> Playground::pod_name(PodId id) const {
  std::lock_guard lock(mu_);
  if (id >= state_->pod_count() || state_->pod(id).state == PodState::Succeeded) return std::nullopt;
  return pod_meta_[id].name;
}

json Playground::state_json() const {
  std::lock_guard lock(mu_);
  json nodes = json::array();
  for (NodeId n = 0; n < state_->node_count(); ++n) {
    const Node& node = state_->node(n);
    if (!node.alive) continue;
    json j = node_common_json(node, node_meta_[n].price);
    j["id"] = n;
    j["origin"] = origin_name(node_meta_[n].origin);
    j["allocated"] = resources_json(node.allocated);
    nodes.push_back(std::move(j));
  }
  json pods = json::array();
  for (PodId p = 0; p < state_->pod_count(); ++p) {
    const Pod& pod = state_->pod(p);
    if (pod.state == PodState::Succeeded) continue;
    json j = pod_common_json(pod, pod_meta_[p].name, *state_);
    j["id"] = p;
    j["origin"] = origin_name(pod_meta_[p].origin);
    j["state"] = pod.state == PodState::Running ? "running" : "pending";
    json waiting = nullptr;  // a live pod bound to a node ksim has not seen
    if (pod_meta_[p].origin == Origin::Live && pod.state == PodState::Pending) {
      const auto& node_name = live_pods_.at(pod_meta_[p].uid).node_name;
      if (node_name) waiting = *node_name;
    }
    j["waiting_for_node"] = std::move(waiting);
    pods.push_back(std::move(j));
  }
  json types = json::array();
  for (const NodeType& t : base_.node_types) {
    types.push_back({{"name", t.name}, {"allocatable", resources_json(t.allocatable)}, {"hourly_cost_cents", t.hourly_cost_cents}});
  }
  return {{"version", version_}, {"strategy", strategy_json(strategy_)}, {"node_types", std::move(types)}, {"nodes", std::move(nodes)}, {"pods", std::move(pods)}};
}

NodeId Playground::add_local_node(const NodeSpec& spec, std::optional<std::int64_t> hourly_cost_cents) {
  std::lock_guard lock(mu_);
  const NodeId id = add_node_locked(spec, hourly_cost_cents);
  ++version_;
  return id;
}

NodeId Playground::add_local_node_of_type(const std::string& type_name) {
  std::lock_guard lock(mu_);
  const auto it = std::find_if(base_.node_types.begin(), base_.node_types.end(), [&](const NodeType& t) { return t.name == type_name; });
  if (it == base_.node_types.end()) fail("unknown node type '" + type_name + "'");
  // ClusterState names the node "<type>-<id>" and does not check for a clash.
  const std::string name = type_name + "-" + std::to_string(state_->node_count());
  if (alive_node(name)) fail("node '" + name + "' already exists");
  const NodeId id = track_node(state_->add_node(static_cast<std::uint32_t>(it - base_.node_types.begin()), 0), {Origin::Local, it->hourly_cost_cents, {}});
  ++version_;
  return id;
}

void Playground::remove_local_node(const std::string& name) {
  std::lock_guard lock(mu_);
  drop_node(require_local_node(name));  // its pods go back to pending
  ++version_;
}

void Playground::set_node_price(const std::string& name, std::optional<std::int64_t> cents) {
  std::lock_guard lock(mu_);
  // Price is the one editable field on a live node too (spec rule 4): no origin check here.
  const auto found = alive_node(name);
  if (!found) throw NotFound("node '" + name + "' not found");
  const NodeId id = *found;
  check_price(cents);
  node_meta_[id].price = cents;
  ++version_;
}

PodId Playground::add_local_pod(Pod pod, std::string name) {
  std::lock_guard lock(mu_);
  const PodId id = add_pod_locked(std::move(pod), std::move(name));
  ++version_;
  return id;
}

void Playground::remove_local_pod(PodId id) {
  std::lock_guard lock(mu_);
  require_pod(id);
  if (pod_meta_[id].origin == Origin::Live) fail("pod " + std::to_string(id) + " is live; it is read-only");
  retire_pod(id);
  ++version_;
}

Explanation Playground::explain(PodId id) const {
  std::lock_guard lock(mu_);
  require_pod(id);
  if (state_->pod(id).state != PodState::Pending) fail("pod " + std::to_string(id) + " is already running");
  return sched_->explain(id);
}

Explanation Playground::schedule(PodId id) {
  std::lock_guard lock(mu_);
  require_pod(id);
  if (pod_meta_[id].origin == Origin::Live) fail("pod " + std::to_string(id) + " is live; only the real scheduler binds it");
  if (state_->pod(id).state != PodState::Pending) fail("pod " + std::to_string(id) + " is already running");
  Explanation ex = sched_->explain(id);  // the decision schedule_one would make, and the record of it
  if (ex.chosen) {
    if (ex.preemption) {
      for (PodId victim : ex.preemption->victims) state_->unbind(victim);
    }
    state_->bind(id, *ex.chosen, 0);
  }
  std::vector<Attempt>& hist = pod_meta_[id].history;
  hist.push_back({wall_ms(), strategy_.name, ex});
  if (hist.size() > kMaxHistory) hist.erase(hist.begin());
  ++version_;
  return ex;
}

std::vector<Attempt> Playground::history(PodId id) const {
  std::lock_guard lock(mu_);
  require_pod(id);
  const auto& h = pod_meta_[id].history;
  return {h.begin(), h.end()};
}

void Playground::set_strategy(StrategyConfig strategy) {
  std::lock_guard lock(mu_);
  rebuild_scheduler(std::move(strategy));
  ++version_;
}

void Playground::reset_local() {
  std::lock_guard lock(mu_);
  for (PodId p = 0; p < state_->pod_count(); ++p) {
    if (state_->pod(p).state != PodState::Succeeded && pod_meta_[p].origin == Origin::Local) retire_pod(p);
  }
  for (NodeId n = 0; n < state_->node_count(); ++n) {
    if (state_->node(n).alive && node_meta_[n].origin == Origin::Local) drop_node(n);
  }
  ++version_;
}

json Playground::export_snapshot() const {
  std::lock_guard lock(mu_);
  json nodes = json::array();
  for (NodeId n = 0; n < state_->node_count(); ++n) {
    if (state_->node(n).alive) nodes.push_back(node_common_json(state_->node(n), node_meta_[n].price));
  }
  json pods = json::array();
  for (PodId p = 0; p < state_->pod_count(); ++p) {
    if (state_->pod(p).state != PodState::Succeeded) pods.push_back(pod_common_json(state_->pod(p), pod_meta_[p].name, *state_));
  }
  return {{"format_version", kSnapshotFormat}, {"strategy", strategy_json(strategy_)}, {"nodes", std::move(nodes)}, {"pods", std::move(pods)}};
}

void Playground::import_snapshot(const json& snapshot) {
  std::lock_guard lock(mu_);
  // Import swaps in a fresh state; refusing beats losing live objects or colliding with their names.
  if (sync_connected_) fail("sync is connected; disconnect it before importing a snapshot");
  if (!live_nodes_.empty() || !live_pods_.empty()) fail("disconnect sync and clear live objects first");
  // Parse and check everything first; the live state is touched only once nothing can fail.
  StrategyConfig strategy;
  std::vector<NodeIn> nodes;
  std::vector<PodIn> pods;
  try {
    if (as_int(member(snapshot, "format_version", "snapshot"), "format_version", 0, INT32_MAX) != kSnapshotFormat)
      fail("unsupported snapshot format_version (expected " + std::to_string(kSnapshotFormat) + ")");
    const json& s = member(snapshot, "strategy", "snapshot");
    if (!s.is_object()) fail("snapshot strategy must be an object");
    strategy = parse_strategy_config(s.dump(), "snapshot strategy");
    const json& jn = member(snapshot, "nodes", "snapshot");
    const json& jp = member(snapshot, "pods", "snapshot");
    if (!jn.is_array() || !jp.is_array()) fail("snapshot nodes and pods must be arrays");

    std::unordered_map<std::string, std::size_t> index;
    for (const json& e : jn) {
      NodeIn n = parse_node(e);
      if (!index.emplace(n.spec.name, nodes.size()).second) fail("duplicate node name '" + n.spec.name + "'");
      nodes.push_back(std::move(n));
    }
    for (const json& e : jp) {
      PodIn p = parse_pod(e);
      if (p.node && !index.contains(*p.node)) fail("pod '" + p.name + "' is bound to unknown node '" + *p.node + "'");
      pods.push_back(std::move(p));
    }
  } catch (const json::exception& e) {
    fail(std::string("bad snapshot: ") + e.what());
  }

  clear_locked();
  rebuild_scheduler(std::move(strategy));
  for (const NodeIn& n : nodes) add_node_locked(n.spec, n.price);
  for (PodIn& p : pods) {
    const PodId id = add_pod_locked(p.pod, p.name);
    if (!p.node) continue;
    const NodeId node = *alive_node(*p.node);
    // A pod that no longer fits (e.g. exported from an over-committed live node) stays pending.
    if (fits_in(state_->pod(id).requests, state_->free(node))) state_->bind(id, node, 0);
  }
  ++version_;
}

void Playground::import_kubectl(const json& list) {
  std::lock_guard lock(mu_);
  KubeList kl;
  try {
    kl = map_list(list);
  } catch (const json::exception& e) {
    fail(std::string("bad kubectl list: ") + e.what());
  }
  std::set<std::string> names;
  for (const KubeNode& n : kl.nodes) {
    check_spec(n.spec);
    if (alive_node(n.spec.name) || !names.insert(n.spec.name).second) fail("node '" + n.spec.name + "' already exists");
  }
  std::vector<const KubePod*> pods;
  for (const KubePod& p : kl.pods) {
    if (p.phase == "Succeeded" || p.phase == "Failed") continue;  // they hold no resources
    check_pod(p.pod);
    pods.push_back(&p);
  }

  for (const KubeNode& n : kl.nodes) add_node_locked(n.spec, std::nullopt);
  for (const KubePod* p : pods) {
    const PodId id = add_pod_locked(p->pod, p->ns.empty() ? p->name : p->ns + "/" + p->name);
    if (!p->node_name) continue;
    const auto node = alive_node(*p->node_name);
    // A pod that does not fit (or whose node is unknown) stays pending.
    if (node && fits_in(state_->pod(id).requests, state_->free(*node))) state_->bind(id, *node, 0);
  }
  ++version_;
}

// ---- live objects ----

bool Playground::upsert_node_locked(const KubeNode& kn) {
  NodeSpec spec = kn.spec;
  spec.allow_overcommit = true;  // live pods are force-bound; never turned off again
  if (const auto it = live_nodes_.find(kn.uid); it != live_nodes_.end()) {
    const Node& old = state_->node(it->second.main);
    if (old.name == spec.name) {
      if (same_node(old, spec)) return false;  // a status-only update
      state_->update_node(it->second.main, spec);
      mirror_->update_node(it->second.mirror, spec);
      make_room(it->second.main, {});  // a shrunk node sheds local pods until it fits
      return true;
    }
    remove_live_node(kn.uid);  // renamed: delete + add
  }
  if (const auto taken = alive_node(spec.name)) {  // sync wins the name
    if (node_meta_[*taken].origin == Origin::Live) {
      remove_live_node(node_meta_[*taken].uid);
    } else {
      drop_node(*taken);  // its local pods go back to pending
    }
  }
  const NodeId main = track_node(state_->add_node(spec, 0), {Origin::Live, std::nullopt, kn.uid});
  const NodeId mirror = mirror_->add_node(spec, 0);
  mirror_by_name_[spec.name] = mirror;
  live_nodes_[kn.uid] = {main, mirror};
  if (const auto w = waiting_.find(spec.name); w != waiting_.end()) {
    const std::set<std::string> uids = std::move(w->second);
    waiting_.erase(w);
    for (const std::string& uid : uids) place_live_pod(uid);
  }
  return true;
}

bool Playground::remove_live_node(const std::string& uid) {
  const auto it = live_nodes_.find(uid);
  if (it == live_nodes_.end()) return false;
  const LiveNode ln = it->second;
  live_nodes_.erase(it);
  const std::string name = state_->node(ln.main).name;
  for (PodId p : drop_node(ln.main)) {
    // Kubernetes deletes them too; until sync says so (or the node returns) they wait.
    if (pod_meta_[p].origin == Origin::Live) waiting_[name].insert(pod_meta_[p].uid);
  }
  mirror_by_name_.erase(name);
  mirror_->fail_node(ln.mirror, 0);
  return true;
}

Playground::LivePod Playground::new_live_pod(const std::string& uid, const KubePod& kp) {
  Pod pod = kp.pod;
  pod.evictable = false;  // sync would put a victim straight back (spec rule 2)
  LivePod lp;
  lp.main = add_pod_locked(std::move(pod), kp.ns.empty() ? kp.name : kp.ns + "/" + kp.name);
  pod_meta_[lp.main].origin = Origin::Live;
  pod_meta_[lp.main].uid = uid;
  lp.mirror = mirror_->add_pod(state_->pod(lp.main));
  return lp;
}

void Playground::unwait(const std::string& uid, const LivePod& lp) {
  if (!lp.node_name) return;
  const auto w = waiting_.find(*lp.node_name);
  if (w == waiting_.end()) return;
  w->second.erase(uid);
  if (w->second.empty()) waiting_.erase(w);
}

bool Playground::upsert_pod_locked(const KubePod& kp) {
  if (kp.phase == "Succeeded" || kp.phase == "Failed") return remove_live_pod(kp.uid);  // they hold no resources
  const auto it = live_pods_.find(kp.uid);
  if (it == live_pods_.end()) {
    LivePod lp = new_live_pod(kp.uid, kp);
    lp.node_name = kp.node_name;
    live_pods_.emplace(kp.uid, std::move(lp));
    if (kp.node_name) {
      place_live_pod(kp.uid);
    } else {
      predict(kp.uid);  // once, when first seen Pending (spec rule 1)
    }
    return true;
  }
  LivePod& lp = it->second;
  const bool same = same_spec(state_->pod(lp.main), kp.pod);
  if (same && lp.node_name == kp.node_name) return false;  // a status-only change
  unwait(kp.uid, lp);
  if (same) {
    if (state_->pod(lp.main).state == PodState::Running) state_->unbind(lp.main);
    if (mirror_->pod(lp.mirror).state == PodState::Running) mirror_->unbind(lp.mirror);  // a tentative binding gives way
  } else {
    // The engine cannot resize a pod in place: replace it (a tentative binding is dropped, not re-predicted).
    retire_pod(lp.main);
    mirror_->retire(lp.mirror);
    const LivePod fresh = new_live_pod(kp.uid, kp);
    lp.main = fresh.main;
    lp.mirror = fresh.mirror;
  }
  if (kp.node_name && !lp.node_name) record_real_node(kp.uid, *kp.node_name);
  lp.node_name = kp.node_name;
  if (lp.node_name) place_live_pod(kp.uid);
  return true;
}

bool Playground::remove_live_pod(const std::string& uid) {
  const auto it = live_pods_.find(uid);
  if (it == live_pods_.end()) return false;
  unwait(uid, it->second);
  retire_pod(it->second.main);
  mirror_->retire(it->second.mirror);  // drops a tentative binding too
  live_pods_.erase(it);
  predictions_.erase(uid);  // never decided
  return true;
}

void Playground::place_live_pod(const std::string& uid) {
  const LivePod& lp = live_pods_.at(uid);
  const std::string& name = *lp.node_name;
  const auto node = alive_node(name);
  if (!node || node_meta_[*node].origin != Origin::Live) {
    waiting_[name].insert(uid);
    return;
  }
  make_room(*node, state_->pod(lp.main).requests);  // local pods give way, newest first
  state_->bind(lp.main, *node, 0, /*force=*/true);
  mirror_->bind(lp.mirror, mirror_by_name_.at(name), 0, /*force=*/true);
}

void Playground::predict(const std::string& uid) {
  const PodId pod = live_pods_.at(uid).mirror;
  ScoredNodes s = mirror_sched_->feasible_totals(pod);  // explain() without its strings: bursts are large
  PredictionRecord r;
  r.p.pod_uid = uid;
  r.p.pod_name = pod_meta_[live_pods_.at(uid).main].name;
  r.scored = std::move(s.totals);  // ascending node id
  if (s.chosen) {
    r.p.predicted_score = total_on(r.scored, *s.chosen).value_or(0);
    r.p.predicted_node = mirror_->node(*s.chosen).name;
    mirror_->bind(pod, *s.chosen, 0);  // tentative, so the rest of a burst spreads
  }
  predictions_[uid] = std::move(r);
}

void Playground::record_real_node(const std::string& uid, const std::string& node) {
  const auto it = predictions_.find(uid);
  if (it == predictions_.end()) return;
  Prediction p = std::move(it->second.p);
  p.real_node = node;
  if (const auto m = mirror_by_name_.find(node); m != mirror_by_name_.end()) p.real_node_score = total_on(it->second.scored, m->second);
  predictions_.erase(it);  // decided: only the counts, and the last disagreements, are kept
  ++agreement_.decided;
  if (p.real_node_score == p.predicted_score) ++agreement_.tie;
  if (node == p.predicted_node) {
    ++agreement_.exact;
    return;
  }
  disagreements_.push_back(std::move(p));
  if (disagreements_.size() > kMaxDisagreements) disagreements_.pop_front();
}

void Playground::live_upsert_node(const KubeNode& node) {
  std::lock_guard lock(mu_);
  check_spec(node.spec);
  if (upsert_node_locked(node)) ++version_;
}

void Playground::live_delete_node(const std::string& uid) {
  std::lock_guard lock(mu_);
  if (remove_live_node(uid)) ++version_;
}

void Playground::live_upsert_pod(const KubePod& pod) {
  std::lock_guard lock(mu_);
  check_pod(pod.pod);
  if (upsert_pod_locked(pod)) ++version_;
}

void Playground::live_delete_pod(const std::string& uid) {
  std::lock_guard lock(mu_);
  if (remove_live_pod(uid)) ++version_;
}

bool Playground::replace_nodes_locked(const std::vector<KubeNode>& nodes, std::vector<std::string>& skipped) {
  std::unordered_set<std::string> uids;
  std::vector<const KubeNode*> good;
  for (const KubeNode& n : nodes) {
    uids.insert(n.uid);  // a skipped one keeps its old copy, as on the watch path
    try {
      check_spec(n.spec);
      good.push_back(&n);
    } catch (const InputError& e) {
      skipped.push_back("node '" + n.spec.name + "' skipped: " + e.what());
    }
  }
  std::vector<std::string> gone;
  for (const auto& [uid, ln] : live_nodes_) {
    if (!uids.contains(uid)) gone.push_back(uid);
  }
  bool changed = false;
  for (const std::string& uid : gone) changed = remove_live_node(uid) || changed;
  for (const KubeNode* n : good) changed = upsert_node_locked(*n) || changed;
  return changed;
}

bool Playground::replace_pods_locked(const std::vector<KubePod>& pods, std::vector<std::string>& skipped) {
  std::unordered_set<std::string> uids;
  std::vector<const KubePod*> good;
  for (const KubePod& p : pods) {
    uids.insert(p.uid);  // a skipped one keeps its old copy, as on the watch path
    try {
      check_pod(p.pod);
      good.push_back(&p);
    } catch (const InputError& e) {
      skipped.push_back("pod '" + (p.ns.empty() ? p.name : p.ns + "/" + p.name) + "' skipped: " + e.what());
    }
  }
  std::vector<std::string> gone;
  for (const auto& [uid, lp] : live_pods_) {
    if (!uids.contains(uid)) gone.push_back(uid);
  }
  bool changed = false;
  for (const std::string& uid : gone) changed = remove_live_pod(uid) || changed;
  for (const KubePod* p : good) changed = upsert_pod_locked(*p) || changed;  // list order is arrival order for predictions
  return changed;
}

std::vector<std::string> Playground::live_replace_nodes(const std::vector<KubeNode>& nodes) {
  std::lock_guard lock(mu_);
  std::vector<std::string> skipped;
  if (replace_nodes_locked(nodes, skipped)) ++version_;
  return skipped;
}

std::vector<std::string> Playground::live_replace_pods(const std::vector<KubePod>& pods) {
  std::lock_guard lock(mu_);
  std::vector<std::string> skipped;
  if (replace_pods_locked(pods, skipped)) ++version_;
  return skipped;
}

std::vector<std::string> Playground::live_replace_all(const KubeList& list) {
  std::lock_guard lock(mu_);
  std::vector<std::string> skipped;
  const bool nodes = replace_nodes_locked(list.nodes, skipped);
  if (replace_pods_locked(list.pods, skipped) || nodes) ++version_;
  return skipped;
}

void Playground::live_clear() {
  std::lock_guard lock(mu_);
  for (const auto& [uid, lp] : live_pods_) retire_pod(lp.main);
  for (const auto& [uid, ln] : live_nodes_) drop_node(ln.main);  // local pods on them go back to pending
  live_pods_.clear();
  live_nodes_.clear();
  waiting_.clear();
  predictions_.clear();
  disagreements_.clear();
  agreement_ = {};
  reset_mirror();
  ++version_;  // always: it runs once per sync stop, and the UI must see the sync go away even if nothing loaded
}

std::vector<Prediction> Playground::predictions() const {
  std::lock_guard lock(mu_);
  std::vector<Prediction> out(disagreements_.begin(), disagreements_.end());
  out.reserve(out.size() + predictions_.size());
  for (const auto& [uid, r] : predictions_) out.push_back(r.p);
  std::sort(out.begin(), out.end(), [](const Prediction& a, const Prediction& b) { return a.pod_uid < b.pod_uid; });
  return out;
}

std::vector<Prediction> Playground::disagreements() const {
  std::lock_guard lock(mu_);
  return {disagreements_.rbegin(), disagreements_.rend()};
}

Agreement Playground::agreement() const {
  std::lock_guard lock(mu_);
  return agreement_;
}

void Playground::set_sync_connected(bool connected) {
  std::lock_guard lock(mu_);
  sync_connected_ = connected;
}

std::optional<std::string> Playground::check_invariants() const {
  std::lock_guard lock(mu_);
  if (auto e = state_->check_invariants()) return "playground: " + *e;
  if (auto e = mirror_->check_invariants()) return "mirror: " + *e;
  return std::nullopt;
}

}  // namespace ksim
