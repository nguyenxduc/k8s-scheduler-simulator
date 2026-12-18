// Linear scan vs segment tree for "first node that fits this pod".
//
// The cluster is ~90% full: every node has 0-800m CPU free. Query sizes cycle through
// 100m..1000m, so small pods fit early and large ones fit few or no nodes. That mix is the
// point: a linear scan pays O(n) whenever fitting nodes are rare, while the tree discards
// whole ranges whose max free is too small.

#include "ksim/cluster_state.hpp"
#include "ksim/node_search.hpp"

#include <benchmark/benchmark.h>

#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace ksim;

namespace {

void BM_Search(benchmark::State& st, const std::string& mode) {
  const auto n = static_cast<std::uint32_t>(st.range(0));
  NodeType t;
  t.name = "n";
  t.allocatable = {4000, 16384};
  ClusterState state({t});
  auto search = make_node_search(mode, state);
  state.set_node_listener([&](NodeId id) { search->update(id); });
  std::mt19937_64 rng(42);
  for (std::uint32_t i = 0; i < n; ++i) {
    const NodeId node = state.add_node(0, 0);
    Pod p;
    p.requests = {3200 + static_cast<std::int64_t>(rng() % 801), 12000 + static_cast<std::int64_t>(rng() % 4385)};
    state.bind(state.add_pod(p), node, 0);
  }

  std::int64_t size = 100;
  for (auto _ : st) {
    std::int64_t found = -1;
    search->for_each_fit({size, 256}, [&](NodeId id) {
      found = id;
      return false;  // first fit
    });
    benchmark::DoNotOptimize(found);
    size = size == 1000 ? 100 : size + 100;
  }
}

BENCHMARK_CAPTURE(BM_Search, linear, std::string("linear"))->Arg(1000)->Arg(10000);
BENCHMARK_CAPTURE(BM_Search, segtree, std::string("segtree"))->Arg(1000)->Arg(10000);

}  // namespace
