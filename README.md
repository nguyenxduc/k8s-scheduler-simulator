# ksim: a Kubernetes scheduler and simulator in C++20

[![CI](https://github.com/nguyenxduc/k8s-scheduler-simulator/actions/workflows/ci.yml/badge.svg)](https://github.com/nguyenxduc/k8s-scheduler-simulator/actions/workflows/ci.yml)

`ksim` decides which node each pod runs on, the way `kube-scheduler` does: queue, filter, score
and bind. One C++ engine runs in three modes:

| Mode | Command | What it does |
|---|---|---|
| **Simulator** | `ksim run`, `ksim compare` | Replays a trace of pods over simulated time, with preemption, node failures and autoscaling, and compares strategies on cost, utilization, waiting time and decision latency |
| **[Web UI](#web-ui)** | `ksim serve` | Shows why each node was chosen or refused, plugin by plugin; follows a real cluster read-only; runs comparisons in the browser |
| **[Real scheduler](#run-as-a-real-scheduler)** | `ksim schedule` | Binds pods on a live cluster as a secondary scheduler (it never evicts), with Prometheus metrics and a [Grafana dashboard](#dashboard) |

- **Algorithms you can swap and compare:** greedy vs knapsack-DP preemption, greedy vs DP
  autoscaling, segment-tree vs linear node search, spreading vs packing.
- **Multithreaded:** a hand-written thread pool filters and scores nodes in parallel, 3.7× the
  throughput on 8 threads with 5,000 nodes. A second pool binds pods without blocking decisions.
- **Deterministic:** the same trace and config give the same simulation, for any thread count.
- **Real data and scale:** replays an Alibaba cluster trace, and synthetic traces up to 1 million
  pods on 10,000 nodes.

Every number below comes from a command listed in [docs/results.md](docs/results.md).

## Try it

With Docker only:

```bash
docker build -t ksim .
docker run --rm ksim                                               # compare four strategies
docker run --rm -p 127.0.0.1:3000:3000 ksim serve --host 0.0.0.0   # web UI at http://localhost:3000
```

In the web UI, pick a **Demo scenario** in the Playground, press **Load scenario** and follow its
note. To build from source see [Quick start](#quick-start); for more Docker options see
[Run with Docker](#run-with-docker).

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
                                    + filter plugins: selector, node affinity,
                                    taints, anti-affinity, schedulable
                         score   ── score plugins: least-allocated / most-allocated /
                                    balanced / node affinity
                                    (threads > 1: filter + score run in parallel over
                                    node-id ranges instead of walking the tree)
                         bind    ── ClusterState (single source of truth, invariants)
                         preempt ── greedy or knapsack DP victim selection
                                                  ▼
                       Autoscaler: greedy or DP cover of pending demand, checked by FFD
                       packing; idle nodes removed after idle_ms
                                                  ▼
                       Metrics: summary.json, timeline.csv, log-bucket histograms
```

`ksim serve` wraps the same engine in a local web layer:

```
 browser (web/*.js) ──HTTP JSON──► Server (cpp-httplib, 127.0.0.1; Host/Origin/Content-Type checks)
                                     ├─► Playground: interactive ClusterState + Scheduler::explain,
                                     │   history, snapshots, kubectl import, ksim-vs-kube predictions
                                     ├─► KubeSync: list-then-watch threads ──GET only──► kubectl proxy
                                     │   └─ feeds live nodes and pods into the Playground
                                     └─► JobRunner: background Simulator runs for the Simulate tab
```

`ksim schedule` puts the same engine to work on a real cluster:

```
                      ┌─ node watch ─┐                        ┌─ bind workers (TaskPool) ─┐
 kubectl proxy ─GET─► │              ├─► inbox ─► owner thread │ POST pods/{name}/binding  ├─► kubectl proxy
                      └─ pod watch ──┘     ▲       │  queue, decide, assume ─► tasks       │
                                           │       └─ scoring workers (ThreadPool)         │
                                           └────────────── bind results ───────────────────┘
```

One thread owns the cluster state, so filtering and scoring read it without locks. Everyone
else appends to the inbox, which the owner swaps out between decisions. A decision is
*assumed* in memory at once and its network call goes to a worker, so the next decision sees
the node as taken and does not wait for the API server. A refused binding gives the room back
and retries the pod with backoff.

The scheduling engine (event loop, queue, scheduler, cluster state, autoscaler) does no I/O.
Files are touched only by the config/trace readers, the CLI, Simulate jobs (traces) and
`Server` (the static `web/` files); the network only by `Server`, `KubeSync`, `KubeBinder` and
`MetricsServer`.

**Plugins.** Every filter and score is a class (`FilterPlugin` or `ScorePlugin` in
[framework.hpp](include/ksim/framework.hpp)) with a name, `applies(pod)`, and `passes` or
`score`. A new rule is one class and one `scheduler.framework().add(...)`; the decision and the
explanation table both pick it up.

**Threads.** `ThreadPool::parallel_for` splits one loop over the scoring threads, which spin
briefly between decisions because a decision takes microseconds. `TaskPool::submit` returns a
`std::future` and serves blocking network calls. They are separate so that a slow API server
never takes a scoring thread.

## Algorithms and why

| Algorithm | Problem it solves | Cost | Measured |
|---|---|---|---|
| **Segment tree** over node free CPU/memory (max per range) | "First node this pod fits on" without scanning every node | O(log n) update; a query skips every range whose max free is too small | 46.5 ns vs 1,511 ns for a linear scan on 10,000 nodes |
| **Min-heap event queue**, ordered by (time, event type, sequence) | Discrete-event time: jump between events instead of ticking; same-millisecond events in a fixed order, so runs are reproducible | O(log n) per event | the 1M-pod run gave an identical summary on three separate runs |
| **Greedy preemption** (kube-scheduler's heuristic: evict lowest priority first, then reprieve) | Make room for a high-priority pod | O(k log k), k pods on the node | 137 ns per node with 8 victims |
| **0/1 knapsack DP** (min-cost cover of missing CPU, memory and GPUs) | The cheapest set of victims, where cost = Σ(priority + 1) | O(k · CPU units · memory units) | 8 victims: 7.5% cheaper than greedy (267.9 vs 289.7) but 48 µs vs 137 ns. 110 victims: the default 100m / 256 MiB grid loses to greedy (1,012.8 vs 999.8) because rounding wastes capacity; a 10m / 64 MiB grid is 10.1% cheaper than greedy (898.4) at 59 ms |
| **First-fit decreasing** bin packing | Place a batch largest-first (`ffd-batch`), verify autoscaler plans | O(n · bins) | 16 items: 7.03 bins in 0.50 µs |
| **Bitmask DP over subsets** (exact, O(3ⁿ), n ≤ 16) | Optimal bin count, as a baseline that shows how far FFD is from optimal | O(3ⁿ) | 16 items: 6.70 bins in 25 ms; FFD uses 4.9% more bins |
| **Unbounded knapsack** (`dp-cover` autoscaler) vs **cheapest-per-unit greedy** | Which node types to buy for the pending pods | O(types · CPU units · memory units) | Alibaba trace: the `dp` strategy (DP preemption + DP autoscaler) costs $13,930 vs $13,948 for kube-default (0.1% less); on the synthetic trace it costs more ($2.92 vs $2.87) |
| **Parallel filter/score** with a deterministic id-order reduce | Score 10,000 nodes per decision within the latency budget | O(n / threads) + O(n) reduce | 191 µs at 1 thread → 51.3 µs at 8 threads (3.7×), identical results |
| **Structure-of-arrays node columns** | The scan reads a few bytes per node instead of whole `Node` objects | same O(n), fewer cache misses | linear scan of 10,000 nodes 3.6× faster than before the change |
| **Log-bucket histogram** (16 sub-buckets per power of two) | p50/p99 latency in fixed memory | O(1) record, 1,024 buckets | exact below 16, otherwise about 3% relative error (bucket midpoint) |

**Which placement wins depends on the workload.** On the Alibaba trace with autoscaling,
packing nodes (`first-fit`) costs **$11,193 vs $13,948** for kube-default's spreading
(20% less) at 87% vs 70% average CPU allocation. Spreading leaves a little free space on
every node, so large pods find no room and the autoscaler buys more nodes.

![CPU allocated over time](docs/img/utilization.png)
![Pending pods over time](docs/img/pending.png)

**Throughput:** placing 10,000 pods on 5,000 nodes goes from 9,500 pods/s on one thread to
34,800 on eight (3.7×), and the P99 decision from 158 µs to 64 µs. On 1,000 nodes the gain ends
at 4 threads: a decision is then so short that coordinating the threads costs as much as it
saves. This measures decisions only; on a real cluster the API server sets the pace.

![Throughput and decision latency by thread count](docs/img/scaling.png)

**Scale:** 1,000,000 pods on 10,000 nodes with 8 threads took 524 s, with decision latency
p50 67 µs and p99 3.3 ms. With 8 threads, filter and score use the parallel range scan,
not the segment tree. Both missed the targets (< 5 min, < 1 ms p99). See
[docs/results.md](docs/results.md) for the likely cause.

## Simplifications vs real kube-scheduler

- Pod anti-affinity is one-directional: a new pod's terms are checked, but the terms of pods already running are not.
- Preemption is immediate: victims vanish and the preemptor binds in the same instant, with no graceful termination period.
- The autoscaler adds nodes with no provisioning delay. It buys a node type for a pod only if the type's labels, zones and taints allow that pod, but it ignores anti-affinity. Pods waiting for new nodes retry at once when nodes are added, skipping their backoff.
- Preemption does not consider a node that is full by pod count (known for synced nodes only): evicting is planned for CPU, memory and GPUs.
- A preempted or evicted pod restarts from scratch with its full duration.
- Victim cost is Σ(priority + 1), with negative priorities counted as 0, not kube-scheduler's ordered list of tie-breakers.
- The run ends when only scale-down checks remain, so an empty tail after the last pod is not billed.
- Preferred node affinity is scored as the matched share of the pod's total weight, not scaled by the best node.
- Resources are CPU, memory and whole GPUs only, as integers (millicores, MiB, devices). GPUs must fit but do not affect the utilization scores or metrics. There is no floating point in any scheduling decision.
- A pending pod with the same requests and constraints as one that just failed in the same scheduling pass is skipped as still unschedulable, so `decision_us_p50`/`decision_us_p99` do not count it.

## Web UI

`ksim serve` starts a local web app at http://localhost:3000. It is inspired by
[kube-scheduler-simulator](https://github.com/kubernetes-sigs/kube-scheduler-simulator), but
it is not a clone: that tool runs the real kube-scheduler on a fake cluster, while ksim runs its
own C++ engine, and its point is comparing algorithms, cost and trace replay.

```bash
build/release/apps/ksim serve            # http://localhost:3000, bound to 127.0.0.1
```

Run it from the repository root: it reads the page from `./web` and the default cluster from
`./examples`.

Flags: `--port N` (default 3000), `--host ADDR` (default `127.0.0.1`), `--web-dir DIR`
(default `web`), `--kube-proxy URL` (start live sync at once), `--cluster FILE` (node types,
default `examples/cluster.json`), `--strategy FILE`. The front end is plain HTML, CSS and
JavaScript in `web/`, with no build step and no CDN.

**Demo scenarios.** The Playground's "Demo scenario" menu loads a prepared cluster and
pods, with a note on what to try: (1) filter then score, (2) node selectors, taints and
anti-affinity, (3) spread vs pack, (4) greedy vs DP preemption, (5) a pod no node can take.
They are snapshot files in `web/scenarios/`; a test checks each one still gives the outcome
its note describes.

**Playground tab.** Add nodes and pods, then press Schedule or Explain. The explanation table
has one row per node: every filter (pass, or the reason it failed), every score plugin (raw
score × weight), the total, and the chosen node. Preemption shows its victims. Each pod keeps
its last 20 attempts. You can change the strategy, export or import a snapshot, and load a
`kubectl get nodes,pods -o json` file. Node affinity has a text form, also used in trace files:
`zone:In:a/b&gpu:Exists|80@disk:In:ssd` means "zone a or b and a gpu label; prefer ssd, weight
80" (`&` joins the requirements of a term, `|` separates terms, `N@` marks a preferred one).

![Playground tab](docs/img/ui-playground.png)

**Simulate tab.** Pick a trace (the bundled sample, the Alibaba sample, or up to 100,000 generated pods), a starting
cluster and strategies. The run is a background job with progress and Cancel. The result is the
`ksim compare` table and two charts: CPU allocated and pending pods over time.

![Simulate tab](docs/img/ui-simulate.png)

### Live sync with a real cluster

ksim never reads kubeconfig, certificates or tokens. `kubectl proxy` does authentication and
TLS, and `ksim serve` sends it only `GET` list and watch requests. It never writes to the cluster.

1. Start a proxy: `kubectl proxy --port 8001`.
2. Start ksim: `build/release/apps/ksim serve --kube-proxy http://127.0.0.1:8001`, or press
   Connect in the Live sync panel.
3. Real nodes and pods appear as read-only `live` objects. Watch events update them within
   about a second.
4. Add what-if nodes and pods on top and schedule them. They exist only in ksim.

To try it on a throwaway cluster, `tools/kind-demo.sh` creates a `kind` cluster (1
control-plane + 3 workers, one labelled `disk=ssd`, one tainted `dedicated=batch:NoSchedule`)
with two deployments, and prints the two commands above. Delete it afterwards with
`kind delete cluster --name ksim-demo`.

![Live sync with a kind cluster](docs/img/ui-live.png)

**ksim vs kube-scheduler.** When sync first sees a real pod Pending, ksim records where it
would place the pod: `kube-default` with default weights, on the live objects only. When the
real scheduler binds the pod, the status bar counts agreement: the same node, and a tie (ksim
gives the real node the same score as its own pick). Disagreements are listed and expected. The
real scheduler has plugins ksim lacks (topology spread, inter-pod affinity, image locality),
breaks ties at random and samples nodes on large clusters. Rules ksim does not model, such as
inter-pod affinity, are listed in the Live sync panel as ignored. Agreement measured on a kind
cluster: [docs/results.md](docs/results.md#live-sync-end-to-end-kind).

## Run as a real scheduler

`ksim schedule` is a secondary scheduler: it places pods whose `spec.schedulerName` is
`cpp-scheduler`, next to the cluster's own scheduler, which keeps every other pod.

```bash
kubectl proxy --port 8001 &
build/release/apps/ksim schedule --api http://127.0.0.1:8001 --threads 4
curl http://127.0.0.1:9464/metrics     # Prometheus text; /healthz answers too
```

Flags: `--scheduler-name NAME`, `--strategy FILE` (placement and weights; preemption and the
autoscaler are ignored), `--threads N` (scoring), `--bind-workers N` (default 4),
`--metrics-host ADDR` and `--metrics-port N` (default 127.0.0.1 and 9464), `--drain-ms N` (default
5000).

`tools/kind-schedule.sh` shows it end to end on a throwaway `kind` cluster: it applies
[examples/k8s/cpp-scheduler-demo.yaml](examples/k8s/cpp-scheduler-demo.yaml), checks where
every pod went, prints the metrics and stops ksim. Results, including a burst past the
kubelet's pod limit with an API outage in the middle:
[docs/results.md](docs/results.md#real-scheduling-end-to-end-kind).

- **What it writes.** One kind of request: `POST .../pods/{name}/binding`, for pods that name
  this scheduler. The body carries the pod's uid, so a pod recreated under the same name is
  refused, not bound by mistake. It never evicts or deletes, and it never sees your credentials;
  the proxy's identity needs to be allowed to create `pods/binding`.
- **What it refuses.** A pod with a hard rule ksim does not model stays Pending and is logged
  with the rule: required inter-pod affinity, anti-affinity beyond one label per node or zone,
  node affinity by field, tolerations of every taint of one effect,
  `DoNotSchedule` topology spread, volume claims, host ports, scheduling gates, resource claims,
  pod-level resources, and extended resources other than `nvidia.com/gpu`.
- **What it does not check.** The required anti-affinity of pods *already running* against the
  new pod. Do not mix such pods with ksim's on the same nodes.
- **Stopping.** SIGINT or SIGTERM: no new decisions, queued bindings get `--drain-ms` to finish,
  exit code 0. `ksim serve` stops cleanly on the same signals.
- **Logs** are one JSON object per line on stderr. **Metrics** cover attempts by result, decision
  and binding latency histograms, pods per queue, and busy time per worker pool.
- **Sharing nodes.** Two schedulers learn of each other's placements only through the watch. If
  ksim and the cluster's own scheduler fill the same node at the same moment, the kubelet rejects
  the pod that no longer fits (`OutOfcpu`). To rule that out, give ksim its own nodes with a taint
  its pods tolerate. For the same reason run one instance per scheduler name; there is no leader
  election.

### Dashboard

[monitoring/](monitoring/) has a Prometheus and a Grafana with a ready dashboard: decisions and
bindings per second, P50/P99 latency, pods per queue and worker utilization.

```bash
build/release/apps/ksim schedule --api http://127.0.0.1:8001 --threads 4 &
docker compose -f monitoring/docker-compose.yml up -d     # Grafana: http://localhost:3001
kubectl apply -f examples/k8s/cpp-scheduler-demo.yaml
kubectl scale deploy web --replicas=100                   # something to look at
docker compose -f monitoring/docker-compose.yml down
```

![Grafana dashboard while the demo deployment is scaled up and down](docs/img/grafana.png)

That is enough with Docker Desktop. On Linux with plain Docker Engine a container cannot reach the
host's 127.0.0.1, so add `--metrics-host 172.17.0.1` (the default `docker0` address) to ksim. The
endpoint has no login, so do not give it a public address. Grafana and Prometheus are published on
127.0.0.1 only; Grafana is view-only and asks for no login.

## Run with Docker

Needs only Docker. The image builds in about a minute and runs as a non-root user.

```bash
docker build -t ksim .
docker run --rm ksim            # four-strategy comparison on the sample trace

# any ksim command; mount a folder to keep the output files. --user runs it as you, so it
# can write to the folder and you own the files (the image's default user is uid 1000)
mkdir -p results
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD/results:/app/results" ksim run --cluster examples/cluster.json \
       --trace examples/sample-trace.csv --strategy examples/strategy-default.json --out results/default

docker run --rm --entrypoint ksim_bench ksim   # micro-benchmarks

docker run --rm -p 127.0.0.1:3000:3000 ksim serve --host 0.0.0.0   # web UI at http://localhost:3000
```

In the container `ksim serve` must listen on `0.0.0.0` for Docker's port mapping to reach it;
`-p 127.0.0.1:3000:3000` still publishes it on the host's loopback only. Map the same port
number on both sides: the server accepts only `localhost`, `127.0.0.1` or `[::1]` with its own
port in the `Host` header.

**Live sync from Docker.** Running ksim natively next to `kubectl proxy` is the recommended
path. From a container, the one path tested (Docker Desktop on Windows, `kubectl proxy` in
WSL2 Ubuntu 24.04) is:

```bash
kubectl proxy --port 8001 --accept-hosts='^host\.docker\.internal$' --reject-methods='^(POST|PUT|PATCH|DELETE)$'
docker run --rm -p 127.0.0.1:3000:3000 ksim serve --host 0.0.0.0 \
       --kube-proxy http://host.docker.internal:8001
```

How it gets there: Docker Desktop routes `host.docker.internal` to the Windows host, and WSL2
forwards the host's `localhost:8001` to the proxy. The proxy still listens on 127.0.0.1 only.
Without `--accept-hosts` it rejects the request's `Host: host.docker.internal` with
`403 Forbidden`, and the Live sync panel shows `node list: HTTP 403`. The flag replaces the
default allow-list (`localhost`, `127.0.0.1`, `[::1]`), so this proxy then serves only that
name; native ksim needs its own proxy on another port. **What it exposes:** every container on
that Docker Desktop can now reach the proxy and read the cluster with your credentials, not
just ksim; `--reject-methods` makes the proxy refuse writes (ksim sends only `GET`). Stop the
proxy when you are done. `--network host` did not work there: on Docker
Desktop the container shares the Docker VM's network, not the WSL distribution's, so its
127.0.0.1:8001 is not the proxy.

## Quick start

Needs a C++20 compiler (GCC 13, Clang 17, or MSVC 2022), CMake ≥ 3.24 and Ninja.
Dependencies (nlohmann/json, cpp-httplib, GoogleTest, Google Benchmark) are fetched by CMake.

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

# micro-benchmarks, and throughput by thread count
build/release/bench/ksim_bench
build/release/bench/ksim_throughput

# web UI at http://localhost:3000 (see "Web UI" above)
$K serve
```

A strategy file picks the placement (`kube-default`, `first-fit`, `best-fit`, `ffd-batch`),
node search (`segtree`, `linear`), `sample_percent` (score only the first N% of feasible
nodes, like kube-scheduler's percentageOfNodesToScore), score weights (`least_allocated`,
`most_allocated`, `balanced_allocation`, `node_affinity`), preemption (`none`, `greedy`,
`dp-knapsack`), autoscaler (`greedy`, `dp-cover`), DP grid sizes and thread count. See
`examples/`. Node types take an optional `gpu` count, and trace files two optional last columns,
`gpu,node_affinity`. Unknown fields in a strategy file are an error, so a misspelled key cannot be silently ignored. To replay the real Alibaba trace or draw the charts, see
[tools/README.md](tools/README.md).

## Testing

`ctest --preset debug` runs the whole suite.

- **Brute-force checks:** the preemption DP, the packing DP and the autoscaler cover DP are each compared against exhaustive search on hundreds of random small cases.
- **Invariants:** with `--check-invariants` (on in most simulator tests), `ClusterState` re-checks after every simulated instant that node allocations equal the sum of their pods' requests, no node is over capacity, and every running pod is on a live node.
- **Determinism:** the same trace gives a byte-identical `summary.json` (wall-clock fields excluded) across repeated runs and across 1 and 8 threads.
- **Edge cases:** oversized pods terminate instead of retrying forever, node failures requeue pods and ignore their stale finish events, malformed input files fail with the file and line, and empty traces produce a valid summary.
- **Live sync and HTTP API:** sync runs against an in-process fake Kubernetes API server (list, chunked watch, bookmarks, `410 Gone` then relist, dropped connections) and asserts that only `GET` was sent. API tests start the server on an ephemeral port and check each endpoint's success and error paths, including malformed and oversized bodies.
- **Real scheduling:** `ksim schedule` runs against the same fake API server, which also accepts bindings: refused, stalled and lost bindings, stale watch events, nodes that vanish or arrive late, draining on shutdown, and a churn test from several threads that checks no node is ever promised more than it has. A test asserts that nothing but `GET` and binding `POST`s was sent.
- **CI** (GitHub Actions): GCC 13 and Clang 17 debug builds, AddressSanitizer + UndefinedBehaviorSanitizer on the full suite, ThreadSanitizer on the threaded, sync, scheduling, server and playground tests, MSVC with `/W4 /WX`, and a Docker job that builds the image, runs the comparison, then starts `ksim serve` in the container and requests `/api/state`.

Design notes: [the simulator spec](docs/superpowers/specs/2026-12-18-k8s-scheduler-simulator-design.md), [the web UI and live sync spec](docs/superpowers/specs/2026-12-19-ksim-web-ui-design.md) and [the real scheduler spec](docs/superpowers/specs/2026-12-23-real-scheduler-design.md).
