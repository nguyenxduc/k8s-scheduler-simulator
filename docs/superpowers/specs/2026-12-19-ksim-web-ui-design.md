# ksim web UI and live cluster sync — design

Date: 2026-12-19. Builds on `2026-12-18-k8s-scheduler-simulator-design.md` (the engine).

## Intent

ksim is a C++20 Kubernetes scheduler simulator with a command-line interface only. This adds a
local web application in the spirit of
[kube-scheduler-simulator](https://github.com/kubernetes-sigs/kube-scheduler-simulator): you
build or import a cluster, schedule pods, and see *why* each pod landed where it did, per node
and per plugin. It also follows a real cluster live and lets you try "what-if" pods against it.

Why: the owner wants a good project, not a demo shortcut. The engine already does the hard
work; this makes its decisions visible and ties it to real Kubernetes state. Being easy to set
up for an interview is explicitly *not* a goal.

How it differs from kube-scheduler-simulator: that tool runs the real kube-scheduler (Go) on a
fake cluster. ksim is its own C++ engine; its point is comparing algorithms (spreading vs
packing, greedy vs DP preemption), cost in dollars, and trace replay. The README says
"inspired by", never "clone of".

## Goals

1. **Playground:** create nodes and pods in a browser, schedule a pod, and see the explain
   result: every node, every filter (pass/fail with a reason), every score plugin (raw score,
   weight, weighted score), the total, and the chosen node. Preemption shows the victims.
2. **Result history:** every scheduling attempt of a pod is kept and viewable.
3. **Strategy switching:** change placement, preemption and score weights, then schedule again.
4. **Live sync:** follow a real cluster through `kubectl proxy` with list-then-watch; real nodes
   and pods appear and update within about a second of the change.
5. **What-if on live state:** add hypothetical pods and nodes on top of the synced cluster and
   schedule them. They exist only in ksim.
6. **ksim vs kube-scheduler:** for a real pod that is Pending, ksim records where *it* would
   place the pod; when the real scheduler binds it, the UI shows both nodes and whether they
   agree.
7. **Simulate tab:** pick a trace and strategies, run, and see the comparison table and
   interactive charts (CPU allocated and pending pods over time).
8. **Snapshots:** export the playground to one JSON file and import it later.
9. Runs as `ksim serve`, natively or in the existing Docker image, at `http://localhost:3000`.

## Non-goals

- Multiple users, login, saving state other than snapshot files.
- Public hosting or a WebAssembly build.
- A YAML editor; custom plugins or extenders.
- Node affinity, preferred (soft) affinities, `PreferNoSchedule`, extended resources (GPUs),
  namespace quotas. Imported objects that use them are loaded with those rules ignored, and the
  UI lists what was ignored.
- Running the real kube-scheduler.

## Anti-goals (failures even if everything else works)

- **Writing to the real cluster.** ksim only issues `GET` list and watch requests. No other
  verb, ever. A test asserts this against the fake API server.
- **Handling credentials.** ksim never reads kubeconfig, certificates or tokens; `kubectl proxy`
  does authentication and TLS.
- **Listening beyond localhost by default.** The server binds `127.0.0.1`; `--host` changes it.
- **Engine results changing because of the UI.** Explain mode must choose exactly what normal
  scheduling chooses (tested), and CLI `run`/`compare` output stays byte-for-byte identical.
- **A front end that outweighs the engine:** no framework, no npm, no build step.

## Constraints

- C++20, the existing CMake presets, CI on GCC 13, Clang 17 and MSVC; sanitizer jobs stay green.
- One new dependency: **cpp-httplib** (header-only, MIT), fetched by CMake with `URL_HASH`
  pinned, HTTP only (no OpenSSL). It provides both the web server and the client for
  `kubectl proxy`.
- Front end: plain HTML, CSS and JavaScript in `web/`, served by `ksim serve`. Charts are
  drawn as SVG by our own code; no CDN, so it works offline.
- Target scale for live sync: 5,000 nodes and 50,000 pods without the UI becoming unusable.

## Approaches considered

**Where the simulation runs.**
- A. WebAssembly in the browser, static page on GitHub Pages: public link, single-threaded,
  needs Emscripten.
- **B. Local C++ server plus web page (chosen):** native speed, a real HTTP API in C++, matches
  kube-scheduler-simulator's local Docker model. The owner wanted it to run locally, like that
  tool.
- C. Precomputed results only: not a simulator; rejected.

**Real cluster import.**
- None; offline `kubectl get -o json` file only; one-time import; **continuous sync (chosen)**.
  The owner chose continuous sync because it makes the project better, setup cost aside.
  Offline file import comes almost free from the same parser and is included.

## Design

### 1. Explain mode (engine)

New `Scheduler::explain(PodId) -> Explanation`, read-only (does not bind). For every node:

- Filters in kube-scheduler order — NodeUnschedulable, NodeResourcesFit, NodeSelector,
  TaintToleration, PodAntiAffinity — each with pass/fail and a reason string, for example
  `needs 2000m CPU, 1500m free` or `taint dedicated=gpu not tolerated`. All filters are
  evaluated, not just the first failure, so the table is complete.
- For `kube-default`: each score plugin's raw 0–100 score, its weight, and the weighted score,
  then the total. Plugins already return 0–100, so there is no separate normalize step; the UI
  says so.
- For `first-fit` / `best-fit`: the placement rule's reason instead of scores (first feasible
  node by id; least free resources after placement).
- With `sample_percent < 100`: which feasible nodes were scored and which were skipped.
- The chosen node, or why none: no feasible node, then preemption's plan (victims and the
  node) if preemption is on.

Property test: on random clusters and strategies, `explain().chosen` equals the node
`schedule_one` binds. Explain does a full scan without the segment tree; its cost doesn't
matter at playground scale.

### 2. Playground state

One `Playground` object owns a `ClusterState`, the current `StrategyConfig`, the history, and
a monotonically increasing `version` that changes on every mutation. One mutex guards it;
HTTP handlers and sync threads take it.

- Objects carry an origin: `live` (from sync) or `local` (made in the UI or from a snapshot).
- `live` objects are read-only in the UI; only sync changes them.
- Playground pods have no duration: they run until deleted. Time does not advance in the
  playground; durations matter only in the Simulate tab.
- Scheduling a pod binds it in ksim only.
- History: per pod, up to the 20 most recent attempts: wall time, strategy name, chosen node
  or failure, and the full explanation.
- Nodes with arbitrary sizes (from sync or the UI) must be addable without a predefined node
  type; how `ClusterState` supports that is left to the builder.

### 3. Live sync

`ksim serve --kube-proxy http://127.0.0.1:8001` (or the Sync panel's Connect button) starts it.
The user runs `kubectl proxy` themselves.

- **List-then-watch,** separately for nodes and for pods, each on its own thread:
  1. `GET /api/v1/nodes` (and `/api/v1/pods`), remember `metadata.resourceVersion`.
  2. Reconcile the full list against current `live` objects by UID: add, update, remove.
  3. `GET ...?watch=true&resourceVersion=<rv>&allowWatchBookmarks=true`, read the chunked
     stream of newline-delimited JSON events: `ADDED`, `MODIFIED`, `DELETED`, `BOOKMARK`
     (update the remembered version only), `ERROR`.
     The watch URL also carries `timeoutSeconds=50`, so the API server ends each watch before
     the 60 s read timeout that catches a frozen proxy; ksim then re-watches from the last version.
  4. On `410 Gone` or an `ERROR` event with code 410: go back to step 1.
  5. On a dropped connection: reconnect from the last version, with backoff 1 s doubling to
     30 s; after a successful event, reset the backoff.
- **Mapping:**
  - Node: `status.allocatable` cpu and memory, `metadata.labels`, `spec.taints` with effect
    `NoSchedule` or `NoExecute`, `spec.unschedulable` maps to `schedulable = false`.
  - Pod: requests summed over `spec.containers` (init containers: the max of those and the
    sum, as Kubernetes does; native sidecar init containers, `restartPolicy: Always`, add to the
    sum and to every init container after them), `spec.priority`, `spec.nodeSelector`, `spec.tolerations`, labels,
    `spec.nodeName` (bound if set). Pods in phase `Succeeded` or `Failed` hold no resources
    and are dropped. Required pod anti-affinity with one `matchLabels` term and topology key
    `kubernetes.io/hostname` or `topology.kubernetes.io/zone` maps to the engine's
    `AntiAffinity`; anything else is recorded as ignored.
  - Quantities: CPU `500m`, `2`, `0.5`; memory `Ki Mi Gi Ti`, `k M G T`, plain bytes and
    exponents (`1e9`). CPU rounds up to millicores; memory requests round up and allocatable
    rounds down to MiB, so ksim never thinks a pod fits when it doesn't.
  - Tolerations: `Equal` matches key and value; `Exists` with a key matches any value; no key
    with `Exists` tolerates every taint. A toleration with an effect matches only taints with
    that effect (an empty effect matches both); the mapping carries a NoExecute effect in the key. The engine's toleration check is extended to match
    (today it supports exact key=value only).
  - Pods with no requests count as zero; the engine must accept that without breaking
    invariants.
- **Ownership on conflict:** sync wins for `live` objects. If a `live` node disappears, `local`
  pods bound to it go back to pending. If a `live` node shrinks below what `local` pods use,
  those pods go back to pending (newest first) until it fits.
- **Status** shown in the UI: disconnected / listing / watching / reconnecting, last event
  time, resource versions, reconnect count, counts of objects, and the list of ignored rules.
- **Offline import:** the same mapping loads a saved `kubectl get nodes,pods -o json` file as
  `local` objects.

### 4. HTTP API (JSON, served by `ksim serve`)

| Method and path | Purpose |
|---|---|
| `GET /api/state` | Nodes, pods, strategy, sync status, `version`, agreement counts and the last 500 disagreements. `?since=<version>` returns `304` when unchanged; while sync runs it returns only `{"unchanged": true, "version", "sync", "agreement"}` instead, since sync status changes without a version bump |
| `POST /api/nodes` | Add a local node (size, labels, taints, or a node type from the loaded cluster) |
| `DELETE /api/nodes/{name}` | Remove a local node; its pods go back to pending |
| `POST /api/pods` | Add a local pod |
| `DELETE /api/pods/{id}` | Remove a local pod |
| `POST /api/pods/{id}/schedule` | Explain then bind if a node was chosen; returns the explanation |
| `POST /api/pods/{id}/explain` | Explanation only, no bind |
| `GET /api/pods/{id}/history` | Attempt history |
| `PUT /api/strategy` | Replace the strategy (same JSON as strategy files) |
| `POST /api/reset` | Clear local objects (keeps live ones) |
| `GET /api/snapshot` / `POST /api/snapshot` | Export / import a snapshot |
| `POST /api/import/kubectl` | Load a `kubectl get -o json` document |
| `POST /api/sync/start`, `POST /api/sync/stop` | Live sync control |
| `POST /api/simulate` | Start a Simulate job; returns a job id |
| `GET /api/jobs/{id}` / `DELETE /api/jobs/{id}` | Progress and results / cancel |

Errors return `400` with `{"error": "..."}` using the existing `InputError` messages. Request
bodies are limited to 50 MB (a large `kubectl get -o json` document). The UI polls
`/api/state?since=` once a second.

### 5. Simulate tab

- Trace: the bundled sample, the bundled Alibaba sample, or "generate N pods" (`N` up to
  100,000, using the existing generator). Cluster: the bundled example or the current
  playground's nodes as the starting cluster.
- Strategies: any subset of the bundled strategy files, plus the current playground strategy.
- Runs as a background job, one at a time; the Simulator gets a progress callback (simulated
  time / last arrival) and a cancel flag checked between events. The real Alibaba sample takes
  minutes, so the UI shows progress and a Cancel button.
- Result: the same columns as `ksim compare`, plus each run's timeline for the charts.

### 6. Web UI

Two tabs plus a status bar.

- **Playground:** node list (CPU and memory bars, pods, origin badge, taints, labels); pod
  form; pending and running pod lists; Schedule / Explain buttons; the explanation table
  (rows = nodes, columns = filters then scores then total; chosen row highlighted; failed
  filter cells show the reason); history drawer; strategy panel; snapshot export/import;
  "import kubectl JSON".
- **Simulate:** the controls from section 5, the comparison table (cheapest highlighted), and
  two line charts with hover tooltips, one line per strategy.
- **Status bar:** sync state and the ksim-vs-kube agreement count (for example `37/40 agree`),
  with the disagreements listed.
- Charts follow the `dataviz` method: one axis, fixed categorical colours, a legend, and a
  table view.

### 7. Packaging

- `ksim serve [--port 3000] [--host 127.0.0.1] [--web-dir DIR] [--kube-proxy URL] [--cluster FILE] [--strategy FILE]`.
- The Docker image adds `web/` and documents `docker run -p 127.0.0.1:3000:3000 ksim serve --host 0.0.0.0`.
  Reaching the host's `kubectl proxy` from Docker differs by platform; the README documents
  the paths actually tested, and recommends running natively for live sync.
- CI: unit and API tests in every job; the Docker job also starts `ksim serve` and requests
  `/api/state`.

### 8. Testing

- Explain equals decide (property test, random clusters and strategies).
- Quantity parser: table of real-world values and invalid inputs.
- Mapping: recorded Node and Pod JSON fixtures, including ignored rules and init containers.
- Sync against an in-process fake API server (cpp-httplib) that serves list and chunked watch:
  add/modify/delete events, bookmarks, `410 Gone` then relist, a dropped connection then
  reconnect, and an assertion that only `GET` was ever requested.
- Conflict rules: a live node deleted or shrunk under local pods.
- HTTP API: the server on an ephemeral port, each endpoint's success and error path.
- ThreadSanitizer job includes the sync and API tests.
- Manual end-to-end: a `kind` cluster in WSL2 with a few nodes and deployments; a
  `tools/kind-demo.sh` script creates it. Results recorded in `docs/results.md`.

## Rules settled after the builder check

These close the gaps a builder read-through found. All are my calls.

1. **ksim-vs-kube predictions (goal 6).**
   - Sync keeps a second `ClusterState`: a mirror of live objects only. Predictions run on the
     mirror, so what-if objects never skew them.
   - The strategy is always `kube-default` with default weights, the closest to the real
     scheduler, whatever the playground strategy is.
   - A prediction is made once, when sync first sees the pod Pending. Pods first seen in the
     same batch are predicted in arrival order, and each prediction is held in the mirror as a
     tentative binding, so a 500-pod scale-up spreads like the real scheduler would. A
     tentative binding is replaced when the real binding arrives, or dropped if the pod is
     deleted.
   - Stored per pod: the predicted node, its total score, and the score ksim gives the node the
     real scheduler chose. Not the full explanation.
   - Agreement is shown two ways: exact (same node) and tie (the real node's ksim score equals
     the best score). Disagreements are expected and shown as-is: the real scheduler has
     plugins ksim lacks (topology spread, inter-pod affinity, image locality), breaks ties at
     random, and samples nodes on large clusters. The UI says this.
2. **Live pods are never preemption victims in ksim.** Sync would put them straight back.
   Preemption skips them, and explain applies the same rule. When a real binding lands on room
   that local pods are using, the local pods go back to pending, newest first.
3. **Real bindings that don't fit.**
   - Sync binds live pods with a forced bind that may over-commit a node. Free resources can go
     negative on that node only.
   - An over-committed node fails NodeResourcesFit for every new pod. Its scores are clamped to
     0..100, and the UI marks it over-committed.
   - The invariant check allows over-commit only on nodes holding live pods.
   - The CLI never calls the forced bind, so `run`/`compare` output is unchanged.
   - A pod naming a node ksim hasn't seen yet is held as "waiting for node", and bound when the
     node arrives.
4. **Cost of playground nodes in Simulate.**
   - Each node has an editable hourly price. Local nodes made from a node type take its price.
     Live nodes start unpriced.
   - If any node in the starting cluster is unpriced, the cost column shows "N/A" and says
     which nodes.
   - The autoscaler buys node types from the cluster file given by `--cluster` (default
     `examples/cluster.json`).
5. **Snapshots.**
   - Export holds the strategy and every node and pod, with live objects written as local and
     node prices included. History is not included.
   - Import replaces all local objects, and is refused while sync is connected, so names never
     collide.

## Decided by the owner

- A local web app like kube-scheduler-simulator, reached at `localhost:3000`.
- Real cluster import is in, with continuous sync.
- Optimize for a good project, not for interview setup convenience.

## My calls (check these)

- Server-side C++ (approach B) rather than WebAssembly.
- `kubectl proxy` for auth and TLS instead of a TLS client in C++.
- Live objects are read-only; what-if objects sit on top; sync wins conflicts.
- Playground pods have no duration; time stands still in the playground.
- Polling once a second instead of server-sent events.
- Forms instead of a YAML editor; hand-written SVG charts.
- Simulate runs as a cancelable background job.
- History capped at 20 attempts per pod; request bodies capped at 50 MB.
- The ksim-vs-kube agreement view (goal 6) is included.

## Left to the builder

- How `ClusterState` represents nodes without a node type.
- File layout under `src/`, `apps/` and `web/`, and the snapshot JSON field names.
- Visual design of the page, within the dataviz rules.
- Which kube-scheduler fields beyond those listed to surface in the UI.
