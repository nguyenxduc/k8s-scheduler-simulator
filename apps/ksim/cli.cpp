#include "cli.hpp"

#include "ksim/config.hpp"
#include "ksim/generator.hpp"
#include "ksim/kube_sync.hpp"
#include "ksim/live_scheduler.hpp"
#include "ksim/metrics.hpp"
#include "ksim/server.hpp"
#include "ksim/simulator.hpp"
#include "ksim/telemetry.hpp"
#include "ksim/trace.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ksim {

namespace {

constexpr const char* kUsage =
    "usage:\n"
    "  ksim gen --out FILE [--pods N] [--seed S] [--rate-per-s R] [--mean-duration-ms D]\n"
    "           [--anti-affinity-percent P]\n"
    "  ksim run --cluster FILE --trace FILE --strategy FILE [--node-events FILE] [--out DIR]\n"
    "           [--check-invariants]\n"
    "  ksim compare --cluster FILE --trace FILE --strategy A --strategy B [...] [--node-events FILE]\n"
    "  ksim serve [--port N] [--host ADDR] [--web-dir DIR] [--kube-proxy URL] [--cluster FILE]\n"
    "             [--strategy FILE]\n"
    "  ksim schedule --api URL [--scheduler-name NAME] [--strategy FILE] [--threads N]\n"
    "                [--bind-workers N] [--metrics-host ADDR] [--metrics-port N]\n"
    "                [--drain-ms N]\n"
    "  ksim --help\n";

struct UsageError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// "--name value" pairs plus boolean switches. Repeated flags keep every value.
class Flags {
 public:
  Flags(std::span<const std::string_view> args, const std::set<std::string>& valued,
        const std::set<std::string>& switches) {
    for (std::size_t i = 0; i < args.size(); ++i) {
      const std::string name(args[i]);
      if (switches.contains(name)) {
        switches_.insert(name);
      } else if (valued.contains(name)) {
        if (i + 1 >= args.size()) throw UsageError("flag " + name + " needs a value");
        values_[name].emplace_back(args[++i]);
      } else {
        throw UsageError("unknown flag '" + name + "'");
      }
    }
  }

  const std::string& required(const std::string& name) const {
    auto it = values_.find(name);
    if (it == values_.end()) throw UsageError("missing required flag " + name);
    return it->second.back();
  }
  std::optional<std::string> optional(const std::string& name) const {
    auto it = values_.find(name);
    if (it == values_.end()) return std::nullopt;
    return it->second.back();
  }
  std::vector<std::string> all(const std::string& name) const {
    auto it = values_.find(name);
    return it == values_.end() ? std::vector<std::string>{} : it->second;
  }
  bool has(const std::string& name) const { return switches_.contains(name); }

  template <typename Int>
  Int integer(const std::string& name, Int fallback) const {
    auto text = optional(name);
    if (!text) return fallback;
    Int value{};
    const auto [ptr, ec] = std::from_chars(text->data(), text->data() + text->size(), value);
    if (ec != std::errc{} || ptr != text->data() + text->size()) {
      throw UsageError("flag " + name + " needs an integer, got '" + *text + "'");
    }
    return value;
  }

 private:
  std::map<std::string, std::vector<std::string>> values_;
  std::set<std::string> switches_;
};

// Turns SIGINT and SIGTERM into a flag for as long as it lives.
class StopSignal {
 public:
  StopSignal() {
    raised_ = false;
    old_int_ = std::signal(SIGINT, on_signal);
    old_term_ = std::signal(SIGTERM, on_signal);
  }
  ~StopSignal() {
    std::signal(SIGINT, old_int_);
    std::signal(SIGTERM, old_term_);
  }
  StopSignal(const StopSignal&) = delete;
  StopSignal& operator=(const StopSignal&) = delete;
  static bool raised() { return raised_; }

 private:
  static void on_signal(int) { raised_ = true; }
  static inline std::atomic<bool> raised_{false};
  static_assert(std::atomic<bool>::is_always_lock_free);  // or a handler could not touch it
  void (*old_int_)(int);
  void (*old_term_)(int);
};
constexpr auto kSignalPoll = std::chrono::milliseconds(100);

int cmd_gen(std::span<const std::string_view> args, std::ostream& out) {
  const Flags f(args, {"--out", "--pods", "--seed", "--rate-per-s", "--mean-duration-ms", "--anti-affinity-percent"},
                {});
  GeneratorConfig g;
  g.pods = f.integer<std::uint64_t>("--pods", g.pods);
  g.seed = f.integer<std::uint64_t>("--seed", g.seed);
  g.rate_per_s = f.integer<std::int64_t>("--rate-per-s", g.rate_per_s);
  g.mean_duration_ms = f.integer<SimTime>("--mean-duration-ms", g.mean_duration_ms);
  g.anti_affinity_percent = f.integer<std::int64_t>("--anti-affinity-percent", g.anti_affinity_percent);
  const std::string path = f.required("--out");
  const std::vector<Pod> pods = generate_trace(g);
  std::ofstream file(path, std::ios::binary);
  if (!file) throw InputError(path + ":0: cannot open for writing");
  write_trace_csv(file, pods);
  out << "wrote " << pods.size() << " pods to " << path << '\n';
  return 0;
}

SimInput load_input(const Flags& f) {
  SimInput in;
  in.cluster = load_cluster_config(f.required("--cluster"));
  in.pods = load_trace(f.required("--trace"));
  if (auto events = f.optional("--node-events")) in.node_events = load_node_events(*events);
  return in;
}

int cmd_run(std::span<const std::string_view> args, std::ostream& out) {
  const Flags f(args, {"--cluster", "--trace", "--strategy", "--node-events", "--out"}, {"--check-invariants"});
  // Check all required flags before doing any work.
  const std::string strategy_path = f.required("--strategy");
  f.required("--cluster");
  f.required("--trace");
  SimInput input = load_input(f);
  StrategyConfig strategy = load_strategy_config(strategy_path);

  // Check the result files are writable before the run, so a bad --out fails now and not after
  // it. Append mode leaves earlier results intact if the run then fails.
  const auto result = [&](const char* name) { return std::filesystem::path(*f.optional("--out")) / name; };
  if (auto dir = f.optional("--out")) {
    if (dir->empty()) throw UsageError("flag --out needs a directory");
    std::error_code ec;
    std::filesystem::create_directories(*dir, ec);
    if (ec) throw InputError(*dir + ":0: cannot create directory: " + ec.message());
    for (const char* name : {"summary.json", "timeline.csv"}) {
      const bool existed = std::filesystem::exists(result(name), ec);
      if (!std::ofstream(result(name), std::ios::binary | std::ios::app)) {
        throw InputError(result(name).string() + ":0: cannot open for writing");
      }
      if (!existed) std::filesystem::remove(result(name), ec);
    }
  }

  Simulator sim(std::move(input), std::move(strategy), SimOptions{.check_invariants = f.has("--check-invariants")});
  const Summary summary = sim.run();
  out << summary_to_text(summary);

  if (auto dir = f.optional("--out")) {
    std::ofstream json(result("summary.json"), std::ios::binary);
    std::ofstream csv(result("timeline.csv"), std::ios::binary);
    json << summary_to_json(summary) << '\n';
    write_timeline_csv(csv, sim.timeline());
    if (!json.flush() || !csv.flush()) throw InputError(*dir + ":0: cannot write results");
  }
  return 0;
}

int cmd_compare(std::span<const std::string_view> args, std::ostream& out) {
  const Flags f(args, {"--cluster", "--trace", "--strategy", "--node-events"}, {});
  const std::vector<std::string> strategy_paths = f.all("--strategy");
  if (strategy_paths.size() < 2) throw UsageError("compare needs at least two --strategy files");
  f.required("--cluster");
  f.required("--trace");
  const SimInput input = load_input(f);
  std::vector<StrategyConfig> strategies;
  for (const auto& path : strategy_paths) strategies.push_back(load_strategy_config(path));

  char line[256];
  std::snprintf(line, sizeof line, "%-16s %10s %14s %12s %15s %9s %9s %11s %9s %16s %13s\n", "strategy", "scheduled",
                "unschedulable", "preemptions", "pending_p99_ms", "cpu_util", "mem_util", "nodes_peak", "cost_usd",
                "decision_p99_us", "dp_fallbacks");
  out << line;
  for (const StrategyConfig& strategy : strategies) {
    Simulator sim(input, strategy);
    const Summary s = sim.run();
    std::snprintf(line, sizeof line, "%-16s %10llu %14llu %12llu %15lld %9.3f %9.3f %11u %9.2f %16llu %13llu\n",
                  strategy.name.c_str(), static_cast<unsigned long long>(s.pods_scheduled),
                  static_cast<unsigned long long>(s.pods_unschedulable), static_cast<unsigned long long>(s.preemptions),
                  static_cast<long long>(s.pending_ms_p99), s.cpu_util_avg, s.mem_util_avg, s.nodes_peak,
                  s.cost_dollars, static_cast<unsigned long long>(s.wall.decision_us_p99),
                  static_cast<unsigned long long>(s.dp_fallbacks));
    out << line;
  }
  return 0;
}

std::string url_host(const std::string& host) { return host.find(':') == std::string::npos ? host : "[" + host + "]"; }  // IPv6

int cmd_serve(std::span<const std::string_view> args, std::ostream& out) {
  const Flags f(args, {"--port", "--host", "--web-dir", "--kube-proxy", "--cluster", "--strategy"}, {});
  ServeOptions o;
  const int port = f.integer<int>("--port", o.port);
  if (port < 0 || port > 65535) throw UsageError("flag --port needs a value between 0 and 65535");
  o.port = port;
  o.host = f.optional("--host").value_or(o.host);
  o.web_dir = f.optional("--web-dir").value_or(o.web_dir.string());
  o.kube_proxy = f.optional("--kube-proxy");
  o.cluster = f.optional("--cluster").value_or(o.cluster.string());
  o.strategy = f.optional("--strategy").value_or(o.strategy.string());
  const std::string host = url_host(o.host);
  StopSignal signal;
  Server server(std::move(o));
  out << "ksim serve: listening on http://" << host << ':' << server.bound_port() << "/" << std::endl;  // flushed: run() blocks
  // A handler may not take locks, so a thread watches its flag and stops the server.
  std::jthread watcher([&server](std::stop_token done) {
    while (!done.stop_requested()) {
      if (StopSignal::raised()) return server.stop();
      std::this_thread::sleep_for(kSignalPoll);
    }
  });
  server.run();
  return 0;
}

// Logs what the sync reports, once per change.
class SyncReporter {
 public:
  explicit SyncReporter(JsonLog& log) : log_(log) {}
  void report(const SyncStatus& s) {
    if (s.state != state_) log_.info("sync " + s.state, {{"nodes", s.nodes}, {"pods", s.pods}});
    if (s.last_error != error_ && !s.last_error.empty()) log_.warn("sync error", {{"error", s.last_error}});
    for (const std::string& note : s.ignored) {
      if (std::find(notes_.begin(), notes_.end(), note) == notes_.end()) log_.info("not modelled", {{"what", note}});
    }
    state_ = s.state;
    error_ = s.last_error;
    notes_ = s.ignored;
  }

 private:
  JsonLog& log_;
  std::string state_, error_;
  std::vector<std::string> notes_;
};

int cmd_schedule(std::span<const std::string_view> args, std::ostream& out, std::ostream& err) {
  const Flags f(args, {"--api", "--scheduler-name", "--strategy", "--threads", "--bind-workers", "--metrics-host", "--metrics-port",
                       "--drain-ms"}, {});
  const auto in_range = [&f](const char* name, int fallback, int low, int high) {
    const int v = f.integer<int>(name, fallback);
    if (v < low || v > high) throw UsageError(std::string("flag ") + name + " needs a value between " + std::to_string(low) + " and " + std::to_string(high));
    return v;
  };
  const std::string api = f.required("--api");
  LiveSchedulerOptions o;
  o.scheduler_name = f.optional("--scheduler-name").value_or(o.scheduler_name);
  if (o.scheduler_name.empty()) throw UsageError("flag --scheduler-name needs a name");
  if (o.scheduler_name == "default-scheduler") throw UsageError("--scheduler-name default-scheduler would compete with the cluster's own scheduler");
  if (const auto strategy = f.optional("--strategy")) o.strategy = load_strategy_config(*strategy);
  o.strategy.threads = static_cast<std::uint32_t>(in_range("--threads", static_cast<int>(o.strategy.threads), 1, 256));
  o.bind_workers = static_cast<std::uint32_t>(in_range("--bind-workers", static_cast<int>(o.bind_workers), 1, 256));
  const std::string metrics_host = f.optional("--metrics-host").value_or("127.0.0.1");
  if (metrics_host.empty()) throw UsageError("flag --metrics-host needs an address");
  const int metrics_port = in_range("--metrics-port", 9464, 0, 65535);
  const std::chrono::milliseconds drain(in_range("--drain-ms", 5000, 0, 600'000));

  StopSignal signal;
  JsonLog log(err);
  KubeBinder binder(api);
  LiveScheduler scheduler(o, [&binder](const BindRequest& r) { return binder.bind(r); }, log);
  MetricsServer metrics(metrics_host, metrics_port, [&scheduler] { return scheduler.metrics_text(); });
  KubeSync sync(scheduler, api);
  out << "ksim schedule: placing pods with schedulerName " << o.scheduler_name << "; metrics on http://" << url_host(metrics_host) << ':'
      << metrics.bound_port() << "/metrics" << std::endl;
  scheduler.start();
  sync.start();
  SyncReporter reporter(log);
  while (!StopSignal::raised()) {
    reporter.report(sync.status());
    std::this_thread::sleep_for(kSignalPoll);
  }
  log.info("stopping", {{"drain_ms", drain.count()}});
  const std::size_t dropped = scheduler.stop(drain);
  sync.stop();
  log.info("stopped", {{"dropped_bindings", dropped}});
  return 0;
}

}  // namespace

int run_cli(std::span<const std::string_view> args, std::ostream& out, std::ostream& err) {
  try {
    if (args.empty()) throw UsageError("missing command");
    const std::string_view command = args[0];
    const auto rest = args.subspan(1);
    if (command == "--help" || command == "-h" || command == "help") {
      out << kUsage;
      return 0;
    }
    if (command == "gen") return cmd_gen(rest, out);
    if (command == "run") return cmd_run(rest, out);
    if (command == "compare") return cmd_compare(rest, out);
    if (command == "serve") return cmd_serve(rest, out);
    if (command == "schedule") return cmd_schedule(rest, out, err);
    throw UsageError("unknown command '" + std::string(command) + "'");
  } catch (const UsageError& e) {
    err << "ksim: " << e.what() << '\n' << kUsage;
    return 2;
  } catch (const InputError& e) {
    err << "ksim: " << e.what() << '\n';
    return 2;
  } catch (const std::invalid_argument& e) {
    err << "ksim: " << e.what() << '\n';
    return 2;
  } catch (const std::exception& e) {
    err << "ksim: internal error: " << e.what() << '\n';
    return 1;
  }
}

}  // namespace ksim
