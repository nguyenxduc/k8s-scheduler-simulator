# ksim Web UI and Live Sync Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A local web app (`ksim serve`, `localhost:3000`) that explains every scheduling decision per node and plugin, follows a real cluster through `kubectl proxy`, and runs strategy comparisons in the browser.

**Architecture:** The engine gains explain mode and a few `ClusterState` operations. A `Playground` object owns the interactive cluster plus a live-only mirror; a `KubeSync` client feeds it through list-then-watch; a `JobRunner` runs Simulate jobs; an HTTP server built on cpp-httplib exposes all of it as JSON and serves a no-build HTML/JS front end from `web/`.

**Tech Stack:** C++20, CMake presets, nlohmann/json, cpp-httplib (new), GoogleTest, plain HTML/CSS/JS with hand-written SVG.

**Spec:** `docs/superpowers/specs/2026-12-19-ksim-web-ui-design.md`

## Global Constraints

- C++20; builds clean under the existing warning flags (`-Wall -Wextra -Wpedantic -Werror`, MSVC `/W4 /WX /permissive-`) on GCC 13, Clang 17, MSVC.
- One new dependency: cpp-httplib, header-only, fetched by `FetchContent` with `URL` and `URL_HASH SHA256=...` pinned to the latest release at implementation time; HTTP only, no OpenSSL. Its headers are included as SYSTEM so its warnings do not fail the build.
- ksim only ever sends `GET` to the Kubernetes API. No other verb.
- ksim never reads kubeconfig, certificates or tokens.
- `ksim serve` binds `127.0.0.1` unless `--host` is given.
- CLI `gen`/`run`/`compare` output stays byte-for-byte identical (existing CLI tests are the check).
- Front end: plain HTML, CSS, JS in `web/`; no framework, npm, build step or CDN.
- History: at most 20 attempts per pod. Request bodies: at most 50 MB. Generated Simulate traces: at most 100,000 pods.
- Sync backoff: 1 s doubling to 30 s, reset after a successful event.
- Target scale for sync: 5,000 nodes, 50,000 pods.

## Review Focus

1. **Watch events split across HTTP chunks**, or several events in one chunk: each newline-delimited event must be applied exactly once (test in Task 6).
2. **Malformed or oversized request bodies** (bad JSON, wrong types, a 60 MB upload): `400` with a message or `413`, never a crash (test in Task 8).
3. **UI requests racing sync events**: state reads stay consistent while watch threads mutate (TSan job runs the sync and API tests, Task 6 and 8).
4. **A pod synced before its node, and a node deleted while live pods are on it**: waiting-for-node then bound; pods released, no invariant break (test in Task 5).
5. **Changing the strategy while pods are running**: running pods stay put; only new decisions use it (test in Task 4).

---

### Task 1: Engine support for live objects

**Files:**
- Modify: `include/ksim/model.hpp`, `include/ksim/cluster_state.hpp`, `src/cluster_state.cpp`, `src/plugins.cpp`, `src/preemption.cpp`
- Test: `tests/test_cluster_state.cpp`, `tests/test_filters.cpp`, `tests/test_preemption.cpp`

**Interfaces:**
- Produces:
  - `inline constexpr std::uint32_t kNoNodeType = UINT32_MAX;` (model.hpp)
  - `struct NodeSpec { std::string name; Resources allocatable; Labels labels; std::vector<KeyValue> taints; bool schedulable = true; bool allow_overcommit = false; };`
  - `Node` gains `bool allow_overcommit = false;` `Pod` gains `bool evictable = true;`
  - `NodeId ClusterState::add_node(const NodeSpec& spec, SimTime now);` — `type_index = kNoNodeType`; throws `std::invalid_argument` on a duplicate alive name.
  - `void ClusterState::update_node(NodeId id, const NodeSpec& spec);` — replaces allocatable, labels, taints, schedulable, allow_overcommit; re-indexes anti-affinity for its running pods; updates totals; notifies listeners.
  - `void ClusterState::bind(PodId, NodeId, SimTime, bool force = false);` — `force` skips only the fit check, and only when the node has `allow_overcommit`.
  - `void ClusterState::retire(PodId);` — Pending or Running to Succeeded (releasing if Running).
  - Toleration wildcard: a toleration whose value is `*` matches any value of its key; key `*` matches every taint.
  - `victims_greedy` / `victims_dp` never select a pod with `evictable == false`.
  - `check_invariants()` accepts over-allocation only on nodes with `allow_overcommit`.

- [ ] **Step 1: Write failing tests**

```cpp
TEST(ClusterStateTest, CustomNodeHasNoTypeAndKeepsName) {
  ClusterState s({});
  NodeId n = s.add_node(NodeSpec{.name = "worker-1", .allocatable = {4000, 8192}}, 0);
  EXPECT_EQ(s.node(n).name, "worker-1");
  EXPECT_EQ(s.node(n).type_index, kNoNodeType);
  EXPECT_THROW(s.add_node(NodeSpec{.name = "worker-1", .allocatable = {1, 1}}, 0), std::invalid_argument);
}
TEST(ClusterStateTest, UpdateNodeReindexesZone) {
  // node in zone a with a running pod labelled app=x; update the zone label to b;
  // anti_affinity_count("zone","a",{"app","x"}) == 0 and ("zone","b",...) == 1; invariants hold.
}
TEST(ClusterStateTest, ForcedBindOvercommitsOnlyAllowedNodes) {
  // allow_overcommit node of 1000m: force-bind two 800m pods -> free cpu -600, check_invariants() == nullopt;
  // on a node without allow_overcommit, bind(..., force=true) of a non-fitting pod throws std::logic_error.
}
TEST(ClusterStateTest, RetirePendingAndRunning) {
  // retire pending -> Succeeded; retire running -> Succeeded and node allocation released.
}
TEST(FiltersTest, TolerationWildcards) {
  // taint gpu=a: toleration {"gpu","*"} passes; {"*","*"} passes; {"gpu","b"} fails.
}
TEST(PreemptionTest, NonEvictablePodsAreNeverVictims) {
  // node full of priority-0 pods, all evictable=false; priority-10 preemptor:
  // victims_greedy and victims_dp both return nullopt.
}
```

- [ ] **Step 2: Run** `ctest --preset debug -R "ClusterStateTest|FiltersTest|PreemptionTest"`. Expected: build fails (new names) — that is the RED.
- [ ] **Step 3: Implement** the interfaces above. `update_node` must unindex the node's running pods before changing labels and re-index after.
- [ ] **Step 4: Run** `ctest --preset debug`. Expected: all pass, including the existing CLI tests unchanged.
- [ ] **Step 5: Commit** `feat(engine): custom nodes, forced bind, retire, toleration wildcards, non-evictable pods`

---

### Task 2: Explain mode

**Files:**
- Create: `include/ksim/explain.hpp`
- Modify: `include/ksim/scheduler.hpp`, `src/scheduler.cpp`
- Test: `tests/test_explain.cpp` (add to `tests/CMakeLists.txt`)

**Interfaces:**
- Consumes: Task 1 (non-evictable pods flow through `plan_preemption`).
- Produces:
```cpp
struct FilterResult { std::string plugin; bool passed; std::string reason; };  // reason empty when passed
struct ScoreResult { std::string plugin; std::int64_t raw; std::int64_t weight; std::int64_t weighted; };
struct NodeExplanation {
  NodeId node;
  std::vector<FilterResult> filters;   // always all five, kube-scheduler order
  bool feasible;
  bool scored;                         // false when skipped by sample_percent or placement isn't kube-default
  std::vector<ScoreResult> scores;     // kube-default and scored only
  std::int64_t total = 0;
  std::string placement_note;          // first-fit / best-fit reason, else empty
};
struct Explanation {
  std::string strategy;
  std::vector<NodeExplanation> nodes;  // ascending node id, alive nodes only
  std::optional<NodeId> chosen;
  std::optional<PreemptionPlan> preemption;  // set when chosen came from preemption
  std::string failure;                 // set when nothing was chosen
};
Explanation Scheduler::explain(PodId pod) const;  // never mutates state
```
- `chosen` and `preemption` come from the same `select_node` and `plan_preemption` calls `decide` uses (by construction, not re-derived). Extract the sampling limit used by `select_scored` into one helper both paths call.
- Filter reasons: `NodeResourcesFit` → `needs <c>m CPU / <m>Mi, free <c>m / <m>Mi`; `TaintToleration` → `taint <k>=<v> not tolerated`; `NodeSelector` → `label <k>=<v> missing`; `PodAntiAffinity` → `pod with <k>=<v> already in <topology> <value>`; `NodeUnschedulable` → `node is cordoned`.

- [ ] **Step 1: Write failing tests**
  - `ExplainTest.ChosenEqualsScheduleOne`: 200 random clusters (seeded) × each placement × preemption none/greedy/dp-knapsack × sample_percent 100/30: `explain(p).chosen` equals the node `schedule_one(p)` binds on a copy of the state.
  - `ExplainTest.ExplainDoesNotMutate`: `check_invariants`, allocation and pod states identical before and after.
  - `ExplainTest.TableConsistentWithChoice`: chosen row is feasible; for kube-default it has the highest total among scored rows with the lowest id on ties; every infeasible row has at least one failed filter with a non-empty reason.
  - `ExplainTest.SampledNodesMarked`: sample_percent 50 with 10 feasible nodes → exactly 5 rows `scored`.
- [ ] **Step 2: Run** `ctest --preset debug -R ExplainTest`. Expected: build fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `ctest --preset debug`. Expected: all pass.
- [ ] **Step 5: Commit** `feat(engine): explain mode with per-node, per-plugin results`

---

### Task 3: Kubernetes object mapping

**Files:**
- Create: `include/ksim/kube_mapping.hpp`, `src/kube_mapping.cpp`, `tests/test_kube_mapping.cpp`, `tests/data/kube/node.json`, `tests/data/kube/pod.json`, `tests/data/kube/list.json`

**Interfaces:**
- Produces:
```cpp
std::int64_t parse_cpu_millis(std::string_view q);      // rounds up; throws InputError
std::int64_t parse_mem_mib(std::string_view q, bool round_up);  // throws InputError
struct KubeNode { std::string uid; NodeSpec spec; };
struct KubePod  { std::string uid; std::string name; std::string ns; std::string phase;
                  std::optional<std::string> node_name; Pod pod; std::vector<std::string> ignored; };
KubeNode map_node(const nlohmann::json& obj);  // allocatable rounds down
KubePod  map_pod(const nlohmann::json& obj);   // requests round up
struct KubeList { std::vector<KubeNode> nodes; std::vector<KubePod> pods; };
KubeList map_list(const nlohmann::json& doc);  // a `kubectl get nodes,pods -o json` List
```
- Tolerations map to KeyValue: `Equal` → `{key, value}`; `Exists` with key → `{key, "*"}`; `Exists` without key → `{"*", "*"}`. Only taints with effect `NoSchedule`/`NoExecute` are kept.
- Pod requests: sum over `containers`, then max with each init container (per resource). Missing requests count 0.
- Anti-affinity: only `requiredDuringSchedulingIgnoredDuringExecution` with exactly one term, exactly one `matchLabels` pair, and topology key `kubernetes.io/hostname` (→ `hostname`) or `topology.kubernetes.io/zone` (→ `zone`); anything else appends a description to `ignored`. Same for node affinity and preferred rules.
- Node zone label `topology.kubernetes.io/zone` is also copied to label `zone` so engine topology works.

- [ ] **Step 1: Write failing tests** — quantity table:

```cpp
EXPECT_EQ(parse_cpu_millis("500m"), 500);  EXPECT_EQ(parse_cpu_millis("2"), 2000);
EXPECT_EQ(parse_cpu_millis("0.5"), 500);   EXPECT_EQ(parse_cpu_millis("1.0001"), 1001);  // rounds up
EXPECT_EQ(parse_mem_mib("1Gi", true), 1024); EXPECT_EQ(parse_mem_mib("1G", true), 954);  // 1e9 B -> 953.67 up
EXPECT_EQ(parse_mem_mib("1G", false), 953);  EXPECT_EQ(parse_mem_mib("128974848", true), 123);
EXPECT_EQ(parse_mem_mib("1e9", true), 954);  EXPECT_EQ(parse_mem_mib("512Ki", true), 1);
EXPECT_THROW(parse_cpu_millis("abc"), InputError); EXPECT_THROW(parse_mem_mib("-1Gi", true), InputError);
```
  plus fixture tests: node with taints (PreferNoSchedule dropped), cordoned node, zone label; pod with two containers and a larger init container; Exists tolerations; supported and unsupported anti-affinity (`ignored` non-empty); `Succeeded` phase kept as phase for the caller to drop; a List with both kinds.
- [ ] **Step 2: Run** `ctest --preset debug -R KubeMapping`. Expected: build fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `ctest --preset debug`. Expected: all pass.
- [ ] **Step 5: Commit** `feat: map Kubernetes Node/Pod JSON and quantities to the engine model`

---

### Task 4: Playground (local objects)

**Files:**
- Create: `include/ksim/playground.hpp`, `src/playground.cpp`, `tests/test_playground.cpp`

**Interfaces:**
- Consumes: Tasks 1–3.
- Produces (all public methods lock one internal mutex):
```cpp
enum class Origin { Local, Live };
struct Attempt { std::int64_t wall_ms; std::string strategy; Explanation explanation; };
class Playground {
 public:
  Playground(ClusterConfig base, StrategyConfig strategy);  // base: node types + prices; nodes from initial_count are Local
  std::uint64_t version() const;
  nlohmann::json state_json() const;                         // nodes, pods, strategy, prices, origins, version
  NodeId add_local_node(const NodeSpec& spec, std::optional<std::int64_t> hourly_cost_cents);
  NodeId add_local_node_of_type(const std::string& type_name);
  void remove_local_node(const std::string& name);           // its local pods -> pending
  void set_node_price(const std::string& name, std::optional<std::int64_t> cents);
  PodId add_local_pod(Pod pod, std::string name);
  void remove_local_pod(PodId);                              // retire
  Explanation schedule(PodId);                               // explain, bind if chosen (apply preemption), record Attempt
  Explanation explain(PodId) const;
  std::vector<Attempt> history(PodId) const;                 // newest last, <= 20
  void set_strategy(StrategyConfig);
  void reset_local();                                        // retire local pods, remove local nodes
  nlohmann::json export_snapshot() const;
  void import_snapshot(const nlohmann::json&);               // throws InputError while sync connected
  void import_kubectl(const nlohmann::json& list);           // map_list -> local objects
};
```
- Errors from bad input throw `InputError` (the API turns them into `400`). Operating on a live object through a local method throws `InputError("node 'x' is live; it is read-only")`.
- Snapshot field names are the builder's; the snapshot holds format version, strategy, nodes (spec + price), pods (spec + bound node name); live objects are exported as local.

- [ ] **Step 1: Write failing tests**
  - `PlaygroundTest.ScheduleBindsAndRecordsHistory` (history length 1, pod running on `chosen`).
  - `PlaygroundTest.HistoryCappedAt20`.
  - `PlaygroundTest.StrategyChangeKeepsRunningPods` (Review Focus 5).
  - `PlaygroundTest.RemoveNodeReturnsPodsToPending`.
  - `PlaygroundTest.SnapshotRoundTrip` (export → reset → import → identical `state_json` except version).
  - `PlaygroundTest.ImportKubectlList` (fixture from Task 3; bound pods placed on their named nodes).
  - `PlaygroundTest.VersionIncrementsOnEveryMutation`.
- [ ] **Step 2: Run** `ctest --preset debug -R PlaygroundTest`. Expected: build fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `ctest --preset debug`. Expected: all pass.
- [ ] **Step 5: Commit** `feat: playground with local objects, history, snapshots, kubectl import`

---

### Task 5: Playground live objects, mirror and predictions

**Files:**
- Modify: `include/ksim/playground.hpp`, `src/playground.cpp`
- Test: `tests/test_playground_live.cpp`

**Interfaces:**
- Consumes: Task 4.
- Produces:
```cpp
// Called by KubeSync (Task 6); each takes the lock and bumps version.
void Playground::live_upsert_node(const KubeNode&);
void Playground::live_delete_node(const std::string& uid);
void Playground::live_upsert_pod(const KubePod&);          // Succeeded/Failed phase -> delete
void Playground::live_delete_pod(const std::string& uid);
void Playground::live_replace_all(const KubeList&);        // relist reconcile by uid
void Playground::live_clear();                              // on sync stop
struct Prediction { std::string pod_uid; std::string predicted_node; std::int64_t predicted_score;
                    std::optional<std::string> real_node; std::optional<std::int64_t> real_node_score; };
struct Agreement { std::size_t decided, exact, tie; };      // decided = predictions with a real node
std::vector<Prediction> Playground::predictions() const;
Agreement Playground::agreement() const;
void Playground::set_sync_connected(bool);                  // import_snapshot refuses while true
```
- Live nodes get `allow_overcommit = true`; live pods get `evictable = false` and are force-bound.
- The mirror is a second `ClusterState` holding live objects only; predictions use `kube-default` with default weights on the mirror and hold a tentative binding there until the real binding or deletion.
- Conflict rules (spec "Rules settled" 2–3): a live node deleted → its local pods pending; a live node shrunk or a real binding landing on room local pods use → local pods pending, newest first, until it fits; a live pod naming an unknown node waits, and binds when the node arrives.

- [ ] **Step 1: Write failing tests**
  - `PlaygroundLiveTest.PodBeforeNodeWaitsThenBinds` (Review Focus 4).
  - `PlaygroundLiveTest.NodeDeletedReleasesPods` (live and local; invariants hold).
  - `PlaygroundLiveTest.RealBindingDisplacesLocalNewestFirst`.
  - `PlaygroundLiveTest.ShrunkNodeDisplacesLocalPods`.
  - `PlaygroundLiveTest.OvercommittedRealNodeAcceptsLiveRejectsLocal`.
  - `PlaygroundLiveTest.LivePodsNeverPreemptedByLocal`.
  - `PlaygroundLiveTest.BurstPredictionsSpread` (3 equal nodes, 3 pending live pods seen together → 3 different predicted nodes).
  - `PlaygroundLiveTest.AgreementExactAndTie`.
  - `PlaygroundLiveTest.RelistReconcilesByUid` (missing uid removed, changed uid updated).
  - `PlaygroundLiveTest.LiveObjectsReadOnlyLocally`.
  - `PlaygroundLiveTest.SnapshotImportRefusedWhileConnected`.
- [ ] **Step 2: Run** `ctest --preset debug -R PlaygroundLiveTest`. Expected: build fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `ctest --preset debug`. Expected: all pass.
- [ ] **Step 5: Commit** `feat: live objects, mirror cluster and ksim-vs-kube predictions`

---

### Task 6: KubeSync client (adds cpp-httplib)

**Files:**
- Modify: `CMakeLists.txt` (FetchContent cpp-httplib, pinned with `URL_HASH`; SYSTEM include)
- Create: `include/ksim/kube_sync.hpp`, `src/kube_sync.cpp`, `tests/test_kube_sync.cpp`, `tests/fake_kube_api.hpp`

**Interfaces:**
- Consumes: Task 5 `live_*` methods.
- Produces:
```cpp
struct SyncStatus { std::string state; /* disconnected|listing|watching|reconnecting */
                    std::int64_t last_event_wall_ms; std::string node_rv, pod_rv;
                    std::uint32_t reconnects; std::size_t nodes, pods; std::vector<std::string> ignored; };
class KubeSync {
 public:
  KubeSync(Playground&, std::string proxy_url, std::chrono::milliseconds initial_backoff = std::chrono::seconds(1));
  ~KubeSync();                  // stops and joins
  void start();                 // two threads: nodes, pods
  void stop();
  SyncStatus status() const;
};
// Splits a byte stream into complete lines; keeps the partial tail.
class LineBuffer { public: std::vector<std::string> feed(std::string_view bytes); };
```
- Test double `FakeKubeApi` (cpp-httplib server on an ephemeral port): scripted list responses, chunked watch streams, ability to send `410`, to drop a connection, and a log of request methods.
- The backoff is injectable so tests run in milliseconds.

- [ ] **Step 1: Write failing tests**
  - `LineBufferTest.SplitsAcrossChunksAndJoinsMany` (Review Focus 1: an event split over 3 feeds; 3 events in one feed).
  - `KubeSyncTest.ListThenWatchAppliesEvents` (ADDED, MODIFIED, DELETED reach the Playground).
  - `KubeSyncTest.BookmarkUpdatesVersionOnly`.
  - `KubeSyncTest.GoneTriggersRelist` (both HTTP 410 and an ERROR event with code 410).
  - `KubeSyncTest.DroppedConnectionReconnectsFromLastVersion` (reconnect count 1; `resourceVersion` query matches).
  - `KubeSyncTest.OnlyGetRequests` (fake API log contains only GET).
  - `KubeSyncTest.StopJoinsPromptly` (stop returns within 1 s while a watch is open).
- [ ] **Step 2: Run** `ctest --preset debug -R "LineBufferTest|KubeSyncTest"`. Expected: build fails.
- [ ] **Step 3: Implement.** Use a client read timeout so `stop()` can interrupt an open watch.
- [ ] **Step 4: Run** `ctest --preset debug`, and the TSan preset from `/root/ksim-build/tsan` under `setarch -R` with `-R "KubeSync|Playground"`. Expected: all pass, no races.
- [ ] **Step 5: Commit** `feat: Kubernetes list-then-watch sync through kubectl proxy`

---

### Task 7: Simulate jobs

**Files:**
- Modify: `include/ksim/simulator.hpp`, `src/simulator.cpp`
- Create: `include/ksim/jobs.hpp`, `src/jobs.cpp`, `tests/test_jobs.cpp`

**Interfaces:**
- Produces:
  - `SimOptions` gains `std::function<void(double)> on_progress;` (0..1 by simulated time over last arrival, at most every 1%) and `const std::atomic<bool>* cancel = nullptr;` checked between event batches; a cancelled run throws `ksim::Cancelled`.
```cpp
struct SimulateRequest { std::string trace; /* sample|alibaba|generate */ std::uint32_t generate_pods = 0;
                         bool use_playground_nodes = false; std::vector<StrategyConfig> strategies; };
struct SimulateRow { std::string strategy; Summary summary; std::optional<double> cost_usd;
                     std::vector<TimelineRow> timeline; };
struct JobStatus { std::string id, state; /* running|done|cancelled|failed */ double progress;
                   std::vector<SimulateRow> rows; std::vector<std::string> unpriced_nodes; std::string error; };
class JobRunner {
 public:
  JobRunner(std::filesystem::path examples_dir, ClusterConfig autoscale_types);
  std::string start(SimulateRequest, const Playground&);  // throws InputError if a job is running
  JobStatus status(const std::string& id) const;
  void cancel(const std::string& id);
};
```
- Playground nodes become one `NodeType` each (`initial_count = 1`, its price, labels, taints); autoscaler types come from `autoscale_types`. Any unpriced node → `cost_usd = nullopt` and `unpriced_nodes` lists them.

- [ ] **Step 1: Write failing tests**
  - `JobsTest.SampleCompareMatchesCli` (rows equal `ksim compare` on the sample trace for the bundled strategies).
  - `JobsTest.CancelStopsRun`.
  - `JobsTest.ProgressReachesOne`.
  - `JobsTest.UnpricedPlaygroundNodesGiveNoCost`.
  - `JobsTest.SecondJobRejectedWhileRunning`.
  - `JobsTest.GenerateCapped` (100,001 → InputError).
  - Existing `SimulatorTest.*` and CLI tests unchanged.
- [ ] **Step 2: Run** `ctest --preset debug -R JobsTest`. Expected: build fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `ctest --preset debug`. Expected: all pass.
- [ ] **Step 5: Commit** `feat: background simulate jobs with progress and cancel`

---

### Task 8: HTTP API and `ksim serve`

**Files:**
- Create: `include/ksim/server.hpp`, `src/server.cpp`, `tests/test_server.cpp`, `web/index.html` (placeholder page for now)
- Modify: `apps/ksim/cli.cpp` (add `serve` to dispatch and usage), `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: Tasks 4–7.
- Produces:
```cpp
struct ServeOptions { std::string host = "127.0.0.1"; int port = 3000; std::filesystem::path web_dir;
                      std::optional<std::string> kube_proxy; std::filesystem::path cluster, strategy; };
class Server {
 public:
  explicit Server(ServeOptions);
  int bound_port() const;          // port 0 = ephemeral, for tests
  void run();                      // blocks
  void stop();
};
int cmd_serve(std::span<const std::string_view> args, std::ostream& out);  // in cli.cpp
```
- Routes exactly as the spec's API table (section 4). Pods are addressed by numeric id, nodes by URL-encoded name. `GET /api/state?since=v` returns `304` when unchanged. `InputError` → `400 {"error": ...}`; unknown id/name → `404`; body over 50 MB → `413`; anything else → `500` with a message, never a crash.
- Static files: `/` serves `web/index.html`; other paths only from `web_dir` (reject `..`).
- `serve` defaults: `--web-dir` = `web/` next to the working directory, `--cluster examples/cluster.json`, `--strategy examples/strategy-default.json`.

- [ ] **Step 1: Write failing tests** (server on port 0, cpp-httplib client):
  - `ServerTest.StateAndSince304`.
  - `ServerTest.AddScheduleExplainHistory` (POST node, POST pod, POST schedule → explanation JSON with `chosen`).
  - `ServerTest.BadJson400AndOversized413` (Review Focus 2).
  - `ServerTest.UnknownIds404`.
  - `ServerTest.PathTraversalRejected`.
  - `ServerTest.SimulateJobLifecycle` (start → poll → done rows).
  - `ServerTest.ConcurrentReadsDuringSync` (FakeKubeApi streaming while 4 client threads poll `/api/state`; TSan, Review Focus 3).
  - `CliTest.ServeUsageListed`.
- [ ] **Step 2: Run** `ctest --preset debug -R "ServerTest|CliTest"`. Expected: build fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** `ctest --preset debug` and the TSan subset with `-R "Server|KubeSync|Playground"`. Expected: all pass.
- [ ] **Step 5: Commit** `feat: ksim serve HTTP API`

---

### Task 9: Web UI — Playground tab and status bar

**Files:**
- Create: `web/index.html`, `web/app.css`, `web/app.js`, `web/playground.js`

**Interfaces:**
- Consumes: the Task 8 API.

- [ ] **Step 1: Build the page:** spec section 6 Playground and status bar. Node list with CPU/memory bars and origin badges; pod form; pending/running lists; Schedule and Explain; explanation table (rows nodes, columns 5 filters then score plugins then total; chosen row highlighted; failed cells show the reason; skipped-by-sampling rows marked); history drawer; strategy panel (placement, search, sample_percent, weights, preemption); node price edit; snapshot export/import; kubectl JSON import; Sync panel (proxy URL, Connect/Disconnect, status fields, ignored rules); status bar with agreement `exact/tie of decided` and a disagreement list. Polls `/api/state?since=` every second; shows API errors inline.
- [ ] **Step 2: Verify in a browser** (`ksim serve`, open `http://localhost:3000`): add 3 nodes of different sizes, add a pod with a node selector only one node satisfies, Schedule → the table shows two `NodeSelector` failures with reasons and the third node chosen; switch to first-fit and schedule another pod → note shown instead of scores; fill a node and add a high-priority pod with preemption greedy → victims shown; export, reset, import → same state. Save a screenshot to `docs/img/ui-playground.png`.
- [ ] **Step 3: Commit** `feat(web): playground tab`

---

### Task 10: Web UI — Simulate tab

**Files:**
- Create: `web/simulate.js`, `web/charts.js`

- [ ] **Step 1: Build the tab:** spec sections 5–6 Simulate: trace choice (sample, Alibaba sample, generate N ≤ 100,000), "use playground nodes" toggle, strategy checkboxes (bundled + current), Run, progress bar with Cancel, comparison table (same columns as `ksim compare`; cheapest highlighted; `N/A` plus the unpriced node list when cost is unknown), two SVG line charts (CPU allocated %, pending pods) with one line per strategy, a legend, hover crosshair and tooltip, and a "show as table" toggle. Colours: the dataviz skill's default categorical slots in fixed order (run `validate_palette.js` if any colour changes).
- [ ] **Step 2: Verify in a browser:** run the sample with the 4 bundled strategies → table equals `ksim compare` output; start the Alibaba sample and Cancel → state `cancelled`; toggle playground nodes with one unpriced node → `N/A` and its name. Check chart labels for collisions. Save `docs/img/ui-simulate.png`.
- [ ] **Step 3: Commit** `feat(web): simulate tab with charts`

---

### Task 11: Packaging, CI, end-to-end with a real cluster, docs

**Files:**
- Modify: `Dockerfile`, `.github/workflows/ci.yml`, `README.md`, `docs/results.md`
- Create: `tools/kind-demo.sh`

- [ ] **Step 1: Docker:** copy `web/` into the image (`/app/web`); document `docker run --rm -p 127.0.0.1:3000:3000 ksim serve --host 0.0.0.0`. Keep the default `CMD` (compare).
- [ ] **Step 2: CI:** TSan job regex becomes `ThreadPool|Deterministic|KubeSync|Server|Playground`; Docker job also runs the container with `serve --host 0.0.0.0` in the background and `curl --fail http://127.0.0.1:3000/api/state`.
- [ ] **Step 3: `tools/kind-demo.sh`:** creates a 1 control-plane + 3 worker `kind` cluster, labels one worker `disk=ssd`, taints one `dedicated=batch:NoSchedule`, applies two deployments (one with a node selector, one with anti-affinity), and prints the `kubectl proxy` and `ksim serve --kube-proxy` commands.
- [ ] **Step 4: End-to-end in WSL2:** install `kind` and `kubectl` in Ubuntu-24.04 (Docker Desktop provides the engine), run the script, `kubectl proxy`, `ksim serve --kube-proxy http://127.0.0.1:8001`. Check: nodes and pods appear within ~1 s; `kubectl scale deploy/web --replicas=6` shows pending pods, predictions, then real bindings and an agreement count; `kubectl cordon` a node → marked cordoned; delete a pod → disappears; add a what-if pod and schedule it. Record what was observed (agreement numbers, any disagreements and why) in `docs/results.md`, plus `docs/img/ui-live.png`. Document in the README which Docker-to-proxy path was tested.
- [ ] **Step 5: README:** a "Web UI" section (start command, screenshots, the two tabs, live sync steps), the ksim-vs-kube honesty note, and "inspired by kube-scheduler-simulator".
- [ ] **Step 6: Run** `ctest --preset debug`, build the Docker image, `docker run --rm ksim` still prints the comparison. Expected: all pass.
- [ ] **Step 7: Commit** `build: serve in Docker, CI smoke test, kind demo, docs`
