# ksim: a Kubernetes scheduler simulator in C++20

[![CI](https://github.com/nguyenxduc/k8s-scheduler-simulator/actions/workflows/ci.yml/badge.svg)](https://github.com/nguyenxduc/k8s-scheduler-simulator/actions/workflows/ci.yml)

`ksim` replays a stream of pods against a cluster of nodes and decides where each pod runs,
the way `kube-scheduler` does: queue, filter, score, bind, preempt when full, and scale the
cluster up and down. It is a deterministic discrete-event simulator, so the same trace and
config always give the same result, for any thread count. Strategies are pluggable, so a
greedy heuristic and an exact dynamic-programming solver can be run on the same workload
and compared on cost, utilization, waiting time and decision latency. It replays synthetic
traces and real Alibaba cluster data, up to 1 million pods on 10,000 nodes.

Every number below comes from a command listed in [docs/results.md](docs/results.md).

## Architecture

```
 trace.csv ─┐                     ┌────────────── Simulator (event loop) ──────────────┐
 node-events┼─► EventQueue  ────► │ pop all events at time t, in fixed type order:     │
 cluster   ─┘   min-heap on       │ NodeFail, NodeAdd, PodFinish, NodeIdleCheck,       │
                (time,type,seq)   │ PodArrival, SchedulingCycle, AutoscalerTick        │
                                  └───────────────┬────────────────────────────────────┘
                                                  ▼
                       SchedulingQueue: active │ backoff (1 s .. 10 s) │ unschedulable
                                                  ▼
                       Scheduler, one pod at a time (or a batch for ffd-batch):
                         filter  ── NodeSearch (segment tree) finds nodes with room
                                    + selector, taints, anti-affinity, schedulable
                         score   ── least-allocated / most-allocated / balanced
                                    (threads > 1: filter + score run in parallel over
                                    node-id ranges instead of walking the tree)
                         bind    ── ClusterState (single source of truth, invariants)
                         preempt ── greedy or 2-D knapsack DP victim selection
                                                  ▼
                       Autoscaler: greedy or DP cover of pending demand, checked by FFD
                       packing; idle nodes removed after idle_ms
                                                  ▼
                       Metrics: summary.json, timeline.csv, log-bucket histograms
```

The engine (`ksim_core`) does no I/O. Only the config/trace readers and the CLI touch files.

## Algorithms and why

| Algorithm | Problem it solves | Cost | Measured |
|---|---|---|---|
| **Segment tree** over node free CPU/memory (max per range) | "First node this pod fits on" without scanning every node | O(log n) update; a query skips every range whose max free is too small | 43.9 ns vs 6,067 ns for a linear scan on 10,000 nodes |
| **Min-heap event queue**, ordered by (time, event type, sequence) | Discrete-event time: jump between events instead of ticking; same-millisecond events in a fixed order, so runs are reproducible | O(log n) per event | the 1M-pod run gave an identical summary on two separate runs |
| **Greedy preemption** (kube-scheduler's heuristic: evict lowest priority first, then reprieve) | Make room for a high-priority pod | O(k log k), k pods on the node | 126 ns per node with 8 victims |
| **2-D 0/1 knapsack DP** (min-cost cover of missing CPU and memory) | The cheapest set of victims, where cost = Σ(priority + 1) | O(k · CPU units · memory units) | 8 victims: 7.5% cheaper than greedy (267.9 vs 289.7) but 50 µs vs 126 ns. 110 victims: the default 100m / 256 MiB grid loses to greedy (1,012.8 vs 999.8) because rounding wastes capacity; a 10m / 64 MiB grid is 10.1% cheaper than greedy (898.4) at 59 ms |
| **First-fit decreasing** bin packing | Place a batch largest-first (`ffd-batch`), verify autoscaler plans | O(n · bins) | 16 items: 7.03 bins in 0.47 µs |
| **Bitmask DP over subsets** (exact, O(3ⁿ), n ≤ 16) | Optimal bin count, as a baseline that shows how far FFD is from optimal | O(3ⁿ) | 16 items: 6.70 bins in 38 ms; FFD uses 4.9% more bins |
| **Unbounded 2-D knapsack** (`dp-cover` autoscaler) vs **cheapest-per-unit greedy** | Which node types to buy for the pending pods | O(types · CPU units · memory units) | Alibaba trace: the `dp` strategy (DP preemption + DP autoscaler) costs $13,930 vs $13,948 for kube-default (0.1% less); on the synthetic trace it costs more ($2.92 vs $2.87) |
| **Parallel filter/score** with a deterministic id-order reduce | Score 10,000 nodes per decision within the latency budget | O(n / threads) + O(n) reduce | 240 µs at 1 thread → 58.8 µs at 8 threads (4.1×), identical results |
| **Log-bucket histogram** (16 sub-buckets per power of two) | p50/p99 latency in fixed memory | O(1) record, 1,024 buckets | exact below 16, otherwise about 3% relative error (bucket midpoint) |

**Which placement wins depends on the workload.** On the Alibaba trace with autoscaling,
packing nodes (`first-fit`) costs **$11,193 vs $13,948** for kube-default's spreading
(20% less) at 87% vs 70% average CPU allocation. Spreading leaves a little free space on
every node, so large pods find no room and the autoscaler buys more nodes.

![CPU allocated over time](docs/img/utilization.png)
![Pending pods over time](docs/img/pending.png)

**Scale:** 1,000,000 pods on 10,000 nodes with 8 threads took 960 s, with decision latency
p50 270 µs and p99 2.7 ms. With 8 threads, filter and score use the parallel range scan,
not the segment tree. Both missed the targets (< 5 min, < 1 ms p99). See
[docs/results.md](docs/results.md) for the likely cause.

## Simplifications vs real kube-scheduler

- Pod anti-affinity is one-directional: a new pod's terms are checked, but the terms of pods already running are not.
- Preemption is immediate: victims vanish and the preemptor binds in the same instant, with no graceful termination period.
- The autoscaler adds nodes with no provisioning delay. It buys a node type for a pod only if the type's labels, zones and taints allow that pod, but it ignores anti-affinity. Pods waiting for new nodes retry at once when nodes are added, skipping their backoff.
- A preempted or evicted pod restarts from scratch with its full duration.
- Victim cost is Σ(priority + 1), not kube-scheduler's ordered list of tie-breakers.
- The run ends when only scale-down checks remain, so an empty tail after the last pod is not billed.
- Resources are CPU and memory only, as integers (millicores, MiB). There is no floating point in any scheduling decision.

## Run with Docker

Needs only Docker. The image builds in about a minute and runs as a non-root user.

```bash
docker build -t ksim .
docker run --rm ksim            # four-strategy comparison on the sample trace

# any ksim command; mount a folder to keep the output files
mkdir -p results
docker run --rm -v "$PWD/results:/app/results" ksim run --cluster examples/cluster.json \
       --trace examples/sample-trace.csv --strategy examples/strategy-default.json --out results/default

docker run --rm --entrypoint ksim_bench ksim   # micro-benchmarks
```

## Quick start

Needs a C++20 compiler (GCC 13, Clang 17, or MSVC 2022), CMake ≥ 3.24 and Ninja.
Dependencies (nlohmann/json, GoogleTest, Google Benchmark) are fetched by CMake.

```bash
cmake --preset release && cmake --build --preset release
K=build/release/apps/ksim

# a synthetic trace
$K gen --pods 2000 --seed 42 --rate-per-s 2 --mean-duration-ms 60000 --out my-trace.csv

# one strategy: prints a summary, writes summary.json and timeline.csv
$K run --cluster examples/cluster.json --trace examples/sample-trace.csv \
       --strategy examples/strategy-default.json --out results/default

# several strategies side by side
$K compare --cluster examples/cluster.json --trace examples/real-sample.csv \
       --strategy examples/strategy-default.json --strategy examples/strategy-dp.json \
       --strategy examples/strategy-firstfit.json --strategy examples/strategy-ffd.json

# micro-benchmarks
build/release/bench/ksim_bench
```

A strategy file picks the placement (`kube-default`, `first-fit`, `best-fit`, `ffd-batch`),
node search (`segtree`, `linear`), `sample_percent` (score only the first N% of feasible
nodes, like kube-scheduler's percentageOfNodesToScore), score weights, preemption (`none`, `greedy`,
`dp-knapsack`), autoscaler (`greedy`, `dp-cover`), DP grid sizes and thread count. See
`examples/`. To replay the real Alibaba trace or draw the charts, see
[tools/README.md](tools/README.md).

## Testing

`ctest --preset debug` runs 136 tests.

- **Brute-force checks:** the preemption DP, the packing DP and the autoscaler cover DP are each compared against exhaustive search on hundreds of random small cases.
- **Invariants:** with `--check-invariants` (on in most simulator tests), `ClusterState` re-checks after every simulated instant that node allocations equal the sum of their pods' requests, no node is over capacity, and every running pod is on a live node.
- **Determinism:** the same trace gives a byte-identical `summary.json` (wall-clock fields excluded) across repeated runs and across 1 and 8 threads.
- **Edge cases:** oversized pods terminate instead of retrying forever, node failures requeue pods and ignore their stale finish events, malformed input files fail with the file and line, and empty traces produce a valid summary.
- **CI** (GitHub Actions): GCC 13 and Clang 17 debug builds, AddressSanitizer + UndefinedBehaviorSanitizer on the full suite, ThreadSanitizer on the threaded tests, and MSVC with `/W4 /WX`.

Design notes: [the spec](docs/superpowers/specs/2026-12-18-k8s-scheduler-simulator-design.md).
