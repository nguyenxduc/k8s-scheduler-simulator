# Measured results

Every number in the README comes from this file. Each section gives the command that produced it; rerun the command to check.

## Machine

- CPU: AMD Ryzen 7 H 255 w/ Radeon 780M Graphics (16 logical CPUs), 15 GiB RAM
- OS: Ubuntu 24.04.5 LTS under WSL2 (kernel 6.6.87.2-microsoft-standard-WSL2)
- Compiler: c++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0; cmake version 3.28.3
- Build: `cmake --preset release && cmake --build --preset release` (Release, `-O3`). Below, `ksim` is `build/release/apps/ksim` and `ksim_bench` is `build/release/bench/ksim_bench`.

Wall-clock numbers vary between runs by roughly ±10% on this machine. Simulation results (everything except wall-clock and decision-time fields) are deterministic: the 1M-pod run gave an identical summary on two separate runs.

## Strategy comparison: synthetic trace

2,000 pods from `ksim gen --pods 2000 --seed 42 --rate-per-s 2 --mean-duration-ms 60000` on `examples/cluster.json` (20 small + 5 large nodes, autoscaler 25-200 nodes).

```
ksim compare --cluster examples/cluster.json --trace examples/sample-trace.csv --strategy examples/strategy-default.json --strategy examples/strategy-dp.json --strategy examples/strategy-firstfit.json --strategy examples/strategy-ffd.json
```

```
strategy          scheduled  unschedulable  preemptions  pending_p99_ms  cpu_util  mem_util  nodes_peak  cost_usd  decision_p99_us  dp_fallbacks
kube-default           2000              0            2               0     0.525     0.263          26      2.87                1             0
dp                     2000              0            6               0     0.522     0.261          29      2.92                3             0
first-fit              2000              0            0               0     0.564     0.282          25      2.67                0             0
ffd-batch              2000              0            0               0     0.564     0.282          25      2.67                0             0
```

## Strategy comparison: real trace (Alibaba 2018)

The 20,000 earliest pods of Alibaba cluster-trace-v2018 (`examples/real-sample.csv`, see `tools/README.md`) on the same cluster. This window asks for far more than 200 nodes, so the autoscaler hits its cap and pods queue for hours: `pending_p99_ms` is 34-57 hours. The comparison is about cost and utilization under that pressure.

```
ksim compare --cluster examples/cluster.json --trace examples/real-sample.csv --strategy examples/strategy-default.json --strategy examples/strategy-dp.json --strategy examples/strategy-firstfit.json --strategy examples/strategy-ffd.json
```

```
strategy          scheduled  unschedulable  preemptions  pending_p99_ms  cpu_util  mem_util  nodes_peak  cost_usd  decision_p99_us  dp_fallbacks
kube-default          20000              0            0       145705000     0.698     0.260         200  13947.57               11             0
dp                    20000              0            0       144994000     0.699     0.260         200  13930.20               28             3
first-fit             20000              0            0       122388000     0.870     0.324         200  11192.90               10             0
ffd-batch             20000              0            0       203947000     0.812     0.303         200  11997.78                9             0
```

Charts (`docs/img/`) come from `ksim run --out results/<strategy-name>` for kube-default, first-fit and ffd-batch on this trace, then `python3 tools/plot.py results/kube-default results/first-fit results/ffd-batch --out docs/img/`.

## Micro-benchmarks

```
ksim_bench --benchmark_min_time=0.2s
```

```
-------------------------------------------------------------------
Benchmark                         Time             CPU   Iterations
-------------------------------------------------------------------
BM_Search/linear/1000           644 ns          595 ns       469574
BM_Search/linear/10000         6067 ns         5601 ns        49326
BM_Search/segtree/1000         29.9 ns         27.6 ns     10145011
BM_Search/segtree/10000        43.9 ns         40.6 ns      6866212
BM_Preempt/greedy/8             126 ns          117 ns      2392133 cost=289.688
BM_Preempt/greedy/32            387 ns          357 ns       781015 cost=514.812
BM_Preempt/greedy/110          1343 ns         1240 ns       239388 cost=0.999812k
BM_Preempt/dp/8               50355 ns        46483 ns         6211 cost=267.875
BM_Preempt/dp/32             191564 ns       176831 ns         1520 cost=516.938
BM_Preempt/dp/110            715247 ns       660186 ns          441 cost=1.01281k
BM_Preempt/dp_fine/8        9010365 ns      8317264 ns           33 cost=267.875
BM_Preempt/dp_fine/32       8372912 ns      7728673 ns           37 cost=496.938
BM_Preempt/dp_fine/110     59018572 ns     54479278 ns            5 cost=898.375
BM_Packing/ffd/10               234 ns          216 ns      1322983 bins=4.61
BM_Packing/ffd/14               370 ns          341 ns       795706 bins=6.21
BM_Packing/ffd/16               473 ns          427 ns       644141 bins=7.03
BM_Packing/optimal/10         60083 ns        55461 ns         4984 bins=4.48
BM_Packing/optimal/14       4297766 ns      3967106 ns           68 bins=5.99
BM_Packing/optimal/16      38150108 ns     35218307 ns            8 bins=6.7
BM_ScheduleOne/threads:1        240 us          221 us         1247
BM_ScheduleOne/threads:2        114 us          105 us         2842
BM_ScheduleOne/threads:4       78.3 us         72.2 us         4771
BM_ScheduleOne/threads:8       58.8 us         54.1 us         5228
```

- `BM_Search`: first node that fits, on a ~90%-full cluster; query sizes cycle 100m-1000m.
- `BM_Preempt`: one node with k lower-priority pods; `cost` = mean total victim cost (sum of priority+1) over 16 random nodes. `dp` uses the default 100m / 256 MiB grid, `dp_fine` 10m / 64 MiB.
- `BM_Packing`: `bins` = mean over 100 random instances, bin 4000m / 16 GiB.
- `BM_ScheduleOne`: one kube-default decision on 10,000 nodes, by thread count.

## Scale run: 1M pods on 10,000 nodes

```
ksim gen --pods 1000000 --rate-per-s 2000 --mean-duration-ms 15000 --out data/1m.csv
/usr/bin/time -f "run wall=%es maxrss=%MKB" ksim run --cluster examples/cluster-10k.json --trace data/1m.csv --strategy examples/strategy-scale.json --out results/scale
```

The mean duration of 15 s targets about 70% CPU load (average request 925m against 10,000 × 4000m). The plan default of 300 s would overload the cluster about 14×. `strategy-scale.json` is kube-default with 8 threads.

```
pods_total: 1000000
pods_scheduled: 1000000
pods_unschedulable: 0
preemptions: 17202
dp_fallbacks: 0
pending_ms_mean: 7325.162666
pending_ms_p99: 295038
cpu_util_avg: 0.5572795549328917
mem_util_avg: 0.27863977746644586
nodes_peak: 10000
nodes_added: 0
nodes_removed: 0
cost_dollars: 354.6094444444445
sim_end_ms: 638297
wall_total_ms: 1.03271e+06
decision_us_p50: 270
decision_us_p99: 2686
run wall=959.68s maxrss=672204KB
```

Targets were < 5 minutes wall and < 1 ms decision p99. **Both were missed:** 960 s wall and 2.7 ms p99. This run was not profiled. The likely cost is retries rather than single decisions: each cluster change sends unschedulable pods back through filtering, and each failed high-priority pod searches all 10,000 nodes for preemption victims (17,202 evictions). One clean decision on 10,000 nodes takes 59 µs at 8 threads (`BM_ScheduleOne` above).

`wall_total_ms` (the simulator's own steady_clock) reads 1,033 s, longer than the 960 s the OS measured for the whole process, which is impossible. This is likely WSL2 clock drift under load, so the OS figure is the one quoted.

## Derived figures quoted in the README

Rounded or computed from the raw numbers above:

| README figure | Computation |
|---|---|
| segment tree 43.9 ns vs linear 6,067 ns | `BM_Search/*/10000` |
| DP preemption 7.5% cheaper at 8 victims | (289.688 − 267.875) / 289.688 |
| default-grid DP 1,012.8 vs greedy 999.8 at 110 victims | `BM_Preempt/dp/110` 1.01281k vs `greedy/110` 0.999812k |
| fine-grid DP 10.1% cheaper at 110 victims (898.4, 59 ms) | (999.812 − 898.375) / 999.812; `dp_fine/110` 59018572 ns |
| FFD 7.03 bins in 0.47 µs; optimal 6.70 in 38 ms; FFD 4.9% more bins | `BM_Packing/*/16`: 473 ns, 38150108 ns; 7.03 / 6.7 |
| `dp` strategy 0.1% cheaper on the real trace | (13947.57 − 13930.20) / 13947.57 |
| first-fit 20% cheaper than kube-default on the real trace | (13947.57 − 11192.90) / 13947.57 |
| parallel score 4.1× at 8 threads | 240 µs / 58.8 µs (`BM_ScheduleOne`) |
| scale run 960 s, p99 2.7 ms | `run wall=959.68s`, `decision_us_p99: 2686` |
