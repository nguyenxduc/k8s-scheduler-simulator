// One kube-default decision (filter + score every feasible node) on 10,000 nodes, by thread
// count. Each iteration also unbinds the pod it placed, so the cluster stays the same; that
// unbind is small next to scoring 10,000 nodes.

#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"
#include "ksim/thread_pool.hpp"

#include <benchmark/benchmark.h>

#include <memory>
#include <random>
#include <stdexcept>
#include <vector>

using namespace ksim;

namespace {

void BM_ScheduleOne(benchmark::State& st) {
  const auto threads = static_cast<std::uint32_t>(st.range(0));
  NodeType t;
  t.name = "n";
  t.allocatable = {4000, 16384};
  ClusterState state({t});
  auto search = make_node_search("segtree", state);
  state.set_node_listener([&](NodeId id) { search->update(id); });
  std::mt19937_64 rng(42);
  for (int i = 0; i < 10000; ++i) {
    const NodeId node = state.add_node(0, 0);
    Pod filler;  // ~50% full, so nodes score differently
    filler.requests = {1000 + static_cast<std::int64_t>(rng() % 2001), 4096 + static_cast<std::int64_t>(rng() % 8193)};
    state.bind(state.add_pod(filler), node, 0);
  }
  Pod p;
  p.requests = {500, 1024};
  const PodId pod = state.add_pod(p);

  StrategyConfig cfg;
  cfg.threads = threads;
  std::unique_ptr<ThreadPool> pool = threads > 1 ? std::make_unique<ThreadPool>(threads) : nullptr;
  Scheduler scheduler(state, cfg, *search, pool.get());
  for (auto _ : st) {
    const ScheduleResult r = scheduler.schedule_one(pod, 0);
    if (!r.node) throw std::logic_error("benchmark pod did not fit");
    state.unbind(pod);
  }
}

BENCHMARK(BM_ScheduleOne)->ArgName("threads")->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Unit(benchmark::kMicrosecond);

}  // namespace
