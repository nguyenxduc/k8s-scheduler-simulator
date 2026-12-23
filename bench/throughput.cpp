// How fast can ksim place a burst of pods, and does it scale with threads? Places 10,000 mixed
// pods one by one on an empty cluster (the filter, score and in-memory bind of `ksim schedule`,
// without the API calls) for 1, 2, 4 and 8 threads, and prints one CSV row per setup.
//
// Rounds go over all thread counts in turn, so a slow spell of the machine hits every one of
// them; each row is the round with the median throughput. Percentiles are exact, from every
// decision of that round. A standalone program and not a google-benchmark case, because that
// reports means over iterations and not percentiles over decisions.

#include "ksim/node_search.hpp"
#include "ksim/scheduler.hpp"
#include "ksim/thread_pool.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using namespace ksim;

namespace {

constexpr int kPods = 10'000;
constexpr int kRounds = 5;

struct Round {
  double pods_per_s = 0;
  double p50_us = 0, p99_us = 0;
  std::vector<NodeId> placement;
};

Round place(int nodes, std::uint32_t threads) {
  NodeType type;
  type.name = "n";
  type.allocatable = {4000, 16384};
  type.zones = {"a", "b", "c"};
  ClusterState state({type});
  const auto search = make_node_search("segtree", state);
  state.set_node_listener([&](NodeId id) { search->update(id); });
  for (int i = 0; i < nodes; ++i) state.add_node(0, 0);

  std::mt19937 rng(42);  // raw engine output only: distributions differ between standard libraries
  std::vector<PodId> pods;
  for (int i = 0; i < kPods; ++i) {
    Pod p;
    p.requests = {100 + 50 * static_cast<std::int64_t>(rng() % 8), 128 * (1 + static_cast<std::int64_t>(rng() % 8))};
    if (rng() % 4 == 0) p.node_selector["zone"] = "a";
    pods.push_back(state.add_pod(std::move(p)));
  }

  StrategyConfig config;
  config.preemption = "none";
  ThreadPool pool(threads);
  Scheduler scheduler(state, config, *search, &pool);
  Round r;
  std::vector<std::int64_t> ns;
  ns.reserve(kPods);
  scheduler.set_decision_observer([&](std::chrono::nanoseconds d) { ns.push_back(d.count()); });
  const auto start = std::chrono::steady_clock::now();
  for (PodId p : pods) r.placement.push_back(scheduler.schedule_one(p, 0).node.value_or(UINT32_MAX));
  const std::chrono::duration<double> wall = std::chrono::steady_clock::now() - start;

  std::sort(ns.begin(), ns.end());
  const auto percentile = [&](std::size_t p) { return static_cast<double>(ns[(ns.size() * p + 99) / 100 - 1]) / 1000; };  // nearest rank
  r.pods_per_s = kPods / wall.count();
  r.p50_us = percentile(50);
  r.p99_us = percentile(99);
  return r;
}

}  // namespace

int main() {
  const std::uint32_t thread_counts[] = {1, 2, 4, 8};
  std::printf("nodes,threads,pods_per_s,p50_us,p99_us\n");
  for (int nodes : {1000, 5000}) {
    std::vector<std::vector<Round>> rounds(std::size(thread_counts));
    for (int i = 0; i < kRounds; ++i) {
      for (std::size_t t = 0; t < std::size(thread_counts); ++t) rounds[t].push_back(place(nodes, thread_counts[t]));
    }
    for (std::size_t t = 0; t < std::size(thread_counts); ++t) {
      auto& runs = rounds[t];
      for (const Round& r : runs) {
        const bool all = std::find(r.placement.begin(), r.placement.end(), UINT32_MAX) == r.placement.end();
        if (!all || r.placement != rounds[0][0].placement) {
          std::fprintf(stderr, "threads=%u placed pods differently from one thread\n", thread_counts[t]);
          return 1;
        }
      }
      std::sort(runs.begin(), runs.end(), [](const Round& a, const Round& b) { return a.pods_per_s < b.pods_per_s; });
      const Round& median = runs[kRounds / 2];
      std::printf("%d,%u,%.0f,%.1f,%.1f\n", nodes, thread_counts[t], median.pods_per_s, median.p50_us, median.p99_us);
    }
  }
}
