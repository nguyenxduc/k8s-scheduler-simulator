#pragma once

#include "ksim/model.hpp"
#include "ksim/plugins.hpp"
#include "ksim/scheduling_queue.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ksim {

// Bad user input (config or trace). Message format: "<file>:<line>: <reason>" (line 0 for JSON).
struct InputError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// Unknown job id, pod id or node name. An InputError so generic handlers still work; the HTTP
// layer maps it to 404.
struct NotFound : InputError {
  using InputError::InputError;
};

struct AutoscalerConfig {
  bool enabled = false;
  std::uint32_t min_nodes = 0;
  std::uint32_t max_nodes = 0;
  SimTime tick_ms = 10000;
  SimTime idle_ms = 600000;
};

struct ClusterConfig {
  std::vector<NodeType> node_types;
  AutoscalerConfig autoscaler;
};

struct DpConfig {
  std::int64_t preempt_cpu_unit_m = 100;
  std::int64_t preempt_mem_unit_mib = 256;
  std::int64_t autoscale_cpu_unit_m = 1000;
  std::int64_t autoscale_mem_unit_mib = 1024;
  std::int64_t max_cells = 4'000'000;  // larger DP tables fall back to greedy
};

struct StrategyConfig {
  std::string name = "default";
  std::string placement = "kube-default";  // kube-default | first-fit | best-fit | ffd-batch
  std::string search = "segtree";          // linear | segtree
  std::int64_t sample_percent = 100;       // 1..100; 100 = score every feasible node
  ScoreWeights score_weights;
  std::string preemption = "greedy";  // none | greedy | dp-knapsack
  std::string autoscaler = "greedy";  // greedy | dp-cover
  DpConfig dp;
  BackoffConfig backoff;
  std::uint32_t threads = 1;
  std::uint64_t seed = 42;
  SimTime timeline_interval_ms = 60000;
};

ClusterConfig parse_cluster_config(std::string_view json, std::string_view source_name);
StrategyConfig parse_strategy_config(std::string_view json, std::string_view source_name);
ClusterConfig load_cluster_config(const std::filesystem::path& path);
StrategyConfig load_strategy_config(const std::filesystem::path& path);

// "k=v" -> KeyValue; throws InputError (with `where` as prefix) if there is no '='.
KeyValue parse_key_value(std::string_view text, const std::string& where);

}  // namespace ksim
