# Kubernetes Scheduler Simulator (`ksim`): Design

Date: 2026-12-18
Status: draft, awaiting approval

## 1. Intent

A portfolio project for applying to **C++ developer** roles. It must show:

1. **Modern C++ depth:** C++20, ownership, concurrency, performance work, tests.
2. **Data structures and algorithms used for a real reason:** heaps, segment tree, greedy heuristics, **dynamic programming**. Each one is benchmarked against a simpler alternative.
3. **Infra/cloud relevance:** it models the Kubernetes control plane's `kube-scheduler`.

The interview story is a tradeoff: "the real scheduler uses greedy heuristics for speed; I built greedy and exact DP versions, measured the quality gap and the speed gap, and chose per case."

## 2. What it is

`ksim` is a **discrete-event simulator** of a Kubernetes cluster's scheduling. It reads a cluster description and a pod workload trace, then simulates time:

- pods arrive, wait in a queue, get placed on a node, run for some duration, and finish;
- nodes can fail or be added by an autoscaler;
- high-priority pods can preempt (evict) lower-priority ones.

Scheduling uses the same structure as `kube-scheduler`: **queue → filter → score → bind**, with **preemption** when no node fits. Strategies are pluggable, so different algorithms run on the same trace and their results are compared side by side.

It does not talk to a real cluster (see Non-goals). The engine is kept free of I/O so a live Kubernetes adapter can be added later without rewrites.

## 3. Goals

- G1. Deterministic discrete-event engine: the same inputs and seed give the same output, whatever the thread count.
- G2. A `kube-scheduler`-like pipeline: scheduling queue, filter plugins, score plugins, bind, preemption.
- G3. Several strategies per decision point, compared on the same trace (Section 7).
- G4. DP algorithms that are **verified exact** against brute force on small inputs.
- G5. Scale: 10,000 nodes and 1,000,000 pod events in one run. Performance targets are in Section 9; they are targets to measure against, not promises.
- G6. Reports: summary table, per-strategy comparison, and a CSV time series for charts.
- G7. Replays a synthetic workload generator **and** at least one real public cluster trace (via a converter).
- G8. Unit tests, benchmarks, CI on Linux (GCC and Clang) and Windows (MSVC), sanitizers in CI.
- G9. A README with architecture, results tables from real runs, and charts.

## 4. Non-goals

- Talking to a real Kubernetes API (planned as a later milestone, not in this design).
- Network, storage/volumes, GPUs, extended resources, image locality.
- Controllers (ReplicaSet, Deployment, DaemonSet). Pods come straight from the trace.
- A GUI. Charts come from a small plotting script over the CSV output.
- Full fidelity with every `kube-scheduler` plugin. Only the plugins listed in Section 6.

## 5. Anti-goals (failure even if it "works")

- Benchmark or result numbers in the README that were not produced by a committed command.
- A DP that is "probably optimal" but never checked against brute force.
- Results that change between runs or thread counts.
- Code that does not build from a clean clone with one documented command.
- Algorithms bolted on without a scenario where they matter. Every algorithm in Section 7 has a comparison.

## 6. Model

### Resources
Two dimensions: CPU in millicores (`int64`) and memory in MiB (`int64`). Integer arithmetic only; no floating-point resource math.

### Node
`id`, `allocatable {cpu, mem}`, `labels` (string map, includes `zone`), `taints`, `schedulable` flag, `node_type` (for autoscaler cost), current `allocated {cpu, mem}`, list of running pods.

### Pod
`id`, `requests {cpu, mem}`, `priority` (int), `arrival_time`, `duration`, `labels`, `node_selector`, `tolerations`, `anti_affinity` (required only; label selector + topology key `hostname` or `zone`).

### Events
`PodArrival`, `PodFinish`, `NodeFail`, `NodeAdd`, `AutoscalerTick`, `SchedulingCycle` (backoff expiry), `NodeIdleCheck` (scale-down).
Event queue: binary min-heap ordered by `(time, sequence_number)`; the sequence number breaks ties so ordering is deterministic. Simulated time is an integer (milliseconds).

A `PodFinish` for a pod that was preempted or lost to a node failure is cancelled (lazy deletion: the event carries the pod's run generation and is ignored if stale).

### Scheduling queue
Mirrors `kube-scheduler`:
- **active queue:** heap ordered by priority (high first), then arrival time;
- **backoff queue:** pods that failed, retried after exponential backoff (1 s doubling to 10 s, configurable);
- **unschedulable set:** moved back to active when the cluster changes (pod finished, node added).

### Pipeline per pod
1. **Filter** (each plugin can reject a node): `ResourcesFit`, `NodeUnschedulable`, `NodeSelector`, `TaintToleration`, `PodAntiAffinity`.
2. **Score** (each plugin gives 0–100, weighted sum): `LeastAllocated`, `MostAllocated`, `BalancedAllocation`. Which ones are on, and their weights, come from the strategy config.
3. **Select:** highest score; ties broken by lowest node index (deterministic).
4. **Bind:** update node allocation, schedule `PodFinish`.
5. **Preemption** if no node passes filter (Section 7.3).

Filter and score run **in parallel across nodes** with a fixed thread pool (chunked by node index range). Results are merged in node-index order so the result does not depend on thread count.

## 7. Algorithms

Each row is a strategy the user can select in config, and each comparison is a benchmark or a report column.

### 7.1 Feasible-node search

| Strategy | Algorithm | Note |
|---|---|---|
| `linear` | scan every node | baseline |
| `segtree` | **segment tree** over nodes; each internal node stores max free CPU and max free memory of its range, so subtrees that cannot fit are pruned | O(log n) per update; search prunes most of the tree on a full cluster |
| `sample` | score only the first K% feasible nodes, like `percentageOfNodesToScore` | speed vs placement quality |

The segment tree prunes on per-dimension maxima, so a range can pass pruning and still have no node that fits both. That is still correct: leaves are checked exactly.

### 7.2 Placement

| Strategy | Algorithm |
|---|---|
| `kube-default` | filter + weighted score (Section 6) |
| `first-fit` | first node that passes filter |
| `best-fit` | node with least leftover (normalized dominant resource) |
| `ffd-batch` | **first-fit decreasing** over the batch of pods pending in one cycle |
| `optimal-oracle` | **bitmask DP over subsets**: precompute which subsets fit one node, then minimum cover by enumerating submasks, O(3ⁿ), n ≤ 16. (The O(2ⁿ·n) "last-bin load" DP is only exact for one resource dimension, not CPU + memory.) Offline baseline only, run in tests and benchmarks, to measure how far the heuristics are from optimal |

### 7.3 Preemption (victim selection on one candidate node)

| Strategy | Algorithm |
|---|---|
| `greedy` | like `kube-scheduler`: remove lower-priority pods in ascending priority until the preemptor fits, then try to "reprieve" (add back) victims that are not needed |
| `dp-knapsack` | **0/1 knapsack, minimum-cost variant:** choose the victim set that frees ≥ the needed CPU and memory with minimal total cost (cost = sum of victim priorities, then count). 2-D DP over quantized CPU and memory |

The node chosen for preemption is the one with the cheapest victim set (each strategy runs per candidate node).

Quantization: DP units are configurable (default: CPU 100m, memory 256 MiB). Requests are **rounded up** to units for the needed amount and **rounded down** for what a victim frees, so a DP answer is always a valid preemption. DP is exact with respect to the quantized problem. If the DP table would exceed a size cap (configurable, default 4M cells), it falls back to `greedy` and counts the fallback in the report.

### 7.4 Autoscaler

Runs every `AutoscalerTick` (default 10 s of simulated time) when pods are unschedulable.

| Strategy | Algorithm |
|---|---|
| `greedy` | add the node type with the lowest cost per unit of the dominant pending resource, repeat until pending pods fit |
| `dp-cover` | **unbounded 2-D knapsack / min-cost covering:** cheapest multiset of node types whose total capacity covers total pending CPU and memory; then verify with FFD that the pods actually pack, and add one more cheapest-fitting node per failing pod if not |

Node types and hourly cost come from the cluster config. Max cluster size is capped. Scale-down: a node that is empty for a configurable idle time (default 10 min) is removed. Reported: total node-hours cost.

### 7.5 Other structures

- Event queue and scheduling queue: binary heaps (`std::priority_queue` or a hand-written heap if profiling justifies it).
- Anti-affinity lookups: hash map from `(topology value, label)` to pod count, updated on bind and finish.
- Scheduling latency (wall clock per decision): log-bucket histogram for p50/p90/p99 in fixed memory.

## 8. Inputs and outputs

### Inputs (JSON for config, CSV for traces)
- `cluster.json`: node types (allocatable, labels, taints, hourly cost), initial node counts, autoscaler limits.
- `trace.csv`: one pod per row: `arrival_ms, duration_ms, cpu_m, mem_mib, priority, labels, node_selector, tolerations, anti_affinity`. Optional failure events in a second file `node_events.csv`.
- `strategy.json`: which strategy per decision point (7.1–7.4), score weights, DP limits, backoff settings, seed, thread count.

### Workload sources
- **Synthetic generator** (`ksim gen`): Poisson arrivals, configurable size and priority distributions, seeded.
- **Real trace converter:** a script that converts one public cluster trace (Alibaba cluster-trace-v2018 or Google cluster data) into `trace.csv`. Which one is the builder's call after checking format, size, and licensing; a documented small sample is committed, the full trace is downloaded by the script, never committed.

### Outputs
- Summary to stdout: pods scheduled, unschedulable, mean and p99 pending time (sim time), preemptions, average CPU/mem utilization, nodes used, autoscaler cost, scheduling latency p50/p99 (wall clock), DP fallbacks.
- `ksim compare`: runs several strategy files on the same trace and prints one table.
- `timeline.csv`: utilization and queue length per simulated interval.
- `summary.json`: the summary in machine form (for CI and README tables).
- `tools/plot.py`: charts for the README from `timeline.csv`.

### CLI
```
ksim gen      --out trace.csv --pods 100000 --seed 42 [...]
ksim run      --cluster cluster.json --trace trace.csv --strategy strategy.json --out results/
ksim compare  --cluster cluster.json --trace trace.csv --strategy a.json --strategy b.json
```

## 9. Performance targets (to measure, not to promise)

- 10,000 nodes, 1,000,000 pod arrivals: full replay in under 5 minutes on a laptop with `kube-default` + `segtree`.
- `kube-default` decision p99 under 1 ms at 10,000 nodes with 8 threads.
- Benchmarks (Google Benchmark): `linear` vs `segtree` search; `greedy` vs `dp-knapsack` preemption (time and victim cost); heuristics vs `optimal-oracle` (nodes used); 1 vs N threads for filter/score.

## 10. Correctness

- **Invariant checker** (on in tests and debug builds, optional flag in release): no node over-allocated; every running pod on exactly one node; node allocation equals the sum of its pods; no pod bound to a failed node.
- **DP vs brute force:** property tests with random small instances (≤ 12 pods) check `dp-knapsack`, `optimal-oracle`, and `dp-cover` against exhaustive search.
- **Determinism test:** same run with 1 and 8 threads produces byte-identical `summary.json` (excluding wall-clock latency fields).
- Unit tests for each filter and score plugin, queue behaviour, backoff, event cancellation.

## 11. Approaches considered

| Approach | Tradeoff | Decision |
|---|---|---|
| A. Batch simulator (place a list once) | fastest to finish, but no time, so preemption and autoscaling have nothing to act on; thin C++ | rejected |
| **B. Discrete-event simulator** | time, failures, preemption, autoscaling, real traces; runs anywhere with a C++20 compiler | **chosen by the user** |
| C. B + live Kubernetes custom scheduler | best demo, but about +40% work and needs WSL2 + Docker + `kind` | deferred to a later milestone; engine stays I/O-free so it can plug in |

Earlier, other project ideas were considered (sidecar proxy, mini-etcd, Redis-like server, container runtime, others). The scheduler was chosen because it covers greedy, heaps, segment trees, and DP in one project with a Kubernetes story.

## 12. Technical choices (Claude's calls, open to change)

- C++20, CMake ≥ 3.24, dependencies via `FetchContent`: nlohmann/json, GoogleTest, Google Benchmark. No other runtime dependencies. CLI parsing hand-written (three subcommands).
- Layout: `include/ksim/`, `src/`, `apps/ksim/`, `tests/`, `bench/`, `tools/`, `examples/`.
- Engine is a library (`ksim_core`); the CLI is a thin app over it.
- CI: GitHub Actions, Ubuntu (GCC, Clang, ASan+UBSan, TSan for the threaded path) and Windows (MSVC).
- Local toolchain: none is installed on this machine yet. Any of MSVC Build Tools 2022, MSYS2 MinGW-w64, or WSL2 Ubuntu works; the project must build on all three.

## 13. Milestones

1. Core: model, event engine, scheduling queue, `kube-default` with `ResourcesFit` + `LeastAllocated`, synthetic generator, summary output, invariant checker.
2. Remaining filter and score plugins, backoff, node failures.
3. Preemption: `greedy` and `dp-knapsack`, brute-force tests.
4. Placement strategies: `first-fit`, `best-fit`, `ffd-batch`, `optimal-oracle`; `ksim compare`.
5. Performance: segment tree, thread pool, determinism test, benchmarks.
6. Autoscaler: `greedy` and `dp-cover`, scale-down, cost report.
7. Real trace converter, plots, README with real results, CI.

Stretch (not in scope): gang scheduling (all-or-nothing with rollback), live Kubernetes adapter.

## 14. Decisions from the user

- Claude writes all the code. The user studies it afterwards to explain it in interviews, so code and README must explain the *why* of each algorithm clearly.
- All 7 milestones are in scope (no deadline given).
- Repository: GitHub `k8s-scheduler-simulator`, created private; made public once the README has real results.

## 15. Left to the builder

- Exact class and file names inside the layout.
- Thread pool design (as long as determinism holds).
- Whether to hand-write heaps or use `std::priority_queue`.
- Which public trace to convert (see Section 8).
- CSV parsing approach (hand-written is expected; no new dependency).
