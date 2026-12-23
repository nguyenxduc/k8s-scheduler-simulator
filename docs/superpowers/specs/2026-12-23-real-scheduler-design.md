# ksim as a real scheduler: design

Status: approved 2026-12-23. Builds on the engine and web UI specs in this folder.

## Why

ksim simulates and explains scheduling but never places a real pod, and its thread pool is only
proven by one latency number. After this work an observer can watch ksim place real pods on a kind
cluster, read its metrics, and see how throughput scales with threads.

## Goals

1. `ksim schedule`: a working secondary scheduler for pods with `schedulerName: cpp-scheduler`.
2. Engine: GPU resource, node affinity, plugin interface, contiguous node columns (SoA), futures.
3. A throughput benchmark (pods/s, P50, P99 at 1/2/4/8 threads) with a chart.

Non-goals: gang scheduling, preemption on a real cluster, volumes, leader election, replacing
kube-scheduler for system pods.

## Approaches considered for the live state

- **Shared state under a `shared_mutex`.** Simple, but a decision holds the read lock while the
  watch waits, and binding needs the write lock for every pod.
- **Copy a snapshot per cycle.** What kube-scheduler does (incrementally). A full copy of 5,000
  nodes per pod costs more than the decision itself.
- **One owner plus a double-buffered inbox (chosen).** Only the scheduling thread touches the
  cluster state. Watch threads and bind workers append events to an inbox; the scheduling thread
  swaps the inbox out under a short lock and applies it between decisions. Filter and score workers
  read the state while its owner waits for them, so they need no lock at all.

## Engine

- **GPU.** `Resources` gains `gpu` (whole devices, 0 by default). It is a hard constraint in the
  fit check, the node search, preemption and the autoscaler. As in kube-scheduler's defaults it does
  not take part in LeastAllocated, MostAllocated or BalancedAllocation. JSON: optional `gpu`.
  Kubernetes: `nvidia.com/gpu`.
- **Node affinity.** Required terms (any term; every requirement in it) and preferred weighted
  terms; operators In, NotIn, Exists, DoesNotExist, Gt, Lt. One text form everywhere:
  `[weight@]key:Op[:v1/v2][&key:Op...]`, terms joined by `|`; a weight marks a preferred term.
  Preferred score: matched weight as a percentage of the pod's total weight. (kube-scheduler scales
  by the best node instead, which needs a second pass over all nodes.)
- **Trace CSV.** The nine-column header still works. Two optional trailing columns, always
  together: `gpu,node_affinity`. The writer emits them only when some pod uses one.
- **Plugins.** `FilterPlugin` and `ScorePlugin` interfaces, held in order by a `Framework`.
  `applies(pod)` lets a plugin sit out a pod it has no opinion on (kube-scheduler's PreFilter Skip).
  The explanation is produced from the same registry as the decision.
- **Node columns.** `ClusterState` mirrors what the hot loop reads (free, allocated, allocatable,
  availability) into contiguous arrays, refreshed in the one place every change already goes through.
- **Threads.** `parallel_for` takes a grain and hands out chunks dynamically. A separate `TaskPool`
  offers `submit()` returning `std::future`: blocking network calls must not occupy scoring threads.

## `ksim schedule`

`ksim schedule --api http://127.0.0.1:8001 [--scheduler-name N] [--strategy FILE] [--threads N]
[--bind-workers N] [--metrics-host ADDR] [--metrics-port N] [--drain-ms N]`

- Talks to `kubectl proxy`, as the live sync does: ksim never sees a kubeconfig or a token.
- **The only write is `POST .../pods/{name}/binding`**, only for pods that name this scheduler. The
  body carries the pod's uid, so a recreated pod with the same name is never bound by mistake.
  `ksim serve` still sends GET only.
- Decide, assume the pod on the node in memory, hand the POST to a bind worker, decide the next pod.
  A failed POST releases the assumption and puts the pod in backoff.
- A pod with a hard rule ksim does not model (pod affinity, complex anti-affinity, a DoNotSchedule
  topology spread, volume claims, host ports, scheduling gates, other extended resources, resource
  claims) is left pending and logged. Binding it could break the rule.
- Preemption is off: evicting would be a second kind of write.
- SIGINT and SIGTERM: stop deciding, let queued binds finish within `--drain-ms`, join every
  thread, exit 0. `ksim serve` stops cleanly on the same signals.
- Logs: one JSON object per line on stderr. `/metrics` (Prometheus text) and `/healthz`, on 127.0.0.1
  unless `--metrics-host` says otherwise. `monitoring/` holds a Prometheus and Grafana for them.

## Benchmark

10,000 pods onto 1,000 and 5,000 nodes with 1, 2, 4 and 8 threads, median of repeated runs; pods/s
and exact P50/P99 per decision. Results go in `docs/results.md` with a chart, whatever they show.

## Order of work

1. ThreadPool grain, TaskPool, tests.
2. Node columns. 3. GPU. 4. Node affinity. 5. Plugin framework. (Each keeps the suite green.)
6. Config, trace, Kubernetes mapping, web UI for the new fields.
7. Queue additions, metrics, logging, `LiveScheduler`, CLI, signals.
8. Benchmark and chart. 9. End-to-end on kind, sanitizers, README.
