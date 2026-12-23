#include "ksim/config.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <type_traits>
#include <utility>

namespace ksim {

using nlohmann::json;

namespace {

[[noreturn]] void fail(std::string_view source, const std::string& reason) {
  throw InputError(std::string(source) + ":0: " + reason);
}

template <typename T>
T get_or(const json& obj, const char* key, T fallback, std::string_view source) {
  auto it = obj.find(key);
  if (it == obj.end()) return fallback;
  if constexpr (std::is_integral_v<T> && !std::is_same_v<T, bool>) {
    // nlohmann converts 1.9 to 1 and -1 to 4294967295 without a word; refuse both.
    const bool fits = it->is_number_unsigned()  ? std::in_range<T>(it->template get<std::uint64_t>())
                      : it->is_number_integer() ? std::in_range<T>(it->template get<std::int64_t>())
                                                : false;
    if (!fits) fail(source, std::string("field '") + key + "' must be an integer in range");
  }
  try {
    return it->get<T>();
  } catch (const json::exception&) {
    fail(source, std::string("field '") + key + "' has the wrong type");
  }
}

json parse_object(std::string_view text, std::string_view source) {
  json j;
  try {
    j = json::parse(text);
  } catch (const json::exception& e) {
    fail(source, std::string("invalid JSON: ") + e.what());
  }
  if (!j.is_object()) fail(source, "top level must be a JSON object");
  return j;
}

json object_or_empty(const json& obj, const char* key, std::string_view source) {
  auto it = obj.find(key);
  if (it == obj.end()) return json::object();
  if (!it->is_object()) fail(source, std::string("field '") + key + "' must be an object");
  return *it;
}

// A typo such as "placment" would otherwise be dropped silently and the default used.
void reject_unknown_keys(const json& obj, std::initializer_list<const char*> known, const std::string& where,
                         std::string_view source) {
  for (const auto& [key, value] : obj.items()) {
    if (std::none_of(known.begin(), known.end(), [&](const char* k) { return key == k; })) {
      fail(source, "unknown field '" + where + key + "'");
    }
  }
}

void require_one_of(const std::string& value, std::initializer_list<const char*> allowed, const char* field,
                    std::string_view source) {
  if (std::none_of(allowed.begin(), allowed.end(), [&](const char* a) { return value == a; })) {
    fail(source, std::string("unknown ") + field + " '" + value + "'");
  }
}

void require_positive(std::int64_t value, const char* field, std::string_view source) {
  if (value <= 0) fail(source, std::string("field '") + field + "' must be positive");
}

constexpr std::int64_t kMaxCount = 1'000'000;  // node counts and cents per hour

void require_at_most(std::int64_t value, std::int64_t cap, const char* field, std::string_view source) {
  if (value > cap) fail(source, std::string("field '") + field + "' must be at most " + std::to_string(cap));
}

std::string read_file(const std::filesystem::path& path) {
  if (std::filesystem::is_directory(path)) throw InputError(path.string() + ":0: is a directory, not a file");
  std::ifstream in(path, std::ios::binary);
  if (!in) throw InputError(path.string() + ":0: cannot open file");
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

KeyValue parse_key_value(std::string_view text, const std::string& where) {
  const auto eq = text.find('=');
  if (eq == std::string_view::npos || eq == 0) throw InputError(where + "expected key=value, got '" + std::string(text) + "'");
  return {std::string(text.substr(0, eq)), std::string(text.substr(eq + 1))};
}

ClusterConfig parse_cluster_config(std::string_view text, std::string_view source) {
  const json j = parse_object(text, source);
  ClusterConfig config;
  const json types = j.value("node_types", json::array());
  if (!types.is_array()) fail(source, "field 'node_types' must be an array");
  std::set<std::string> names;
  for (const json& t : types) {
    if (!t.is_object()) fail(source, "each node type must be an object");
    NodeType type;
    type.name = get_or<std::string>(t, "name", "", source);
    if (type.name.empty()) fail(source, "node type needs a 'name'");
    if (!names.insert(type.name).second) fail(source, "duplicate node type '" + type.name + "'");
    type.allocatable = {get_or<std::int64_t>(t, "cpu_m", 0, source), get_or<std::int64_t>(t, "mem_mib", 0, source),
                        get_or<std::int64_t>(t, "gpu", 0, source)};
    require_positive(type.allocatable.cpu_m, "cpu_m", source);
    require_positive(type.allocatable.mem_mib, "mem_mib", source);
    require_at_most(type.allocatable.cpu_m, kMaxResource, "cpu_m", source);
    require_at_most(type.allocatable.mem_mib, kMaxResource, "mem_mib", source);
    if (type.allocatable.gpu < 0) fail(source, "field 'gpu' must not be negative");
    require_at_most(type.allocatable.gpu, kMaxResource, "gpu", source);
    type.hourly_cost_cents = get_or<std::int64_t>(t, "hourly_cost_cents", 0, source);
    if (type.hourly_cost_cents < 0) fail(source, "field 'hourly_cost_cents' must not be negative");
    require_at_most(type.hourly_cost_cents, kMaxCount, "hourly_cost_cents", source);
    type.initial_count = get_or<std::uint32_t>(t, "initial_count", 0, source);
    require_at_most(type.initial_count, kMaxCount, "initial_count", source);
    type.labels = get_or<Labels>(t, "labels", {}, source);
    for (const auto& taint : get_or<std::vector<std::string>>(t, "taints", {}, source)) {
      type.taints.push_back(parse_key_value(taint, std::string(source) + ":0: taint: "));
    }
    type.zones = get_or<std::vector<std::string>>(t, "zones", {}, source);
    config.node_types.push_back(std::move(type));
  }
  const json a = object_or_empty(j, "autoscaler", source);
  config.autoscaler.enabled = get_or<bool>(a, "enabled", false, source);
  config.autoscaler.min_nodes = get_or<std::uint32_t>(a, "min_nodes", 0, source);
  config.autoscaler.max_nodes = get_or<std::uint32_t>(a, "max_nodes", 0, source);
  config.autoscaler.tick_ms = get_or<SimTime>(a, "tick_ms", 10000, source);
  config.autoscaler.idle_ms = get_or<SimTime>(a, "idle_ms", 600000, source);
  if (config.autoscaler.enabled) {
    require_positive(config.autoscaler.tick_ms, "tick_ms", source);
    require_positive(config.autoscaler.idle_ms, "idle_ms", source);
    require_at_most(config.autoscaler.tick_ms, kMaxTimeMs, "tick_ms", source);
    require_at_most(config.autoscaler.idle_ms, kMaxTimeMs, "idle_ms", source);
    require_at_most(config.autoscaler.max_nodes, kMaxCount, "max_nodes", source);
    if (config.autoscaler.max_nodes < config.autoscaler.min_nodes) fail(source, "max_nodes must be >= min_nodes");
  }
  return config;
}

StrategyConfig parse_strategy_config(std::string_view text, std::string_view source) {
  const json j = parse_object(text, source);
  reject_unknown_keys(j,
                      {"name", "placement", "search", "sample_percent", "score_weights", "preemption", "autoscaler", "dp",
                       "backoff", "threads", "seed", "timeline_interval_ms"},
                      "", source);
  StrategyConfig s;
  s.name = get_or<std::string>(j, "name", s.name, source);
  s.placement = get_or<std::string>(j, "placement", s.placement, source);
  require_one_of(s.placement, {"kube-default", "first-fit", "best-fit", "ffd-batch"}, "placement", source);
  s.search = get_or<std::string>(j, "search", s.search, source);
  require_one_of(s.search, {"linear", "segtree"}, "search", source);
  s.sample_percent = get_or<std::int64_t>(j, "sample_percent", s.sample_percent, source);
  if (s.sample_percent < 1 || s.sample_percent > 100) fail(source, "field 'sample_percent' must be 1..100");

  const json w = object_or_empty(j, "score_weights", source);
  reject_unknown_keys(w, {"least_allocated", "most_allocated", "balanced_allocation", "node_affinity"}, "score_weights.", source);
  s.score_weights.least_allocated = get_or<std::int64_t>(w, "least_allocated", s.score_weights.least_allocated, source);
  s.score_weights.most_allocated = get_or<std::int64_t>(w, "most_allocated", s.score_weights.most_allocated, source);
  s.score_weights.balanced_allocation =
      get_or<std::int64_t>(w, "balanced_allocation", s.score_weights.balanced_allocation, source);
  s.score_weights.node_affinity = get_or<std::int64_t>(w, "node_affinity", s.score_weights.node_affinity, source);
  for (const auto& [name, weight] : {std::pair{"least_allocated", s.score_weights.least_allocated},
                                     std::pair{"most_allocated", s.score_weights.most_allocated},
                                     std::pair{"balanced_allocation", s.score_weights.balanced_allocation},
                                     std::pair{"node_affinity", s.score_weights.node_affinity}}) {
    if (weight < 0) fail(source, std::string("field '") + name + "' must not be negative");
    require_at_most(weight, kMaxCount, name, source);
  }

  s.preemption = get_or<std::string>(j, "preemption", s.preemption, source);
  require_one_of(s.preemption, {"none", "greedy", "dp-knapsack"}, "preemption", source);
  s.autoscaler = get_or<std::string>(j, "autoscaler", s.autoscaler, source);
  require_one_of(s.autoscaler, {"greedy", "dp-cover"}, "autoscaler", source);

  const json dp = object_or_empty(j, "dp", source);
  reject_unknown_keys(dp, {"preempt_cpu_unit_m", "preempt_mem_unit_mib", "autoscale_cpu_unit_m", "autoscale_mem_unit_mib", "max_cells"},
                      "dp.", source);
  s.dp.preempt_cpu_unit_m = get_or<std::int64_t>(dp, "preempt_cpu_unit_m", s.dp.preempt_cpu_unit_m, source);
  s.dp.preempt_mem_unit_mib = get_or<std::int64_t>(dp, "preempt_mem_unit_mib", s.dp.preempt_mem_unit_mib, source);
  s.dp.autoscale_cpu_unit_m = get_or<std::int64_t>(dp, "autoscale_cpu_unit_m", s.dp.autoscale_cpu_unit_m, source);
  s.dp.autoscale_mem_unit_mib = get_or<std::int64_t>(dp, "autoscale_mem_unit_mib", s.dp.autoscale_mem_unit_mib, source);
  s.dp.max_cells = get_or<std::int64_t>(dp, "max_cells", s.dp.max_cells, source);
  require_positive(s.dp.preempt_cpu_unit_m, "preempt_cpu_unit_m", source);
  require_positive(s.dp.preempt_mem_unit_mib, "preempt_mem_unit_mib", source);
  require_positive(s.dp.autoscale_cpu_unit_m, "autoscale_cpu_unit_m", source);
  require_positive(s.dp.autoscale_mem_unit_mib, "autoscale_mem_unit_mib", source);
  require_positive(s.dp.max_cells, "max_cells", source);
  require_at_most(s.dp.preempt_cpu_unit_m, kMaxResource, "preempt_cpu_unit_m", source);
  require_at_most(s.dp.preempt_mem_unit_mib, kMaxResource, "preempt_mem_unit_mib", source);
  require_at_most(s.dp.autoscale_cpu_unit_m, kMaxResource, "autoscale_cpu_unit_m", source);
  require_at_most(s.dp.autoscale_mem_unit_mib, kMaxResource, "autoscale_mem_unit_mib", source);
  require_at_most(s.dp.max_cells, 1'000'000'000, "max_cells", source);

  const json b = object_or_empty(j, "backoff", source);
  reject_unknown_keys(b, {"initial_ms", "max_ms"}, "backoff.", source);
  s.backoff.initial_ms = get_or<SimTime>(b, "initial_ms", s.backoff.initial_ms, source);
  s.backoff.max_ms = get_or<SimTime>(b, "max_ms", s.backoff.max_ms, source);
  require_positive(s.backoff.initial_ms, "initial_ms", source);
  require_at_most(s.backoff.max_ms, kMaxTimeMs, "max_ms", source);
  if (s.backoff.max_ms < s.backoff.initial_ms) fail(source, "backoff max_ms must be >= initial_ms");

  s.threads = get_or<std::uint32_t>(j, "threads", s.threads, source);
  if (s.threads == 0) fail(source, "field 'threads' must be at least 1");
  require_at_most(s.threads, 1024, "threads", source);
  s.seed = get_or<std::uint64_t>(j, "seed", s.seed, source);
  s.timeline_interval_ms = get_or<SimTime>(j, "timeline_interval_ms", s.timeline_interval_ms, source);
  require_positive(s.timeline_interval_ms, "timeline_interval_ms", source);
  require_at_most(s.timeline_interval_ms, kMaxTimeMs, "timeline_interval_ms", source);
  return s;
}

ClusterConfig load_cluster_config(const std::filesystem::path& path) {
  return parse_cluster_config(read_file(path), path.string());
}

StrategyConfig load_strategy_config(const std::filesystem::path& path) {
  return parse_strategy_config(read_file(path), path.string());
}

}  // namespace ksim
