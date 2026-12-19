// A live scale-up burst: one pod relist with 500 new pending pods on 5,000 live nodes of mixed
// sizes. Each pod gets a ksim prediction on the mirror, all under the playground's one lock.

#include "ksim/playground.hpp"

#include <benchmark/benchmark.h>

#include <random>
#include <string>
#include <vector>

using namespace ksim;

namespace {

void BM_LivePredictionBurst(benchmark::State& st) {
  Playground pg(ClusterConfig{}, StrategyConfig{});
  std::mt19937_64 rng(42);
  std::vector<KubeNode> nodes;
  for (int i = 0; i < 5000; ++i) {
    KubeNode n;
    n.uid = "u-n" + std::to_string(i);
    n.spec.name = "n" + std::to_string(i);
    const std::int64_t scale = 1 + static_cast<std::int64_t>(rng() % 4);  // 4..16 cores
    n.spec.allocatable = {4000 * scale, 16384 * scale};
    nodes.push_back(n);
  }
  pg.live_replace_nodes(nodes);
  std::vector<KubePod> burst;
  for (int i = 0; i < 500; ++i) {
    KubePod p;
    p.uid = "u-p" + std::to_string(i);
    p.name = "p" + std::to_string(i);
    p.phase = "Pending";
    p.pod.requests = {100 + static_cast<std::int64_t>(rng() % 900), 128 + static_cast<std::int64_t>(rng() % 1920)};
    burst.push_back(p);
  }
  for (auto _ : st) {
    pg.live_replace_pods(burst);
    st.PauseTiming();
    pg.live_replace_pods({});  // undecided predictions and tentative bindings go with the pods
    st.ResumeTiming();
  }
}

BENCHMARK(BM_LivePredictionBurst)->Unit(benchmark::kMillisecond)->Iterations(3);

}  // namespace
