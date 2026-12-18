// First-fit decreasing vs the exact O(3^n) bitmask DP: how many bins does the heuristic
// waste, and what does exactness cost? Counter `bins` is the mean over 100 random instances.

#include "ksim/packing.hpp"

#include <benchmark/benchmark.h>

#include <random>
#include <string>
#include <vector>

using namespace ksim;

namespace {

void BM_Packing(benchmark::State& st, const std::string& algo) {
  constexpr Resources kBin{4000, 16384};
  std::mt19937_64 rng(42);
  std::vector<std::vector<Resources>> instances(100);
  for (auto& items : instances) {
    for (std::int64_t i = 0; i < st.range(0); ++i) {
      items.push_back({500 + static_cast<std::int64_t>(rng() % 2001), 1024 + static_cast<std::int64_t>(rng() % 7169)});
    }
  }
  auto solve = [&](const std::vector<Resources>& items) {
    return algo == "ffd" ? ffd_bin_count(items, kBin) : optimal_bin_count(items, kBin);
  };

  double total = 0;
  for (const auto& items : instances) total += solve(items);
  std::size_t i = 0;
  for (auto _ : st) {
    benchmark::DoNotOptimize(solve(instances[i]));
    i = (i + 1) % instances.size();
  }
  st.counters["bins"] = total / static_cast<double>(instances.size());
}

BENCHMARK_CAPTURE(BM_Packing, ffd, std::string("ffd"))->Arg(10)->Arg(14)->Arg(16);
BENCHMARK_CAPTURE(BM_Packing, optimal, std::string("optimal"))->Arg(10)->Arg(14)->Arg(16);

}  // namespace
