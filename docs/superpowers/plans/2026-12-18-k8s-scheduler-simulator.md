# ksim (Kubernetes Scheduler Simulator) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build `ksim`, a deterministic discrete-event simulator of `kube-scheduler` in C++20, with pluggable greedy and DP strategies benchmarked against each other.

**Architecture:** A static library `ksim_core` holds the model (`ClusterState`), event engine (`Simulator`), scheduling pipeline (`Scheduler` + plugins + `NodeSearch`), algorithms (preemption, packing, autoscaler), and I/O (config, trace, metrics). A thin CLI app `ksim` wraps it. The engine does no I/O; only `config`, `trace`, and the CLI touch files.

**Tech Stack:** C++20, CMake ≥ 3.24 + Ninja, GoogleTest, Google Benchmark, nlohmann/json (all via `FetchContent`), Python 3 for `tools/` scripts, GitHub Actions.

**Spec:** `docs/superpowers/specs/2026-12-18-k8s-scheduler-simulator-design.md`

## Prerequisite (before Task 1)

No compiler or CMake is installed on the dev machine. Task 1 Step 1 checks this. If it fails, stop and ask the user to install a toolchain (recommended: WSL2 Ubuntu, then `sudo apt install build-essential clang cmake ninja-build python3`). Do not continue without a working build.

## Global Constraints

- C++20; CMake ≥ 3.24; dependencies only nlohmann/json, GoogleTest, Google Benchmark via `FetchContent`. No other runtime dependencies.
- Must build and pass tests with GCC, Clang (Linux) and MSVC (Windows). Our targets compile with `-Wall -Wextra -Wpedantic -Werror` (GCC/Clang) or `/W4 /WX` (MSVC).
- Namespace `ksim`. Headers `include/ksim/*.hpp`, sources `src/*.cpp`. Types `PascalCase`, functions and variables `snake_case`.
- Resources: CPU millicores and memory MiB as `std::int64_t`. **No floating point in resource or scheduling decisions.** Doubles only for reported averages and the generator's random mapping.
- Determinism: for the same trace file, config, and seed, `summary.json` (excluding the `"wall"` object) is byte-identical for any thread count. The simulation is integer-only, so it is also identical across platforms. The generator uses `std::log` and may differ in rare rounding across standard libraries, so the committed `examples/*.csv` traces are canonical. Never use `<random>` distributions (implementation-defined); use `std::mt19937_64` raw output with our own mapping.
- Pod priority is an integer in `[0, 1000000]`. Victim cost is `priority + 1`.
- Simulated time `SimTime` is `std::int64_t` milliseconds.
- Every README number comes from a committed command; never invent results.
- Code comments explain *why* an algorithm or structure was chosen (the user studies the code for interviews).

## Review Focus

1. **A pod larger than every node type** must end as unschedulable and the simulation must still terminate (no endless backoff or autoscaler loop). Tests: Task 12 `SimulatorTest.OversizedPodTerminates`, Task 18 `SimulatorAutoscaleTest.OversizedPodDoesNotScaleForever`.
2. **Empty inputs** (empty trace, cluster with zero initial nodes) produce a valid summary with zeros, no division by zero, no crash. Tests: Task 11 `MetricsTest.EmptyRunHasZeroUtilization`, Task 12 `SimulatorTest.EmptyTrace`.
3. **Malformed input files** (missing column, non-number, unsorted arrivals, priority out of range, unknown strategy name) give an error naming the file and line, and CLI exit code 2. Tests: Task 9 `TraceTest.Rejects*`, Task 8 `ConfigTest.UnknownStrategyRejected`, Task 13 `CliTest.BadTraceExit2` and ctest `cli_bad_trace`.
4. **Node failure while pods run:** pods requeue, their stale `PodFinish` is ignored, and nobody is double-bound. Test: Task 12 `SimulatorTest.NodeFailureRequeuesPods`.
5. **Events at the same millisecond** are processed in a fixed type order, so capacity freed at time t is usable by pods arriving at t. Tests: Task 3 `EventQueueTest.SameTimeOrderedByType`, Task 12 `SimulatorTest.FinishFreesCapacityForSameTimeArrival`.

---

## File Map

| File | Responsibility |
|---|---|
| `CMakeLists.txt`, `CMakePresets.json`, `.gitattributes` | build, presets `debug`/`release`/`asan`/`tsan`, LF endings |
| `include/ksim/types.hpp` | `SimTime`, `NodeId`, `PodId`, `Resources`, `KeyValue`, `Labels` |
| `include/ksim/model.hpp` | `Pod`, `PodState`, `NodeType`, `Node`, `AntiAffinity` |
| `include/ksim/cluster_state.hpp`, `src/cluster_state.cpp` | nodes/pods, bind/unbind/finish/fail/remove, anti-affinity counts, invariants |
| `include/ksim/event_queue.hpp`, `src/event_queue.cpp` | `Event`, `EventType`, min-heap |
| `include/ksim/scheduling_queue.hpp`, `src/scheduling_queue.cpp` | active / backoff / unschedulable |
| `include/ksim/plugins.hpp`, `src/plugins.cpp` | filter and score plugins |
| `include/ksim/node_search.hpp`, `src/node_search.cpp` | `LinearSearch`, `SegTreeSearch` |
| `include/ksim/config.hpp`, `src/config.cpp` | `ClusterConfig`, `StrategyConfig`, JSON load + validation |
| `include/ksim/trace.hpp`, `src/trace.cpp` | trace and node-event CSV read/write |
| `include/ksim/generator.hpp`, `src/generator.cpp` | synthetic trace |
| `include/ksim/histogram.hpp`, `src/histogram.cpp` | `LogHistogram` |
| `include/ksim/metrics.hpp`, `src/metrics.cpp` | `Metrics`, `Summary`, `TimelineRow`, JSON/CSV output |
| `include/ksim/thread_pool.hpp`, `src/thread_pool.cpp` | fixed pool, `parallel_for` |
| `include/ksim/preemption.hpp`, `src/preemption.cpp` | greedy and DP victim selection |
| `include/ksim/packing.hpp`, `src/packing.cpp` | FFD and optimal-oracle bin counts |
| `include/ksim/autoscaler.hpp`, `src/autoscaler.cpp` | greedy and DP scale-up plans |
| `include/ksim/scheduler.hpp`, `src/scheduler.cpp` | filter → score → bind, preemption, batch |
| `include/ksim/simulator.hpp`, `src/simulator.cpp` | event loop |
| `apps/ksim/main.cpp`, `apps/ksim/cli.hpp`, `apps/ksim/cli.cpp` | `gen` / `run` / `compare` |
| `tests/test_*.cpp`, `tests/brute_force.hpp`, `tests/data/` | GoogleTest suites; brute-force reference solvers; bad input files |
| `bench/bench_*.cpp` | Google Benchmark |
| `examples/` | `cluster.json`, `strategy-*.json`, `sample-trace.csv`, `node-events.csv` |
| `tools/convert_trace.py`, `tools/plot.py` | public trace converter, charts |
| `.github/workflows/ci.yml`, `README.md` | CI, docs |

Verification commands used throughout (from repo root):
- Configure + build: `cmake --preset debug && cmake --build --preset debug`
- One suite: `ctest --preset debug -R <Suite>` (tests are registered with `gtest_discover_tests`, so names are `Suite.Test`).

---

## Milestones 1–2: Core engine

### Task 1: Build skeleton and `Resources`

**Files:**
- Create: `CMakeLists.txt`, `CMakePresets.json`, `.gitattributes`, `include/ksim/types.hpp`, `src/types.cpp` (placeholder TU so the library exists), `tests/CMakeLists.txt`, `tests/test_types.cpp`

**Interfaces:**
- Produces (`types.hpp`):
  ```cpp
  using SimTime = std::int64_t; using NodeId = std::uint32_t; using PodId = std::uint32_t;
  struct Resources { std::int64_t cpu_m = 0; std::int64_t mem_mib = 0;
    friend bool operator==(const Resources&, const Resources&) = default; };
  Resources operator+(Resources, Resources); Resources operator-(Resources, Resources);
  Resources& operator+=(Resources&, Resources); Resources& operator-=(Resources&, Resources);
  bool fits_in(Resources need, Resources available); // both dims <=
  struct KeyValue { std::string key, value; friend bool operator==(const KeyValue&, const KeyValue&) = default; };
  using Labels = std::map<std::string, std::string>; // std::map: deterministic iteration
  ```
- Produces CMake targets: `ksim_core` (static lib), `ksim_tests` (gtest exe), helper function `ksim_set_warnings(target)`, compile definition `KSIM_SOURCE_DIR` on `ksim_tests`.

- [ ] **Step 1: Check toolchain.** Run `cmake --version` and `c++ --version` (or `cl` in a VS dev shell). Expected: CMake ≥ 3.24 and a compiler. If missing, stop (see Prerequisite).
- [ ] **Step 2: Write `CMakeLists.txt`, `CMakePresets.json`, `.gitattributes`.** Presets: `debug` (Debug, `KSIM_BUILD_TESTS=ON`), `release` (Release, tests + `KSIM_BUILD_BENCH=ON`), `asan` (Debug, `-fsanitize=address,undefined`), `tsan` (Debug, `-fsanitize=thread`); all use Ninja and `build/<preset>`. Test presets of the same names. `FetchContent` pins: googletest `v1.15.2`, benchmark `v1.9.1`, nlohmann_json `v3.11.3`. `.gitattributes`: `* text=auto eol=lf`.
- [ ] **Step 3: Write the failing test** `tests/test_types.cpp`:
  ```cpp
  TEST(TypesTest, Arithmetic) {
    Resources a{1000, 2048}, b{250, 512};
    EXPECT_EQ(a + b, (Resources{1250, 2560}));
    EXPECT_EQ(a - b, (Resources{750, 1536}));
  }
  TEST(TypesTest, FitsInNeedsBothDimensions) {
    EXPECT_TRUE(fits_in({1000, 1024}, {1000, 1024}));
    EXPECT_FALSE(fits_in({1001, 1}, {1000, 1024}));
    EXPECT_FALSE(fits_in({1, 1025}, {1000, 1024}));
  }
  ```
- [ ] **Step 4: Run** `cmake --preset debug && cmake --build --preset debug`. Expected: compile error (`types.hpp` missing).
- [ ] **Step 5: Implement `types.hpp`.**
- [ ] **Step 6: Run** `ctest --preset debug -R TypesTest`. Expected: 2 tests PASS.
- [ ] **Step 7: Commit** `git add -A && git commit -m "build: CMake skeleton, presets, Resources type"`

### Task 2: Model and `ClusterState`

**Files:**
- Create: `include/ksim/model.hpp`, `include/ksim/cluster_state.hpp`, `src/cluster_state.cpp`, `tests/test_cluster_state.cpp`

**Interfaces:**
- Consumes: Task 1 types.
- Produces (`model.hpp`):
  ```cpp
  enum class PodState { Pending, Running, Succeeded };
  struct AntiAffinity { std::string topology_key; KeyValue match; }; // topology_key: "hostname" | "zone"
  struct Pod {
    PodId id = 0; Resources requests; std::int32_t priority = 0;
    SimTime arrival_ms = 0, duration_ms = 0;
    Labels labels, node_selector; std::vector<KeyValue> tolerations; std::optional<AntiAffinity> anti_affinity;
    PodState state = PodState::Pending; std::optional<NodeId> node;
    std::uint32_t generation = 0;           // ++ on every unbind; stale PodFinish events carry an old value
    std::optional<SimTime> first_bind_ms;
  };
  struct NodeType { std::string name; Resources allocatable; Labels labels; std::vector<KeyValue> taints;
    std::int64_t hourly_cost_cents = 0; std::uint32_t initial_count = 0; std::vector<std::string> zones; };
  struct Node { NodeId id = 0; std::string name; std::uint32_t type_index = 0;
    Resources allocatable, allocated; Labels labels; std::vector<KeyValue> taints;
    bool alive = true; bool schedulable = true; std::vector<PodId> pods;
    SimTime added_ms = 0, removed_ms = -1; std::uint32_t generation = 0; }; // generation ++ on every bind/unbind/finish
  ```
- Produces (`cluster_state.hpp`), class `ClusterState`:
  ```cpp
  explicit ClusterState(std::vector<NodeType> types);
  NodeId add_node(std::uint32_t type_index, SimTime now); // name "<type>-<id>"; label zone = zones[k % zones.size()] where k = count of this type added so far (no zone label if zones empty)
  PodId add_pod(Pod pod);                                 // id = index; overwrites pod.id
  void bind(PodId, NodeId, SimTime now);                  // throws std::logic_error if not Pending, node dead, or !fits_in(requests, free)
  void unbind(PodId);                                     // Running -> Pending, generation++
  void finish(PodId);                                     // Running -> Succeeded, frees
  std::vector<PodId> fail_node(NodeId, SimTime now);      // unbinds all pods (ascending id), alive=false, removed_ms=now
  void remove_node(NodeId, SimTime now);                  // throws std::logic_error unless empty
  std::optional<NodeId> find_node(std::string_view name) const;
  Resources free(NodeId) const;
  std::string topology_value(NodeId, std::string_view key) const; // "hostname" -> name, else labels[key] or ""
  std::int32_t anti_affinity_count(std::string_view topology_key, std::string_view topology_value, const KeyValue& label) const;
  const Node& node(NodeId) const; const Pod& pod(PodId) const;
  std::size_t node_count() const; std::size_t pod_count() const; std::uint32_t alive_node_count() const;
  std::span<const NodeType> types() const;
  void set_node_listener(std::function<void(NodeId)>);    // called after any change to a node's allocated/alive
  std::optional<std::string> check_invariants() const;    // nullopt = OK, else description of first violation
  ```
  Anti-affinity counts: a hash map keyed by `"<topology_key>=<value>|<label_key>=<label_value>"`, incremented for both `hostname` and `zone` for each label of a pod on bind, decremented on unbind/finish.

- [ ] **Step 1: Failing tests** in `tests/test_cluster_state.cpp` (fixture: one type `small` {4000m, 8192}, zones `{"a","b"}`):
  - `BindUpdatesAllocation`: add 2 nodes; bind pod {1000, 2048} to node 0 at now=5 → `free(0) == {3000, 6144}`, pod `Running`, `first_bind_ms == 5`, `check_invariants() == std::nullopt`.
  - `BindRejectsOverflow`: pod {5000, 1} → `EXPECT_THROW(bind, std::logic_error)`.
  - `ZonesRoundRobin`: 3 nodes → zone labels `a, b, a`; names `small-0, small-1, small-2`.
  - `UnbindIncrementsGeneration`: bind then unbind → `Pending`, `generation == 1`, `free == allocatable`.
  - `FailNodeReturnsPods`: two pods on node 0 → `fail_node(0)` returns `{0, 1}`, both `Pending`, node `alive == false`.
  - `RemoveNonEmptyThrows`.
  - `AntiAffinityCounts`: pod with label `app=web` on node 0 → `anti_affinity_count("hostname","small-0",{"app","web"}) == 1`, `("zone","a",…) == 1`; after `finish` both `0`.
  - `ListenerCalledOnBind`: listener records node ids; bind → `{0}`.
- [ ] **Step 2: Run** `ctest --preset debug -R ClusterStateTest`. Expected: build failure.
- [ ] **Step 3: Implement** `model.hpp`, `cluster_state.hpp/.cpp`. `check_invariants` checks: per alive node `allocated == Σ pod requests` and `fits_in(allocated, allocatable)`; each Running pod's `node` lists it; no pod on a dead node.
- [ ] **Step 4: Run** same command. Expected: 8 PASS.
- [ ] **Step 5: Commit** `feat: cluster model with invariant checker`

### Task 3: Event queue

**Files:** Create `include/ksim/event_queue.hpp`, `src/event_queue.cpp`, `tests/test_event_queue.cpp`

**Interfaces:**
- Produces:
  ```cpp
  // Declaration order is the processing order at equal time: freed capacity (fail, finish) and new capacity
  // (add) are visible before arrivals at the same millisecond are scheduled.
  enum class EventType : std::uint8_t { NodeFail, NodeAdd, PodFinish, NodeIdleCheck, PodArrival, SchedulingCycle, AutoscalerTick };
  struct Event { SimTime time; EventType type; std::uint32_t target; std::uint32_t generation; std::uint64_t seq; };
  class EventQueue { public: void push(SimTime, EventType, std::uint32_t target, std::uint32_t generation = 0);
    Event pop(); const Event& top() const; bool empty() const; std::size_t size() const; };
  ```
  Order: `(time, type, seq)` ascending; `seq` is assigned by `push`. Targets: pod id, node id, or (for `NodeAdd`) type index; node events from the CSV are resolved to ids by the Simulator before pushing.

- [ ] **Step 1: Failing tests:** `PopsInTimeOrder` (push 30,10,20 → pops 10,20,30); `SameTimeOrderedByType` (at t=5 push `PodArrival`, `PodFinish`, `NodeFail` → pops `NodeFail, PodFinish, PodArrival`); `SameTimeSameTypeFifo` (two arrivals with targets 7 then 3 → pops 7, 3).
- [ ] **Step 2: Run** `ctest --preset debug -R EventQueueTest` → build failure.
- [ ] **Step 3: Implement** with `std::priority_queue<Event, std::vector<Event>, Later>`.
- [ ] **Step 4: Run** → 3 PASS.
- [ ] **Step 5: Commit** `feat: deterministic event queue`

### Task 4: Scheduling queue

**Files:** Create `include/ksim/scheduling_queue.hpp`, `src/scheduling_queue.cpp`, `tests/test_scheduling_queue.cpp`

**Interfaces:**
- Consumes: `ClusterState::pod()` for priority/arrival.
- Produces:
  ```cpp
  struct BackoffConfig { SimTime initial_ms = 1000; SimTime max_ms = 10000; };
  class SchedulingQueue {
   public:
    SchedulingQueue(const ClusterState&, BackoffConfig);
    void add(PodId);                                  // to active
    std::vector<PodId> pop_ready(SimTime now);        // all active + backoff pods with ready_ms <= now, ordered (priority desc, arrival asc, id asc)
    void mark_unschedulable(PodId);                   // attempts[pod]++, to unschedulable set
    void on_cluster_change(SimTime now);              // every unschedulable pod -> backoff, ready_ms = now + backoff(attempts)
    std::optional<SimTime> next_backoff_ready() const;
    std::size_t unschedulable_count() const; std::vector<PodId> unschedulable() const; // ascending id
    std::size_t pending_count() const;                // active + backoff + unschedulable
  };
  ```
  `backoff(attempts) = min(initial_ms << (attempts - 1), max_ms)`.

- [ ] **Step 1: Failing tests:** `PopOrdersByPriorityThenArrival` (pods prio 0@t1, 100@t2, 100@t0 → order `[prio100@t0, prio100@t2, prio0@t1]`); `UnschedulableWaitsForClusterChange` (mark → `pop_ready(1000000)` empty); `BackoffDoubles` (attempts 1, 2, 3, 5 with change at 0 → `next_backoff_ready` 1000, 2000, 4000, 10000); `PodNotReadyBeforeBackoff` (change at 0, attempts 1 → `pop_ready(999)` empty, `pop_ready(1000)` has it).
- [ ] **Step 2: Run** `ctest --preset debug -R SchedulingQueueTest` → fail.
- [ ] **Step 3: Implement.** Active: `std::vector` sorted at pop; backoff: `std::multimap<SimTime, PodId>`; unschedulable: `std::set<PodId>`.
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: scheduling queue with backoff`

### Task 5: Filter plugins

**Files:** Create `include/ksim/plugins.hpp`, `src/plugins.cpp`, `tests/test_filters.cpp`

**Interfaces:**
- Produces:
  ```cpp
  bool filter_resources_fit(const ClusterState&, const Pod&, NodeId);
  bool filter_node_unschedulable(const ClusterState&, const Pod&, NodeId); // alive && schedulable
  bool filter_node_selector(const ClusterState&, const Pod&, NodeId);      // every selector pair present in node labels
  bool filter_taint_toleration(const ClusterState&, const Pod&, NodeId);   // every taint has an equal toleration (NoSchedule only)
  bool filter_pod_anti_affinity(const ClusterState&, const Pod&, NodeId);  // count(topology of node, match) == 0
  bool passes_non_resource_filters(const ClusterState&, const Pod&, NodeId);
  bool passes_all_filters(const ClusterState&, const Pod&, NodeId);
  ```
  Anti-affinity is one-directional (only the incoming pod's term is checked). Note this simplification in a comment; the README lists it.

- [ ] **Step 1: Failing tests** (`FilterTest`), each with a passing and a rejecting case: `ResourcesFit`, `Unschedulable` (dead node rejected), `NodeSelector` (`{zone:a}` passes on zone a, fails on b), `TaintToleration` (taint `dedicated=gpu` rejects pod without toleration, accepts with), `AntiAffinityHostname` (pod with `hostname|app=web` rejected on node holding an `app=web` pod, accepted on another), `AntiAffinityZone` (rejected on any node in the same zone).
- [ ] **Step 2: Run** `ctest --preset debug -R FilterTest` → fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: filter plugins`

### Task 6: Score plugins

**Files:** Modify `include/ksim/plugins.hpp`, `src/plugins.cpp`; Create `tests/test_scores.cpp`

**Interfaces:**
- Produces:
  ```cpp
  struct ScoreWeights { std::int64_t least_allocated = 1, most_allocated = 0, balanced_allocation = 1; };
  std::int64_t score_least_allocated(const ClusterState&, const Pod&, NodeId);     // 0..100
  std::int64_t score_most_allocated(const ClusterState&, const Pod&, NodeId);
  std::int64_t score_balanced_allocation(const ClusterState&, const Pod&, NodeId);
  std::int64_t weighted_score(const ClusterState&, const Pod&, NodeId, const ScoreWeights&);
  ```
  With `used = allocated + requests`, `pc = used.cpu*100/alloc.cpu`, `pm = used.mem*100/alloc.mem` (integer division):
  least = `((100 - pc) + (100 - pm)) / 2`; most = `(pc + pm) / 2`; balanced = `100 - |pc - pm| / 2` (k8s: `(1 - stddev) * 100`, with stddev = |a−b|/2 for two resources).

- [ ] **Step 1: Failing tests** (`ScoreTest`): node {4000, 8192} allocated {1000, 2048}, pod {1000, 2048} → least 50, most 50, balanced 100. Node {4000, 8000} empty, pod {3000, 2000} → pc 75, pm 25 → least 50, most 50, balanced 75. `weighted_score` with weights {1,0,1} on the second case = 125.
- [ ] **Step 2: Run** `ctest --preset debug -R ScoreTest` → fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: score plugins`

### Task 7: Node search (linear, segment tree)

**Files:** Create `include/ksim/node_search.hpp`, `src/node_search.cpp`, `tests/test_node_search.cpp`

**Interfaces:**
- Produces:
  ```cpp
  class NodeSearch {
   public:
    virtual ~NodeSearch() = default;
    virtual void update(NodeId) = 0;   // re-read free/alive from state; grows if NodeId is new
    // Visit, in ascending NodeId, every alive+schedulable node whose free resources fit `req`; stop when visit returns false.
    virtual void for_each_fit(Resources req, const std::function<bool(NodeId)>& visit) const = 0;
  };
  std::unique_ptr<NodeSearch> make_node_search(std::string_view mode, const ClusterState&); // "linear" | "segtree"; else std::invalid_argument
  ```
  Segment tree: array-based, capacity = next power of two ≥ node count, doubling and rebuilding when a new NodeId exceeds it. Each node stores `(max free cpu, max free mem)` of its range; dead/unschedulable leaves store `{-1, -1}`. Descend left-first, skipping subtrees whose max cpu < req.cpu or max mem < req.mem; check leaves exactly (pruning on per-dimension maxima can pass a range with no node that fits both).

- [ ] **Step 1: Failing tests,** parameterized over `{"linear", "segtree"}` (`INSTANTIATE_TEST_SUITE_P(Modes, NodeSearchTest, …)`):
  - `FindsFittingInOrder`: 5 nodes, nodes 1 and 3 full → `for_each_fit({1000,1000})` yields `{0, 2, 4}`.
  - `StopsEarly`: visit returns false after first → yields `{0}`.
  - `TracksUpdates`: bind to fill node 0, `update(0)` → node 0 absent.
  - `GrowsPastCapacity`: start 3 nodes, add 6 more + `update` each → all 9 found.
  - `MixedDimensions`: node A free {4000, 100}, node B free {100, 4000}; req {1000, 1000} → none found.
  - `MatchesLinearRandom`: 200 random nodes/allocations, 500 random requests: output equals a plain loop over `filter_resources_fit && filter_node_unschedulable`.
- [ ] **Step 2: Run** `ctest --preset debug -R NodeSearch` → fail.
- [ ] **Step 3: Implement** both classes.
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: linear and segment-tree node search`

### Task 8: Config loading and validation

**Files:** Create `include/ksim/config.hpp`, `src/config.cpp`, `tests/test_config.cpp`, `examples/cluster.json`, `examples/strategy-default.json`

**Interfaces:**
- Produces:
  ```cpp
  struct AutoscalerConfig { bool enabled = false; std::uint32_t min_nodes = 0, max_nodes = 0; SimTime tick_ms = 10000, idle_ms = 600000; };
  struct ClusterConfig { std::vector<NodeType> node_types; AutoscalerConfig autoscaler; };
  struct DpConfig { std::int64_t preempt_cpu_unit_m = 100, preempt_mem_unit_mib = 256,
                    autoscale_cpu_unit_m = 1000, autoscale_mem_unit_mib = 1024, max_cells = 4'000'000; };
  struct StrategyConfig {
    std::string name = "default";
    std::string placement = "kube-default";  // kube-default | first-fit | best-fit | ffd-batch
    std::string search = "segtree";          // linear | segtree
    std::int64_t sample_percent = 100;       // 1..100; 100 = score every feasible node
    ScoreWeights score_weights;
    std::string preemption = "greedy";       // none | greedy | dp-knapsack
    std::string autoscaler = "greedy";       // greedy | dp-cover
    DpConfig dp; BackoffConfig backoff; std::uint32_t threads = 1; std::uint64_t seed = 42;
    SimTime timeline_interval_ms = 60000;
  };
  struct InputError : std::runtime_error { using std::runtime_error::runtime_error; }; // message "<file>:<line>: <reason>" (line 0 for JSON)
  ClusterConfig load_cluster_config(const std::filesystem::path&);
  StrategyConfig load_strategy_config(const std::filesystem::path&);
  ClusterConfig parse_cluster_config(std::string_view json, std::string_view source_name);
  StrategyConfig parse_strategy_config(std::string_view json, std::string_view source_name);
  ```
  JSON keys are the field names above (`snake_case`), nested objects for `autoscaler`, `score_weights`, `dp`, `backoff`. Node type: `{"name","cpu_m","mem_mib","hourly_cost_cents","initial_count","labels":{},"taints":["k=v"],"zones":[]}`. Missing keys take the defaults. These throw `InputError`: unknown enum strings, non-positive resources or DP units, `sample_percent` outside 1..100, `threads` 0, duplicate type names, invalid JSON.

- [ ] **Step 1: Failing tests** (`ConfigTest`): `ParsesCluster` (one type, check every field incl. taint `dedicated=gpu` → `KeyValue{"dedicated","gpu"}`); `DefaultsApplied` (`{}` strategy → defaults above); `UnknownStrategyRejected` (`{"placement":"magic"}` → `InputError` whose message contains `placement`); `NonPositiveResourcesRejected`; `InvalidJsonRejected`; `ExamplesParse` (loads both `examples/*.json` via `KSIM_SOURCE_DIR`).
- [ ] **Step 2: Run** `ctest --preset debug -R ConfigTest` → fail.
- [ ] **Step 3: Implement** with nlohmann/json; write the two example files (cluster: types `small` {4000, 16384, 20¢, 20 nodes, zones a/b/c} and `large` {16000, 65536, 70¢, 5 nodes, zones a/b/c}, autoscaler enabled min 25 max 200; strategy: all defaults, `"name": "kube-default"`).
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: JSON config loading with validation`

### Task 9: Trace CSV I/O

**Files:** Create `include/ksim/trace.hpp`, `src/trace.cpp`, `tests/test_trace.cpp`, `examples/node-events.csv`

**Interfaces:**
- Consumes: `Pod`, `InputError`.
- Produces:
  ```cpp
  struct NodeEvent { SimTime time_ms; enum class Action { Fail, Add } action; std::string target; }; // Fail: node name; Add: type name
  std::vector<Pod> read_trace_csv(std::istream&, std::string_view source_name);
  void write_trace_csv(std::ostream&, std::span<const Pod>);
  std::vector<NodeEvent> read_node_events_csv(std::istream&, std::string_view source_name);
  std::vector<Pod> load_trace(const std::filesystem::path&); std::vector<NodeEvent> load_node_events(const std::filesystem::path&);
  ```
  Trace header exactly `arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity`. Map fields `k=v;k=v`; tolerations `k=v;k=v`; anti_affinity `<topology_key>|k=v` (e.g. `zone|app=web`); empty = none. Rules: `arrival_ms ≥ 0` and non-decreasing; `duration_ms, cpu_m, mem_mib ≥ 1`; priority in `[0, 1000000]`; topology key `hostname` or `zone`. Node-events header `time_ms,action,target`, action `fail|add`, times non-decreasing. Errors: `InputError("<source>:<line>: <reason>")`, line numbers 1-based, header = line 1.

- [ ] **Step 1: Failing tests** (`TraceTest`): `RoundTrip` (3 pods with every field populated → write → read → equal fields); `RejectsUnsortedArrival` (row 2 earlier than row 1 → message contains `:3:`); `RejectsMissingColumn`; `RejectsNonNumber`; `RejectsPriorityOutOfRange`; `RejectsBadHeader`; `ReadsNodeEvents`.
- [ ] **Step 2: Run** `ctest --preset debug -R TraceTest` → fail.
- [ ] **Step 3: Implement** hand-written parser (split on `,`, no quoting; fields cannot contain commas; strip a trailing `\r`). Use `std::from_chars` for integers.
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: trace and node-event CSV I/O`

### Task 10: Synthetic generator

**Files:** Create `include/ksim/generator.hpp`, `src/generator.cpp`, `tests/test_generator.cpp`

**Interfaces:**
- Produces:
  ```cpp
  struct GeneratorConfig { std::uint64_t pods = 1000, seed = 42; std::int64_t rate_per_s = 50;
    SimTime mean_duration_ms = 300000; std::int64_t anti_affinity_percent = 0; };
  std::vector<Pod> generate_trace(const GeneratorConfig&);
  ```
  RNG `std::mt19937_64(seed)`. Our own mapping (in `generator.cpp`): `uniform01(rng) = (rng() >> 11) * 0x1.0p-53`; `weighted_index(rng, weights)`; exponential `-mean * std::log(1 - u)` rounded, minimum 1 ms. Arrivals: Poisson process (exponential gaps, mean `1000 / rate_per_s` ms, accumulated as integers). Shapes `{250,512},{500,1024},{1000,2048},{2000,4096},{4000,8192}` weights `30,30,20,15,5`. Priorities `0,100,1000` weights `70,20,10`. `anti_affinity_percent`% of pods get label `app=web` and anti-affinity `hostname|app=web`.

- [ ] **Step 1: Failing tests** (`GeneratorTest`): `Deterministic` (same seed → equal CSV text; different seed → different); `CountAndSorted` (1000 pods, arrivals non-decreasing); `ShapesFromMenu` (every request is one of the 5 shapes); `PriorityMixRoughly` (100k pods: share of priority 0 within 70% ± 2%).
- [ ] **Step 2: Run** `ctest --preset debug -R GeneratorTest` → fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: seeded synthetic trace generator`

### Task 11: Histogram and metrics

**Files:** Create `include/ksim/histogram.hpp`, `src/histogram.cpp`, `include/ksim/metrics.hpp`, `src/metrics.cpp`, `tests/test_metrics.cpp`

**Interfaces:**
- Produces:
  ```cpp
  // Log-bucket histogram: 64 power-of-two ranges x 16 linear sub-buckets; fixed memory, ~6% relative error.
  class LogHistogram { public: void record(std::uint64_t value);
    std::uint64_t percentile(double p) const; // p in [0,100]; 0 when empty
    std::uint64_t count() const; };
  struct TimelineRow { SimTime time_ms; std::uint32_t alive_nodes; double cpu_util, mem_util; std::uint64_t pending_pods, running_pods; };
  struct Summary {
    std::uint64_t pods_total = 0, pods_scheduled = 0, pods_unschedulable = 0, preemptions = 0, dp_fallbacks = 0;
    double pending_ms_mean = 0; SimTime pending_ms_p99 = 0;
    double cpu_util_avg = 0, mem_util_avg = 0; std::uint32_t nodes_peak = 0, nodes_added = 0, nodes_removed = 0;
    double cost_dollars = 0; SimTime sim_end_ms = 0;
    struct Wall { double total_ms = 0; std::uint64_t decision_us_p50 = 0, decision_us_p99 = 0; } wall;
  };
  class Metrics {
   public:
    void on_pod_bound_first_time(SimTime wait_ms);
    void on_decision(std::chrono::nanoseconds wall);
    void on_preemption(std::size_t victims); void on_dp_fallback();
    void on_node_added(); void on_node_removed(); void on_alive_count(std::uint32_t alive); // tracks nodes_peak
    void accumulate(SimTime dt_ms, Resources allocated, Resources allocatable); // time-weighted utilization
    void add_timeline_row(TimelineRow);
    Summary finish(const ClusterState&, SimTime end_ms, double wall_total_ms); // pods_total/scheduled/unschedulable and cost from state
    const std::vector<TimelineRow>& timeline() const;
  };
  std::string summary_to_json(const Summary&);                    // keys = field names, wall nested under "wall"
  std::string summary_to_json_without_wall(const Summary&);
  std::string summary_to_text(const Summary&);                    // human-readable, one "key: value" per line
  void write_timeline_csv(std::ostream&, std::span<const TimelineRow>); // header time_ms,alive_nodes,cpu_util,mem_util,pending_pods,running_pods
  ```
  `pods_scheduled` = pods with `first_bind_ms`; `pods_unschedulable` = pods still `Pending` at the end. `pending_ms_p99`: nearest rank on the sorted exact wait times. `cost_dollars = Σ_nodes lifetime_ms × hourly_cost_cents / 3'600'000 / 100` (lifetime ends at `removed_ms`, else `end_ms`). Utilization = Σ(allocated·dt) / Σ(allocatable·dt), 0 when the denominator is 0.

- [ ] **Step 1: Failing tests:** `HistogramTest.Percentiles` (record 1..10000 → p50 within 6% of 5000, p99 within 6% of 9900); `HistogramTest.Empty` (p99 == 0); `MetricsTest.PendingP99NearestRank` (waits 1..100 → p99 == 99); `MetricsTest.EmptyRunHasZeroUtilization` (no accumulate → util 0, not NaN); `MetricsTest.CostFromLifetime` (one node alive 1 h at 20¢ → 0.20); `MetricsTest.JsonWithoutWallOmitsWall`.
- [ ] **Step 2: Run** `ctest --preset debug -R "HistogramTest|MetricsTest"` → fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: latency histogram and run metrics`

### Task 12: Scheduler (sequential) and simulator event loop

**Files:** Create `include/ksim/scheduler.hpp`, `src/scheduler.cpp`, `include/ksim/simulator.hpp`, `src/simulator.cpp`, `tests/test_scheduler.cpp`, `tests/test_simulator.cpp`

**Interfaces:**
- Consumes: Tasks 2–11.
- Produces:
  ```cpp
  class ThreadPool; // forward declaration; defined in Task 17
  struct ScheduleResult { std::optional<NodeId> node; std::vector<PodId> preempted; bool dp_fallback = false; };
  class Scheduler {
   public:
    Scheduler(ClusterState&, const StrategyConfig&, NodeSearch&, ThreadPool* pool = nullptr); // pool unused until Task 17
    ScheduleResult schedule_one(PodId, SimTime now);                                   // binds on success
    std::vector<ScheduleResult> schedule_batch(std::span<const PodId>, SimTime now);  // result i belongs to input pod i
  };
  struct SimInput { ClusterConfig cluster; std::vector<Pod> pods; std::vector<NodeEvent> node_events; };
  struct SimOptions { bool check_invariants = false; };
  class Simulator { public: Simulator(SimInput, StrategyConfig, SimOptions = {}); Summary run();
    const std::vector<TimelineRow>& timeline() const; const ClusterState& state() const; };
  ```
  Scheduler placements in this task:
  - `kube-default`: candidates from `search.for_each_fit` → `passes_all_filters` → `weighted_score`; max score, ties → lowest NodeId. When `sample_percent < 100`, stop collecting after `max(100, alive * sample_percent / 100)` feasible nodes.
  - `first-fit`: first feasible node.
  - `best-fit`: min `max(free_after.cpu*1000/alloc.cpu, free_after.mem*1000/alloc.mem)`, ties lowest id.
  - `ffd-batch` and preemption come in Tasks 14–15. Until then `schedule_batch` is sequential `schedule_one`, `preemption` is ignored, and `ffd-batch` throws `std::logic_error("ffd-batch: not implemented")`.

  Simulator loop:
  1. Add `initial_count` nodes per type at t=0 (type order). Push `PodArrival` per pod and each node event (resolve `fail` names with `find_node` at apply time; unknown name → `InputError`). Hook `ClusterState::set_node_listener` → `search.update`.
  2. While the event queue is not empty: `t = top().time`. Before applying, append timeline rows for every boundary `k * timeline_interval_ms ≤ t` not yet written (state before the event), and `metrics.accumulate(t - last_t, …)`. Pop and apply **all** events with time `t`:
     - `PodArrival` → `queue.add`.
     - `PodFinish` → ignore if `generation != pod.generation` or pod not Running; else `finish`, cluster changed.
     - `NodeFail` → `fail_node`; returned pods `queue.add`.
     - `NodeAdd` → `add_node`, `metrics.on_node_added`, cluster changed.
     - `SchedulingCycle` → nothing (scheduling happens in step 3).
     - (`NodeIdleCheck`, `AutoscalerTick` in Task 18.)
  3. If the cluster changed: `queue.on_cluster_change(t)`. Then `ready = queue.pop_ready(t)`, `schedule_batch(ready, t)` (wall time per pod → `metrics.on_decision`). Success → push `PodFinish(t + duration, pod.generation)`; first bind → `on_pod_bound_first_time(t - arrival)`. Preempted pods → `queue.add`. Failures → `mark_unschedulable`.
  4. If `queue.next_backoff_ready()` has a value with no `SchedulingCycle` already pushed for that time, push one.
  5. If `check_invariants`, run it and throw `std::logic_error` on a violation.
  End: `metrics.finish` with `end_ms` = last event time.

- [ ] **Step 1: Failing scheduler tests** (`SchedulerTest`): `KubeDefaultSpreads` (2 equal empty nodes, 2 pods → nodes 0 then 1: LeastAllocated prefers the emptier node); `MostAllocatedPacks` (weights {0,1,0} → both on node 0); `FirstFitTakesLowestId`; `BestFitPicksTightest` (node 0 free 4000m, node 1 free 1500m, pod 1000m → node 1); `NoFitReturnsEmpty`; `SamplingStopsEarly` (300 nodes: 0–199 half-full, 200–299 empty; `sample_percent=100` → chosen id ≥ 200; `sample_percent=10` → chosen id < 100).
- [ ] **Step 2: Failing simulator tests** (`SimulatorTest`, invariants on): `RunsToCompletion` (2 nodes, 10 small pods → scheduled 10, unschedulable 0, `sim_end_ms` = last finish); `EmptyTrace` (zero pods → zero counts, terminates); `OversizedPodTerminates` (pod {999999, 1}, autoscaler off → unschedulable 1, returns); `NodeFailureRequeuesPods` (2 nodes, pods on node 0, fail node 0 at t=100 → pods rebind on node 1; every pod `Succeeded` exactly once; `pods_scheduled == pods_total`); `FinishFreesCapacityForSameTimeArrival` (1 node exactly full with pod A finishing at t=1000; pod B arrives at 1000 → B's wait is 0); `BackoffRetriesAfterChange` (full node; B arrives at 0 and fails; A finishes at 5000 → B binds at 6000); `DeterministicAcrossRuns` (`examples/sample-trace.csv` twice → equal `summary_to_json_without_wall`; generate this file now with `generate_trace({.pods=2000, .seed=42})` via a one-off test helper or the Task 13 CLI, and commit it).
- [ ] **Step 3: Run** `ctest --preset debug -R "SchedulerTest|SimulatorTest"` → fail.
- [ ] **Step 4: Implement** `scheduler.cpp`, `simulator.cpp`.
- [ ] **Step 5: Run** → PASS. Then the full suite `ctest --preset debug` → all PASS.
- [ ] **Step 6: Commit** `feat: scheduler pipeline and discrete-event simulator`

### Task 13: CLI `gen` and `run`

**Files:** Create `apps/ksim/main.cpp`, `apps/ksim/cli.hpp`, `apps/ksim/cli.cpp`, `apps/CMakeLists.txt`, `tests/test_cli.cpp`, `tests/data/bad-trace.csv`; Modify `CMakeLists.txt`, `tests/CMakeLists.txt`

**Interfaces:**
- Produces: library `ksim_cli` (cli.cpp, linked by app and tests) with `int run_cli(std::span<const std::string_view> args, std::ostream& out, std::ostream& err);`. Returns 0 OK, 2 bad input (`InputError`, bad flags), 1 internal error (any other exception). `main` forwards `argv` to it.
  ```
  ksim gen --out FILE [--pods N] [--seed S] [--rate-per-s R] [--mean-duration-ms D] [--anti-affinity-percent P]
  ksim run --cluster FILE --trace FILE --strategy FILE [--node-events FILE] [--out DIR] [--check-invariants]
  ksim compare ...   (Task 16)
  ksim --help
  ```
  `run` prints `summary_to_text` to `out`; with `--out DIR` it creates the folder and writes `summary.json` + `timeline.csv`.

- [ ] **Step 1: Failing tests** (`CliTest`, in-process via `run_cli`): `GenWritesTrace` (to a temp dir, then `load_trace` reads 50 pods); `RunPrintsSummary` (example cluster/strategy + generated trace → exit 0, output contains `pods_scheduled`); `RunWritesOutDir`; `UnknownFlagExit2`; `BadTraceExit2` (`tests/data/bad-trace.csv` with unsorted arrivals → exit 2, `err` contains `:3:`). Plus ctest `cli_bad_trace` running the real binary on the same file with `WILL_FAIL TRUE` (non-zero exit = pass).
- [ ] **Step 2: Run** `ctest --preset debug -R "CliTest|cli_"` → fail.
- [ ] **Step 3: Implement** (hand-written flag parser: `--name value` pairs plus boolean `--check-invariants`).
- [ ] **Step 4: Run** → PASS. Manual check: `./build/debug/apps/ksim run --cluster examples/cluster.json --trace examples/sample-trace.csv --strategy examples/strategy-default.json` prints a summary.
- [ ] **Step 5: Commit** `feat: ksim CLI with gen and run`

## Milestones 3–4: Preemption and packing

### Task 14: Preemption (greedy + DP knapsack)

**Files:** Create `include/ksim/preemption.hpp`, `src/preemption.cpp`, `tests/brute_force.hpp`, `tests/test_preemption.cpp`, `examples/strategy-dp.json`; Modify `src/scheduler.cpp`, `src/simulator.cpp`, `tests/test_scheduler.cpp`

**Interfaces:**
- Produces:
  ```cpp
  inline std::int64_t victim_cost(const Pod& p) { return std::int64_t{p.priority} + 1; }
  // Victims: pods on `node` with priority < preemptor.priority. nullopt if removing all of them still does not fit.
  std::optional<std::vector<PodId>> victims_greedy(const ClusterState&, const Pod& preemptor, NodeId);
  struct DpVictims { std::optional<std::vector<PodId>> victims; bool too_large = false; };
  DpVictims victims_dp(const ClusterState&, const Pod& preemptor, NodeId, const DpConfig&);
  struct PreemptionPlan { NodeId node; std::vector<PodId> victims; std::int64_t cost; };
  // candidates: alive nodes passing passes_non_resource_filters, ascending id. Picks min total cost, ties lowest id.
  std::optional<PreemptionPlan> plan_preemption(const ClusterState&, const Pod&, std::string_view strategy, const DpConfig&,
                                                std::span<const NodeId> candidates, bool& dp_fallback);
  ```
  **Greedy** (as `kube-scheduler`): sort eligible victims by priority ascending (ties id ascending), remove until the preemptor fits; then reprieve: walk removed victims from highest priority down, adding each back if the preemptor still fits. Return the rest sorted by id.

  **DP** (0/1 knapsack, min-cost cover): `need = requests − free(node)` clamped at 0, rounded **up** to units; victim `i` frees `(fc_i, fm_i)` = its requests rounded **down**. With `n` victims, if `n × (need_c + 1) × (need_m + 1) > max_cells` → `too_large`. Recurrence over two rolling cost layers plus one choice-bit layer per item for reconstruction:
  ```
  prev[0][0] = 0, every other cell = INF
  for item i:
    cur[c][m] = min(prev[c][m], prev[max(0, c - fc_i)][max(0, m - fm_i)] + cost_i); take[i][c][m] = (second term won)
  answer = final[need_c][need_m]; walk items from last to first following take[] to recover the set
  ```
  After reconstruction, assert the preemptor fits once the victims' exact requests are freed. In `plan_preemption`, `dp-knapsack` falls back to greedy for a node when `too_large`, or when DP finds no set but greedy does (rounding). Either case sets `dp_fallback = true`.

  Scheduler: when no node passes filters and `preemption != "none"`, collect candidates, call `plan_preemption`, `unbind` the victims, bind the preemptor, fill `ScheduleResult::preempted` and `dp_fallback`. Simulator: `metrics.on_preemption(victims.size())` and `on_dp_fallback()`.

- [ ] **Step 1: Failing tests** (`PreemptionTest`); node {4000, 8192} unless stated, all pod memory 256:
  - `GreedyEvictsLowestFirst`: pods prio 10 (2000m), prio 20 (2000m); preemptor prio 100 needs 2000m → victims `{prio-10 pod}`.
  - `GreedyReprieves`: pods prio 1 (500m), prio 2 (3000m), prio 3 (500m); preemptor needs 3000m → greedy removes prio 1 and 2, reprieves prio 1 → victims `{prio-2 pod}`.
  - `NoLowerPriorityNoPlan`: all pods priority ≥ preemptor → nullopt.
  - `DpBeatsGreedy`: four prio-0 pods (500m each) + one prio-1 pod (2000m); preemptor prio 100 needs 2000m → greedy victims = the four prio-0 pods (cost 4); DP victims = the prio-1 pod (cost 2).
  - `DpMatchesBruteForceRandom`: 500 random nodes with ≤ 12 pods, resources multiples of the units → DP cost == `brute_force_min_victim_cost` (in `tests/brute_force.hpp`: enumerate all 2ⁿ subsets).
  - `DpTooLargeFallsBack`: `max_cells = 10` → `dp_fallback == true`, plan equals greedy's.
  - `SchedulerTest.SchedulerPreempts`: full single node, high-priority arrival → bound, `preempted` non-empty, invariants hold.
- [ ] **Step 2: Run** `ctest --preset debug -R "PreemptionTest|SchedulerTest"` → fail.
- [ ] **Step 3: Implement** and wire into scheduler and simulator; add `examples/strategy-dp.json` (`"name": "dp"`, `"preemption": "dp-knapsack"`).
- [ ] **Step 4: Run** → PASS; full suite PASS.
- [ ] **Step 5: Commit** `feat: greedy and DP knapsack preemption, verified against brute force`

### Task 15: Packing (FFD batch + optimal oracle)

**Files:** Create `include/ksim/packing.hpp`, `src/packing.cpp`, `tests/test_packing.cpp`; Modify `src/scheduler.cpp`, `tests/test_scheduler.cpp`, `tests/brute_force.hpp`

**Interfaces:**
- Produces:
  ```cpp
  // Identical bins. An item that doesn't fit an empty bin -> std::invalid_argument.
  std::uint32_t ffd_bin_count(std::span<const Resources> items, Resources bin);
  std::uint32_t optimal_bin_count(std::span<const Resources> items, Resources bin); // n <= 16 else std::invalid_argument
  std::int64_t dominant_share_permille(Resources item, Resources reference); // max(cpu*1000/ref.cpu, mem*1000/ref.mem)
  ```
  FFD order: `dominant_share_permille(item, bin)` descending, ties by index. Optimal: `fits[mask]` for all 2ⁿ masks (sum fits one bin), then `dp[mask] = 1 + min dp[mask ^ sub]` over submasks `sub` of `mask` that contain mask's lowest set bit and have `fits[sub]`. O(3ⁿ).

  Scheduler `ffd-batch`: reorder the batch by (priority desc, `dominant_share_permille` against the largest node type's allocatable desc, id asc), then `first-fit` each pod (with preemption as configured); results still returned in input order.

- [ ] **Step 1: Failing tests** (`PackingTest`): `FfdSimple` (cpu items 6,5,4,3,2 with mem 1; bin {10, 100} → 2); `OptimalBeatsFfdCase` (a 2-D instance where FFD uses one more bin than optimal: find one with a seeded random search while writing the test, then hardcode it); `OptimalMatchesBruteForce` (300 random instances, n ≤ 8: equals `brute_force_bin_count`, which tries every assignment of items to at most n bins); `OptimalNeverWorseThanFfd` (300 random, n ≤ 14); `RejectsTooMany` (n = 17 → throws). `SchedulerTest.FfdBatchPlacesLargestFirst` (one node 4000m; batch [small 1000m, large 3500m], equal priority → `ffd-batch` binds large and small fails; `first-fit` binds small and large fails).
- [ ] **Step 2: Run** `ctest --preset debug -R "PackingTest|SchedulerTest"` → fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: FFD batch placement and exact bitmask-DP packing oracle`

### Task 16: `ksim compare`

**Files:** Modify `apps/ksim/cli.cpp`, `tests/test_cli.cpp`; Create `examples/strategy-firstfit.json`, `examples/strategy-ffd.json`

**Interfaces:**
- Consumes: `Simulator`, `load_*`.
- Produces: `ksim compare --cluster F --trace F --strategy A --strategy B [...] [--node-events F]` prints one aligned table, one row per strategy (`StrategyConfig::name`), columns `strategy, scheduled, unschedulable, preemptions, pending_p99_ms, cpu_util, mem_util, nodes_peak, cost_usd, decision_p99_us, dp_fallbacks`. Utilization with 3 decimals, cost with 2.

- [ ] **Step 1: Failing tests:** `CliTest.CompareTable` (2 strategies → exit 0, a header line and 2 data lines starting with each strategy name); `CliTest.CompareNeedsTwo` (one strategy → exit 2).
- [ ] **Step 2: Run** `ctest --preset debug -R CliTest` → fail.
- [ ] **Step 3: Implement**; add the two example strategies (`first-fit`; `ffd-batch`).
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** `feat: ksim compare`

## Milestone 5: Performance

### Task 17: Thread pool and parallel filter/score

**Files:** Create `include/ksim/thread_pool.hpp`, `src/thread_pool.cpp`, `tests/test_thread_pool.cpp`; Modify `src/scheduler.cpp`, `src/simulator.cpp`, `tests/test_simulator.cpp`

**Interfaces:**
- Produces:
  ```cpp
  class ThreadPool { public: explicit ThreadPool(std::uint32_t threads); ~ThreadPool();  // joins
    // Splits [0, n) into contiguous chunks (one per thread), runs fn(begin, end) on them, blocks until all finish.
    // After all chunks finish, rethrows the exception from the lowest-index failing chunk.
    void parallel_for(std::size_t n, const std::function<void(std::size_t, std::size_t)>& fn);
    std::uint32_t size() const; };
  ```
  `std::jthread` workers, a mutex + condition variable, one job at a time. Scheduler `kube-default` with a pool and ≥ 64 candidates: collect resource-feasible ids sequentially from `NodeSearch`, apply the sampling limit, then `parallel_for` writes `pass[i]` and `score[i]` into pre-sized vectors, then a sequential reduce in index order (determinism). The Simulator owns the pool and creates it when `threads > 1`.

- [ ] **Step 1: Failing tests:** `ThreadPoolTest.CoversRangeOnce` (n=10007, 8 threads, atomic counter per index == 1); `ThreadPoolTest.PropagatesException`; `ThreadPoolTest.ZeroItems`. `SimulatorTest.DeterministicAcrossThreadCounts`: 500 nodes, 5000 generated pods; `threads=1` vs `threads=8` → identical `summary_to_json_without_wall`.
- [ ] **Step 2: Run** `ctest --preset debug -R "ThreadPoolTest|SimulatorTest"` → fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** → PASS. Then on Linux: `cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan -R "ThreadPool|Deterministic"` → PASS, no TSan reports.
- [ ] **Step 5: Commit** `feat: parallel filter/score with deterministic merge`

## Milestone 6: Autoscaler

### Task 18: Autoscaler (greedy + DP cover) and scale-down

**Files:** Create `include/ksim/autoscaler.hpp`, `src/autoscaler.cpp`, `tests/test_autoscaler.cpp`; Modify `src/simulator.cpp`, `tests/test_simulator.cpp`, `tests/brute_force.hpp`, `examples/strategy-dp.json`

**Interfaces:**
- Produces:
  ```cpp
  struct ScaleUpPlan { std::vector<std::uint32_t> add_per_type; std::int64_t hourly_cost_cents = 0; bool dp_fallback = false; };
  // pending: requests of unschedulable pods. Pods that fit no type even on an empty node are ignored.
  // Total nodes added <= max_new_nodes. Resources only: selectors/taints are not considered (README simplification).
  ScaleUpPlan plan_scale_up(std::span<const NodeType> types, std::span<const Resources> pending,
                            std::string_view strategy, const DpConfig&, std::uint32_t max_new_nodes);
  std::int64_t min_cover_cost_dp(std::span<const NodeType> types, Resources demand, const DpConfig&,
                                 std::vector<std::uint32_t>& counts_out, bool& too_large);
  ```
  Demand `D = Σ pending`. **greedy**: dominant resource = cpu if `D.cpu * max_type_mem ≥ D.mem * max_type_cpu`, else mem (cross-multiplied, no floats); repeatedly add the type minimizing `hourly_cost_cents / allocatable_r` (cross-multiplied, ties lower index), subtracting its capacity from D (clamped at 0), until D is zero or the cap is reached. **dp-cover**: units from `DpConfig::autoscale_*`, demand rounded up, type capacity rounded down (types with 0 units in both dimensions skipped); unbounded 2-D knapsack `dp[c][m] = min_t cost_t + dp[max(0,c−tc)][max(0,m−tm)]` over increasing (c, m), reconstruct counts; table over `max_cells` → `too_large` → greedy, `dp_fallback = true`. **Both** then FFD the pending pods (`dominant_share_permille` order) onto the planned nodes; each pod that does not fit gets the cheapest single type that fits it alone (if under the cap) and goes there.

  Simulator (when `cluster.autoscaler.enabled`):
  - After a scheduling pass leaves `unschedulable_count() > 0` and no tick is pending → push `AutoscalerTick` at `t + tick_ms`.
  - On `AutoscalerTick`: cap = `max_nodes − alive`; plan from the requests of `queue.unschedulable()`; add the nodes at `t` (no provisioning delay); if ≥ 1 node was added → cluster changed. A tick that adds nothing does not reschedule itself (this guarantees termination).
  - When a node becomes empty (finish, unbind, preemption) → push `NodeIdleCheck(node, node.generation)` at `t + idle_ms`. On check: if alive, empty, generation unchanged, and `alive > min_nodes` → `remove_node`, `on_node_removed`.

- [ ] **Step 1: Failing tests** (`AutoscalerTest`): `GreedyCheapestPerUnit` (types small {4000, 16384, 20¢}, large {16000, 65536, 70¢}; pending 4× {4000, 8192} → add 1 large, cost 70); `DpMatchesBruteForceRandom` (200 random cases, 2–3 types, small demand: `min_cover_cost_dp` == `brute_force_min_cover_cost`, which enumerates 0..8 nodes per type); `PlanVerifiedByPacking` (one type {4000, 16384}; three pods {2500, 1024}: totals 7500m are covered by 2 nodes, but no two pods share a node → both strategies return 3 nodes); `CapRespected` (`max_new_nodes = 1`); `IgnoresImpossiblePods`; `DpTooLargeFallsBack`. Simulator (`SimulatorAutoscaleTest`): `ScalesUpWhenFull` (0 initial nodes, 10 pods → `nodes_added > 0`, all scheduled); `ScalesDownWhenIdle` (`nodes_removed > 0`, alive at end ≥ `min_nodes`); `OversizedPodDoesNotScaleForever` (pod larger than every type → terminates, `nodes_added == 0`).
- [ ] **Step 2: Run** `ctest --preset debug -R "Autoscale"` → fail.
- [ ] **Step 3: Implement**; set `"autoscaler": "dp-cover"` in `examples/strategy-dp.json`.
- [ ] **Step 4: Run** → PASS; full suite PASS.
- [ ] **Step 5: Commit** `feat: greedy and DP-cover autoscaler with scale-down`

## Milestones 5 (cont.) and 7: Benchmarks, CI, real traces, README

### Task 19: Benchmarks and scale run

**Files:** Create `bench/CMakeLists.txt`, `bench/bench_search.cpp`, `bench/bench_preemption.cpp`, `bench/bench_packing.cpp`, `bench/bench_scheduler.cpp`, `examples/cluster-10k.json`; Modify `CMakeLists.txt`

**Interfaces:**
- Produces target `ksim_bench` (only with `KSIM_BUILD_BENCH=ON`). Benchmarks, all inputs seeded with 42:
  - `BM_Search/{linear,segtree}/{1000,10000}` on a 90%-full cluster: time per first-fit `for_each_fit` query.
  - `BM_Preempt/{greedy,dp}/{8,32,110}` victims per node: time, plus counter `cost` (mean victim cost).
  - `BM_Packing/{ffd,optimal}/{10,14,16}` items: time, plus counter `bins` (mean over 100 instances).
  - `BM_ScheduleOne/threads:{1,2,4,8}` at 10,000 nodes: time per decision.

- [ ] **Step 1: Implement** the 4 files and `examples/cluster-10k.json` (10,000 initial nodes, autoscaler off).
- [ ] **Step 2: Run** `cmake --preset release && cmake --build --preset release && ./build/release/bench/ksim_bench --benchmark_min_time=0.2s`. Expected: all run; segtree faster than linear at 10,000; `optimal` bins ≤ `ffd` bins; dp `cost` ≤ greedy `cost`. If an expectation fails, investigate before continuing; never edit a benchmark to hide a result.
- [ ] **Step 3: Scale run:** `ksim gen --pods 1000000 --rate-per-s 2000 --out data/1m.csv`, then `ksim run --cluster examples/cluster-10k.json --trace data/1m.csv --strategy <default with threads 8>`. Record wall time and decision p99 (targets < 5 min and < 1 ms; report the real numbers either way).
- [ ] **Step 4: Commit** `bench: search, preemption, packing, scheduler benchmarks`

### Task 20: CI

**Files:** Create `.github/workflows/ci.yml`

**Interfaces:** Jobs: `linux` matrix `{gcc-13, clang-17}` × preset `debug` (build + ctest); `linux-asan` (clang, `asan` preset, full suite); `linux-tsan` (clang, `tsan` preset, tests matching `ThreadPool|Deterministic`); `windows` (MSVC via `ilammy/msvc-dev-cmd@v1`, `debug` preset). Cache `build/*/_deps` keyed on the `CMakeLists.txt` hash.

- [ ] **Step 1: Write** the workflow.
- [ ] **Step 2: Push** and run `gh run watch` on the triggered run. Expected: all jobs green. Fix real failures (MSVC warnings, sanitizer reports) in the code, never by disabling checks.
- [ ] **Step 3: Commit** `ci: GCC, Clang, sanitizers, MSVC`

### Task 21: Real trace converter and plots

**Files:** Create `tools/convert_trace.py`, `tools/plot.py`, `tools/README.md`, `tools/requirements.txt`, `examples/real-sample.csv`

**Interfaces:**
- `python3 tools/convert_trace.py --input <raw file(s)> --out trace.csv [--limit N]` writes the exact Task 9 schema, sorted by arrival.
- `python3 tools/plot.py results/a results/b --out docs/img/` reads each `timeline.csv` and writes `utilization.png` and `pending.png` (matplotlib, dev-only, in `tools/requirements.txt`).

- [ ] **Step 1: Choose the dataset.** Check format, download size, and license of Alibaba cluster-trace-v2018 (`batch_task` / `batch_instance`) and Google cluster data. Pick one with per-task CPU/memory requests and start/end times that can be fetched in ≤ 2 GB. At the top of `tools/README.md`, record the choice, source URL, license, and field mapping (how normalized memory becomes MiB, how its priorities map to `[0, 1000000]`).
- [ ] **Step 2: Implement** the converter (stdlib `csv` only) with doctests on the row-mapping function; run `python3 -m doctest tools/convert_trace.py` → no output (pass).
- [ ] **Step 3: Produce** `examples/real-sample.csv` (≤ 1 MB) and run `ksim run --cluster examples/cluster.json --trace examples/real-sample.csv --strategy examples/strategy-default.json` → exit 0.
- [ ] **Step 4: Implement** `plot.py`; run it on two `ksim run --out` folders → two PNGs exist.
- [ ] **Step 5: Commit** `tools: public trace converter and plots`

### Task 22: README with real results

**Files:** Create `README.md`, `docs/results.md`, `docs/img/*.png`

- [ ] **Step 1: Generate results** with committed commands, saved in `docs/results.md` along with the exact commands and machine info (CPU, OS, compiler): `ksim compare` over all example strategies on `sample-trace.csv` and `real-sample.csv`; `ksim_bench` output; the 1M-pod scale run.
- [ ] **Step 2: Write README:** one-paragraph pitch; ASCII architecture (event loop → queue → filter → score → bind, preemption, autoscaler); "Algorithms and why" table (algorithm, problem it solves, complexity, measured comparison from `docs/results.md`); simplifications vs real `kube-scheduler` (one-directional anti-affinity, immediate preemption, no provisioning delay, pods restart from scratch, victim cost = Σ(priority+1), autoscaler ignores selectors/taints); quick start (build, `gen`, `run`, `compare`); testing (brute-force verification, invariants, determinism, sanitizers).
- [ ] **Step 3: Verify** every number in the README appears in `docs/results.md`.
- [ ] **Step 4: Commit and push** `docs: README with measured results`
- [ ] **Step 5: Ask the user** whether to make the GitHub repo public now (`gh repo edit --visibility public --accept-visibility-change-consequences`). Do not change visibility without a yes.

---

## Spec coverage

| Spec item | Task |
|---|---|
| G1 determinism | 3, 10, 12, 17 |
| G2 queue / filter / score / bind / preemption | 4, 5, 6, 12, 14 |
| G3 strategies + compare | 12, 14, 15, 16, 18 |
| G4 DP verified by brute force | 14, 15, 18 |
| G5 scale | 7, 17, 19 |
| G6 reports | 11, 13, 16 |
| G7 synthetic + real trace | 10, 21 |
| G8 tests, benchmarks, CI, sanitizers | all, 19, 20 |
| G9 README | 22 |
| 7.1 linear / segtree / sample | 7, 12 |
| 7.2 placements + oracle | 12, 15 |
| 7.3 preemption | 14 |
| 7.4 autoscaler + scale-down | 18 |
| 7.5 heaps, anti-affinity map, histogram | 3, 4, 2, 11 |
| 10 invariants, determinism, brute force | 2, 12, 14, 15, 17, 18 |
