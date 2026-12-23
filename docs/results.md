# Measured results

Every number in the README comes from this file. Each section gives the command that produced it; rerun the command to check.

## Machine

- CPU: AMD Ryzen 7 H 255 w/ Radeon 780M Graphics (16 logical CPUs), 15 GiB RAM
- OS: Ubuntu 24.04.5 LTS under WSL2 (kernel 6.6.87.2-microsoft-standard-WSL2)
- Compiler: c++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0; cmake version 3.28.3
- Build: `cmake --preset release && cmake --build --preset release` (Release, `-O3`). Below, `ksim` is `build/release/apps/ksim` and `ksim_bench` is `build/release/bench/ksim_bench`.

Wall-clock numbers vary between runs by roughly ±10% on this machine. Simulation results (everything except wall-clock and decision-time fields) are deterministic: the 1M-pod run gave an identical summary on three separate runs, the last one after the engine changes described below.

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
------------------------------------------------------------------------------
Benchmark                                    Time             CPU   Iterations
------------------------------------------------------------------------------
BM_Search/linear/1000                      187 ns          187 ns      1397270
BM_Search/linear/10000                    1511 ns         1397 ns       196416
BM_Search/segtree/1000                    34.1 ns         31.5 ns      8999341
BM_Search/segtree/10000                   46.5 ns         42.9 ns      6506473
BM_Preempt/greedy/8                        137 ns          125 ns      2242830 cost=289.688
BM_Preempt/greedy/32                       407 ns          376 ns       736746 cost=514.812
BM_Preempt/greedy/110                     1297 ns         1197 ns       235358 cost=0.999812k
BM_Preempt/dp/8                          47839 ns        44160 ns         6566 cost=267.875
BM_Preempt/dp/32                        186561 ns       172160 ns         1624 cost=516.938
BM_Preempt/dp/110                       686980 ns       634107 ns          445 cost=1.01281k
BM_Preempt/dp_fine/8                   1948844 ns      1848976 ns          147 cost=267.875
BM_Preempt/dp_fine/32                  8174637 ns      7728297 ns           38 cost=496.938
BM_Preempt/dp_fine/110                59243937 ns     55222605 ns            5 cost=898.375
BM_Packing/ffd/10                          257 ns          241 ns      1184672 bins=4.61
BM_Packing/ffd/14                          409 ns          384 ns       750499 bins=6.21
BM_Packing/ffd/16                          497 ns          467 ns       593210 bins=7.03
BM_Packing/optimal/10                    44171 ns        44067 ns         6488 bins=4.48
BM_Packing/optimal/14                  2892218 ns      2926244 ns           91 bins=5.99
BM_Packing/optimal/16                 24942678 ns     25061680 ns           11 bins=6.7
BM_ScheduleOne/threads:1                   191 us          192 us         1460
BM_ScheduleOne/threads:2                  90.4 us         90.7 us         3058
BM_ScheduleOne/threads:4                  55.7 us         55.9 us         3958
BM_ScheduleOne/threads:8                  51.3 us         49.6 us         6531
```

- `BM_Search`: first node that fits, on a ~90%-full cluster; query sizes cycle 100m-1000m.
- `BM_Preempt`: one node with k lower-priority pods; `cost` = mean total victim cost (sum of priority+1) over 16 random nodes. `dp` uses the default 100m / 256 MiB grid, `dp_fine` 10m / 64 MiB.
- `BM_Packing`: `bins` = mean over 100 random instances, bin 4000m / 16 GiB.
- `BM_ScheduleOne`: one kube-default decision on 10,000 nodes, by thread count.

**What the contiguous node columns changed.** Free and allocatable resources moved from the `Node` objects into one array per field. Medians of 3 repetitions, built and run on the same day at commit `728c155` (before) and with the columns, GPU and plugin work (after): a linear scan of 10,000 nodes went from 5,231 ns to 1,443 ns, and `BM_ScheduleOne` from 257 to 192 µs at 1 thread and from 73 to 54 µs at 8. The segment-tree query became about 6% slower (41.6 to 44.2 ns), the cost of a third resource.

## Placement throughput by thread count

```
build/release/bench/ksim_throughput > results/throughput.csv
python3 tools/plot_scaling.py results/throughput.csv --out docs/img/scaling.png
```

10,000 mixed pods (100m-450m, 128-1,024 MiB, a quarter of them with a node selector) placed one at a time on an empty cluster with kube-default scoring. This is the decision and the in-memory bind, without API calls. Each row is the round with the median throughput out of 5; P50 and P99 are exact, over the 10,000 decisions of that round. The program also checks that every thread count puts every pod on the same node.

```
nodes,threads,pods_per_s,p50_us,p99_us
1000,1,47682,18.6,36.8
1000,2,92867,9.5,21.1
1000,4,139493,6.3,19.4
1000,8,136770,6.9,20.7
5000,1,9542,92.3,157.9
5000,2,18932,45.5,101.6
5000,4,30649,29.5,55.7
5000,8,34835,26.9,63.8
```

![Throughput and decision latency by thread count](img/scaling.png)

Two threads double the throughput at both sizes. On 5,000 nodes 8 threads reach 3.7 times one thread. On 1,000 nodes the gain stops at 4 threads (2.9 times): a decision is then about 6 µs, and handing out chunks and waiting for the last thread takes a growing share of it. The CPU has 8 physical cores, so 8 threads also compete with everything else on the machine. A second run gave the same picture (within 5%, except P99 on 5,000 nodes, which moved by up to 15%).

## Scale run: 1M pods on 10,000 nodes

Measured at commit `96b177b`, once, on a desktop with light use at the same time.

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
wall_total_ms: 537183
decision_us_p50: 67
decision_us_p99: 3342
run wall=524.26s maxrss=807048KB
```

Targets were < 5 minutes wall and < 1 ms decision p99. **Both were missed:** 524 s wall and 3.3 ms p99. This run was not profiled. The likely cost is retries rather than single decisions: each cluster change sends unschedulable pods back through filtering, and each failed high-priority pod searches all 10,000 nodes for preemption victims (17,202 evictions). One clean decision on 10,000 nodes takes 51 µs at 8 threads (`BM_ScheduleOne` above).

**Compared with the first measurement,** before the node columns and the plugin framework: 960 s wall, p50 270 µs, p99 2.7 ms, 672 MB. The run is now 1.8 times as fast and the median decision 4 times, but p99 is worse and memory is up by a fifth. The simulated outcome (every line above from `pods_total` to `sim_end_ms`) is identical.

`wall_total_ms` (the simulator's own steady_clock) reads 537 s, longer than the 524 s the OS measured for the whole process, which is impossible. This is likely WSL2 clock drift under load, so the OS figure is the one quoted.

## Derived figures quoted in the README

Rounded or computed from the raw numbers above:

| README figure | Computation |
|---|---|
| segment tree 46.5 ns vs linear 1,511 ns | `BM_Search/*/10000` |
| DP preemption 7.5% cheaper at 8 victims | (289.688 − 267.875) / 289.688 |
| default-grid DP 1,012.8 vs greedy 999.8 at 110 victims | `BM_Preempt/dp/110` 1.01281k vs `greedy/110` 0.999812k |
| fine-grid DP 10.1% cheaper at 110 victims (898.4, 59 ms) | (999.812 − 898.375) / 999.812; `dp_fine/110` 59243937 ns |
| FFD 7.03 bins in 0.50 µs; optimal 6.70 in 25 ms; FFD 4.9% more bins | `BM_Packing/*/16`: 497 ns, 24942678 ns; 7.03 / 6.7 |
| `dp` strategy 0.1% cheaper on the real trace | (13947.57 − 13930.20) / 13947.57 |
| first-fit 20% cheaper than kube-default on the real trace | (13947.57 − 11192.90) / 13947.57 |
| parallel score 3.7× at 8 threads | 191 µs / 51.3 µs (`BM_ScheduleOne`) |
| 9,500 to 34,800 pods/s on 5,000 nodes (3.7×) | 34835 / 9542, throughput table |
| scale run 524 s, p99 3.3 ms | `run wall=524.26s`, `decision_us_p99: 3342` |

## Real scheduling end-to-end (kind)

Run on 2026-12-23 on the machine above: Docker engine 28.5.2, kind node image `kindest/node:v1.37.0`, release build.

```
KSIM=build/release/apps/ksim tools/kind-schedule.sh
```

The script creates 1 control plane and 3 workers (`worker` has `disk=ssd`, `worker3` is tainted), starts `ksim schedule`, applies `examples/k8s/cpp-scheduler-demo.yaml` and checks the outcome. All 10 pods that should run were bound by ksim and reached Running: `db` (required affinity) on the ssd node only, `cache` (anti-affinity) on two different nodes, `web` (preferred affinity) on the ssd node. `too-big` (1,000 CPUs) and `not-modelled` (a `DoNotSchedule` topology spread) stayed Pending. SIGTERM ended ksim with exit code 0.

**Burst with an outage,** done by hand on the same kind of cluster, `--threads 2 --bind-workers 16`: a deployment scaled from 0 to 230 pods, and `kubectl proxy` killed for 4 seconds about 4 seconds later.

- Room for 206: the kubelet limit is 110 pods per node, two workers are untainted, and 14 pods already ran there. Afterwards both workers had exactly 110 pods, every bound pod was Running, and the other 24 were Pending.
- 209 bindings were attempted: 206 succeeded, and 3 for one pod failed during the outage (`Failed to read connection`, then `Could not establish connection`). That pod went through backoff and was bound once the proxy was back.
- Mean decision time 8.6 µs on 4 nodes (2.04 ms / 237), mean binding round trip 57 ms with up to 16 in flight. The API server, not the decision, sets the pace on a real cluster.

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
