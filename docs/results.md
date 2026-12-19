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

## Live sync end-to-end (kind)

Run on 2026-12-20 on the machine above: Docker Desktop (engine 28.5.2) with WSL2 integration, kind v0.33.0 (node image `kindest/node:v1.37.0`), kubectl v1.34.1. ksim was the debug build (`build/debug/apps/ksim`), run natively in WSL next to the proxy.

```
tools/kind-demo.sh
kubectl --context kind-ksim-demo proxy --port 8001
ksim serve --kube-proxy http://127.0.0.1:8001
```

The cluster: 4 nodes of 16 CPU / 15,753,408 KiB allocatable each (kind nodes report the whole host). `ksim-demo-worker` has `disk=ssd`, `ksim-demo-worker3` has `dedicated=batch:NoSchedule`, the control plane keeps its own `NoSchedule` taint. Deployments: `web` (2 replicas, 100m / 64Mi, node selector `disk=ssd`) and `cache` (2 replicas, 250m / 256Mi, required anti-affinity on `app=cache` per hostname). The 25 example nodes `ksim serve` loads at start were cleared with Reset first, so only live objects were present.

State changes were timed by polling `/api/state` every 100 ms from a script started about 1 s before each `kubectl` command, so each time below includes that second and the kubectl call itself.

| Step | Observed in ksim |
|---|---|
| start | sync `watching` at the first check, 2 s after start: 4 nodes, 19 pods, resource version 745. 10 rules listed as ignored: `nodeAffinity` on the 8 kindnet and kube-proxy pods, preferred pod anti-affinity on the 2 coredns pods |
| `kubectl scale deploy/web --replicas=6` | 4 new pods at t+1.07 s, already bound to `ksim-demo-worker`. The real scheduler bound them within one poll interval, so the Pending state was never visible in a poll. Sync did see each pod Pending first: all 4 have a prediction. Agreement 4/4 exact, 4/4 tie (only one feasible node) |
| `kubectl scale deploy/cache --replicas=3` | the third pod stays Pending in Kubernetes and in ksim. ksim predicts no feasible node (anti-affinity rules out the two untainted workers; the other two nodes are tainted). Not counted in agreement, since the real scheduler never binds it |
| 8-replica deployment `spread` (500m / 512Mi, no constraints; applied by hand, not in the script) | 8 predictions: 4 exact, 4 disagreements. Details below |
| `kubectl cordon ksim-demo-worker2` | node shown as cordoned at t+0.79 s, with the `node.kubernetes.io/unschedulable` taint Kubernetes adds |
| `kubectl delete pod spread-…-6q66w` | the replacement pod appeared at t+1.18 s (predicted and bound on `ksim-demo-worker`, agree); the deleted pod disappeared at t+1.50 s, when its `DELETED` event arrived after graceful termination |
| what-if pod in the UI (2000m / 1024 MiB, tolerates `dedicated=batch`), then Schedule | bound in ksim only, on `ksim-demo-worker3`: score 187 vs 166 for `ksim-demo-worker`; control plane failed TaintToleration, `ksim-demo-worker2` failed NodeUnschedulable and TaintToleration (cordoned) |
| `kubectl scale deploy/web --replicas=7` | 1 more pod, agree |

Final count in the status bar: **10/14 agree, 10/14 within a tie.** All 4 disagreements are pods of the unconstrained `spread` deployment, the only workload with a real choice between two nodes (`ksim-demo-worker` and `ksim-demo-worker2`). Score columns are ksim's kube-default total (LeastAllocated + BalancedAllocation, weight 1 each):

| Pod | ksim node (score) | Real node (ksim's score for it) |
|---|---|---|
| spread-…-mxpcn | worker2 (192) | worker (191) |
| spread-…-6q66w | worker (191) | worker2 (189) |
| spread-…-7z8hr | worker2 (189) | worker (188) |
| spread-…-pph5v | worker (188) | worker2 (185) |

Both schedulers split the 8 pods 4 and 4 between the two workers; they differ on which pod went where. In each disagreement the two nodes were 1 to 3 points apart out of about 190. The cause was not established. Candidates: the order in which the real scheduler took the 8 pods may differ from the order sync saw them; and the real scheduler has scoring ksim lacks (default PodTopologySpread, ImageLocality) and normalizes scores differently. Note that agreement is cumulative: the deleted pod 6q66w stays in the count.

**Docker-to-proxy path.** Tested from the `ksim` image with a second proxy, `kubectl proxy --port 8002 --accept-hosts='^host\.docker\.internal$'`, and `docker run -p 127.0.0.1:3001:3001 ksim serve --host 0.0.0.0 --port 3001 --kube-proxy http://host.docker.internal:8002` (other ports than the README because the native run held 8001 and 3000). Sync reached `watching` with 4 nodes and 32 pods, and saw the `web` scale to 7. Against the default proxy (no `--accept-hosts`) it stayed `reconnecting` with `node list: HTTP 403; pod list: HTTP 403`. With `--network host` and `--kube-proxy http://127.0.0.1:8001`, `curl http://127.0.0.1:3001/api/state` from WSL got no response: the container's loopback is the Docker Desktop VM's, where the open ports were 6550 and 8080, not the WSL proxy.

The UI screenshot `docs/img/ui-live.png` was taken during this run, before the scale to 7 (so it shows 9/13). Its explanation table is a second what-if pod, `what-if-big` (6000m / 8192 MiB, tolerates `dedicated=batch`): `ksim-demo-worker3` 140 vs `ksim-demo-worker` 126. The kind cluster was deleted afterwards.

## Live sync at 5,000 nodes and 50,000 pods

The spec's scale target. Measured on the machine above with the release build, against a stand-in for `kubectl proxy`: a small Python server (not in the repo) that serves 5,000 nodes (16 CPU / 64 GiB, 3 labels) and 50,000 Running pods (100m / 128 MiB, 3 labels, the two default NoExecute tolerations) as paged lists, then a pod watch that sends a status-only `MODIFIED` (new resourceVersion, same spec) every 50 ms and a node `BOOKMARK` every second. `ksim serve --kube-proxy http://127.0.0.1:18001`, timed with `curl -w '%{time_total} %{size_download}'` from WSL. "Before" is the build at commit 2b964c0, run the same way.

| `GET /api/state` | Before | After |
|---|---|---|
| full state (5 requests) | 0.77–0.94 s, 23,167,152 bytes | 0.73–0.76 s, 24,167,152 bytes (NoExecute tolerations now carry their effect in the key) |
| `?since=<current version>` while sync runs (5 requests) | 0.89–1.21 s, 23,167,152 bytes (the full state) | 0.0016–0.0078 s, 240 bytes: `{"unchanged":true,"version":…,"sync":…,"agreement":…}` |
| version over 10 s of status-only events | 149 to 476 | 2 to 2 |

**Browser (Chrome on Windows, http://127.0.0.1:3000, sync running).** First load: the full state arrived 686 ms after navigation and the first node rows were drawn at 797 ms; the two long tasks (parse and first render) took 91 ms and 93 ms. After that every poll was `?since=2`, 2–4 ms and 540 bytes on the wire, and the largest event-loop delay over 5 s was 13 ms. The page showed 5,025 nodes (25 local from `examples/cluster.json`) and `50000, showing 300` running pods. Any real change (a pod added, bound or deleted, a node changed) still costs one full state of about 0.75 s and 24 MB.

**Memory per import and reset.** `POST /api/import/kubectl` of the same 5,000 nodes and 50,000 pods (`kubectl get -o json` shape, 31.5 MB), then `POST /api/reset`, eight times, with `MALLOC_ARENA_MAX=1` so freed memory is reused rather than parked in per-thread malloc arenas. RSS after cycles 2 and 6: before 513 MB and 896 MB (about 96 MB kept per cycle); after 432 MB and 557 MB (about 31 MB per cycle). What stays is the per-id husk of each retired pod and removed node (ids are never reused); labels, selectors, tolerations, names and history are freed. With the default allocator RSS grew about 370 MB per cycle (350 MB after the first, 2,973 MB after the eighth), and in the sync run above it grew from 2,088 MB to 3,043 MB over 15 more full-state requests: each request's temporary JSON lands in whichever worker thread's arena served it, and glibc keeps those arenas.
