#include "ksim/jobs.hpp"

#include "ksim/generator.hpp"
#include "ksim/simulator.hpp"
#include "ksim/trace.hpp"

#include <algorithm>

namespace ksim {

namespace {

constexpr std::uint32_t kMaxGeneratedPods = 100'000;

Labels labels_of(const nlohmann::json& j) {
  Labels out;
  for (const auto& [k, v] : j.items()) out[k] = v.get<std::string>();
  return out;
}

}  // namespace

JobRunner::JobRunner(std::filesystem::path examples_dir, ClusterConfig autoscale_types)
    : examples_dir_(std::move(examples_dir)), autoscale_types_(std::move(autoscale_types)) {}

JobRunner::~JobRunner() {
  {
    std::lock_guard lock(mu_);
    for (auto& [id, job] : jobs_) job->cancel = true;
  }
  if (worker_.joinable()) worker_.join();
}

std::string JobRunner::start(SimulateRequest request, const Playground& playground) {
  if (request.trace != "sample" && request.trace != "alibaba" && request.trace != "generate") {
    throw InputError("trace must be sample, alibaba or generate");
  }
  if (request.trace == "generate" && (request.generate_pods < 1 || request.generate_pods > kMaxGeneratedPods)) {
    throw InputError("generate_pods must be between 1 and 100000");
  }
  if (request.strategies.empty()) throw InputError("at least one strategy is required");

  // Build the starting cluster now: the playground may change once start returns.
  ClusterConfig cluster;
  std::vector<std::string> unpriced;
  if (request.use_playground_nodes) {
    cluster.autoscaler = autoscale_types_.autoscaler;
    // shortcut: cordoned (unschedulable) playground nodes are left out of the starting cluster.
    const nlohmann::json snapshot = playground.export_snapshot();
    for (const auto& n : snapshot.at("nodes")) {
      if (!n.at("schedulable").get<bool>()) continue;
      NodeType t;
      t.name = n.at("name").get<std::string>();
      t.allocatable = {n.at("allocatable").at("cpu_m").get<std::int64_t>(), n.at("allocatable").at("mem_mib").get<std::int64_t>(),
                       n.at("allocatable").at("gpu").get<std::int64_t>()};
      t.labels = labels_of(n.at("labels"));
      for (const auto& kv : n.at("taints")) t.taints.push_back({kv.at("key").get<std::string>(), kv.at("value").get<std::string>()});
      if (n.at("hourly_cost_cents").is_null()) {
        unpriced.push_back(t.name);
      } else {
        t.hourly_cost_cents = n.at("hourly_cost_cents").get<std::int64_t>();
      }
      t.initial_count = 1;
      t.buyable = false;  // the autoscaler buys only the cluster file's types
      cluster.node_types.push_back(std::move(t));
    }
    if (cluster.node_types.empty()) throw InputError("the playground has no schedulable nodes to start from");
    for (const NodeType& t : autoscale_types_.node_types) {
      for (const NodeType& have : cluster.node_types) {
        if (have.name == t.name) throw InputError("playground node '" + t.name + "' has the same name as an autoscaler node type");
      }
    }
    for (NodeType t : autoscale_types_.node_types) {  // the autoscaler may buy these, none exist at the start
      t.initial_count = 0;
      cluster.node_types.push_back(std::move(t));
    }
  }

  std::lock_guard lock(mu_);
  auto running = [&] {
    return std::any_of(jobs_.begin(), jobs_.end(), [](const auto& e) { return e.second->status.state == "running"; });
  };
  if (running()) throw InputError("a simulate job is already running");
  if (worker_.joinable()) worker_.join();  // the previous thread has finished its work

  auto job = std::make_shared<Job>();
  job->status.id = "job-" + std::to_string(next_id_++);
  job->status.state = "running";
  job->status.unpriced_nodes = std::move(unpriced);
  jobs_[job->status.id] = job;
  order_.push_back(job->status.id);
  // Drop the oldest finished jobs beyond the retention limit.
  for (auto it = order_.begin(); order_.size() > kKeepFinished + 1 && it != order_.end();) {
    if (jobs_.at(*it)->status.state == "running") {
      ++it;
    } else {
      jobs_.erase(*it);
      it = order_.erase(it);
    }
  }
  worker_ = std::thread([this, job, request = std::move(request), cluster = std::move(cluster)]() mutable {
    run(job, std::move(request), std::move(cluster));
  });
  return job->status.id;
}

void JobRunner::update(const std::shared_ptr<Job>& job, const std::function<void(JobStatus&)>& fn) {
  std::lock_guard lock(mu_);
  fn(job->status);
}

void JobRunner::run(std::shared_ptr<Job> job, SimulateRequest request, ClusterConfig cluster) {
  try {
    SimInput input;
    if (request.use_playground_nodes) {
      input.cluster = std::move(cluster);
    } else {
      input.cluster = load_cluster_config(examples_dir_ / "cluster.json");
    }
    if (request.trace == "generate") {
      GeneratorConfig g;
      g.pods = request.generate_pods;
      input.pods = generate_trace(g);
    } else {
      input.pods = load_trace(examples_dir_ / (request.trace == "sample" ? "sample-trace.csv" : "real-sample.csv"));
    }
    const bool priced = job->status.unpriced_nodes.empty();  // fixed at start, read before any other thread can change it
    const double count = static_cast<double>(request.strategies.size());
    for (std::size_t i = 0; i < request.strategies.size(); ++i) {
      SimOptions opt;
      opt.cancel = &job->cancel;
      opt.on_progress = [&, i](double p) {
        update(job, [&](JobStatus& s) { s.progress = (static_cast<double>(i) + p) / count; });
      };
      Simulator sim(input, request.strategies[i], opt);
      SimulateRow row;
      row.strategy = request.strategies[i].name;
      row.summary = sim.run();
      row.cost_usd = priced ? std::optional<double>(row.summary.cost_dollars) : std::nullopt;
      row.timeline = sim.timeline();
      update(job, [&](JobStatus& s) { s.rows.push_back(std::move(row)); });
    }
    update(job, [](JobStatus& s) {
      s.progress = 1.0;
      s.state = "done";
    });
  } catch (const Cancelled&) {
    update(job, [](JobStatus& s) { s.state = "cancelled"; });
  } catch (const std::exception& e) {
    update(job, [&](JobStatus& s) {
      s.state = "failed";
      s.error = e.what();
    });
  } catch (...) {
    update(job, [](JobStatus& s) {
      s.state = "failed";
      s.error = "unknown error";
    });
  }
}

JobStatus JobRunner::status(const std::string& id) const {
  std::lock_guard lock(mu_);
  auto it = jobs_.find(id);
  if (it == jobs_.end()) throw NotFound("unknown job '" + id + "'");
  return it->second->status;
}

void JobRunner::cancel(const std::string& id) {
  std::lock_guard lock(mu_);
  auto it = jobs_.find(id);
  if (it == jobs_.end()) throw NotFound("unknown job '" + id + "'");
  it->second->cancel = true;
}

}  // namespace ksim
