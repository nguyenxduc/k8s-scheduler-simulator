// Greedy vs DP victim selection on one full node with k lower-priority pods.
// Time per decision, plus counter `cost`: mean total victim cost (priority + 1 per victim)
// over 16 random nodes.
//
// The DP is exact on its unit grid only: each victim's freed resources are rounded *down*
// to whole units so a plan is never short. With many small victims that rounding loses
// enough capacity that the default grid (100m / 256 MiB) can cost more than greedy. The
// dp_fine variant (10m / 64 MiB) shows the trade: lower cost, far larger table.

#include "ksim/preemption.hpp"

#include <benchmark/benchmark.h>

#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace ksim;

namespace {

struct Instance {
  std::unique_ptr<ClusterState> state;
  Pod preemptor;
};

// Node {64000m, 256 GiB} filled to ~94% by k pods with random weights and priorities.
Instance make_instance(std::uint32_t k, std::mt19937_64& rng) {
  NodeType t;
  t.name = "n";
  t.allocatable = {64000, 262144};
  Instance in{std::make_unique<ClusterState>(std::vector<NodeType>{t}), {}};
  const NodeId node = in.state->add_node(0, 0);
  std::vector<std::int64_t> wc(k), wm(k);
  std::int64_t sc = 0, sm = 0;
  for (std::uint32_t i = 0; i < k; ++i) {
    sc += wc[i] = 1 + static_cast<std::int64_t>(rng() % 100);
    sm += wm[i] = 1 + static_cast<std::int64_t>(rng() % 100);
  }
  for (std::uint32_t i = 0; i < k; ++i) {
    Pod p;
    p.requests = {60000 * wc[i] / sc, 245760 * wm[i] / sm};
    p.priority = static_cast<std::int32_t>(rng() % 1000);
    p.duration_ms = 1;
    in.state->bind(in.state->add_pod(p), node, 0);
  }
  in.preemptor.requests = {12000, 49152};
  in.preemptor.priority = 1'000'000;
  return in;
}

std::int64_t cost_of(const ClusterState& state, const std::vector<PodId>& victims) {
  std::int64_t c = 0;
  for (PodId p : victims) c += victim_cost(state.pod(p));
  return c;
}

void BM_Preempt(benchmark::State& st, const std::string& strategy) {
  std::mt19937_64 rng(42);
  std::vector<Instance> instances;
  for (int i = 0; i < 16; ++i) instances.push_back(make_instance(static_cast<std::uint32_t>(st.range(0)), rng));
  DpConfig dp;
  if (strategy == "dp_fine") {
    dp.preempt_cpu_unit_m = 10;
    dp.preempt_mem_unit_mib = 64;
    dp.max_cells = std::int64_t{1} << 31;
  }
  auto solve = [&](const Instance& in) {
    if (strategy == "greedy") return victims_greedy(*in.state, in.preemptor, 0);
    DpVictims r = victims_dp(*in.state, in.preemptor, 0, dp);
    if (r.too_large) throw std::runtime_error("DP table too large for this benchmark size");
    return r.victims;
  };

  double total = 0;
  for (const Instance& in : instances) total += static_cast<double>(cost_of(*in.state, solve(in).value()));
  std::size_t i = 0;
  for (auto _ : st) {
    benchmark::DoNotOptimize(solve(instances[i]));
    i = (i + 1) % instances.size();
  }
  st.counters["cost"] = total / static_cast<double>(instances.size());
}

BENCHMARK_CAPTURE(BM_Preempt, greedy, std::string("greedy"))->Arg(8)->Arg(32)->Arg(110);
BENCHMARK_CAPTURE(BM_Preempt, dp, std::string("dp"))->Arg(8)->Arg(32)->Arg(110);
BENCHMARK_CAPTURE(BM_Preempt, dp_fine, std::string("dp_fine"))->Arg(8)->Arg(32)->Arg(110);

}  // namespace
