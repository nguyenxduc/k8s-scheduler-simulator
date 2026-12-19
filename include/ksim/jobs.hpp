#pragma once

#include "ksim/config.hpp"
#include "ksim/metrics.hpp"
#include "ksim/playground.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ksim {

// Unknown job id. An InputError so generic handlers still work; the HTTP layer maps it to 404.
struct NotFound : InputError {
  using InputError::InputError;
};

struct SimulateRequest {
  std::string trace;  // sample | alibaba | generate
  std::uint32_t generate_pods = 0;  // generate only: 1..100,000
  bool use_playground_nodes = false;  // else the bundled examples/cluster.json
  std::vector<StrategyConfig> strategies;
};

struct SimulateRow {
  std::string strategy;
  Summary summary;
  std::optional<double> cost_usd;  // nullopt when a starting node is unpriced
  std::vector<TimelineRow> timeline;
};

struct JobStatus {
  std::string id;
  std::string state;  // running | done | cancelled | failed
  double progress = 0;
  std::vector<SimulateRow> rows;  // finished strategies so far
  std::vector<std::string> unpriced_nodes;
  std::string error;
};

// Runs one Simulate job at a time on a background thread. All methods are thread-safe;
// status and cancel never wait for the simulation. The destructor cancels and joins.
class JobRunner {
 public:
  static constexpr std::size_t kKeepFinished = 4;

  JobRunner(std::filesystem::path examples_dir, ClusterConfig autoscale_types);
  ~JobRunner();
  JobRunner(const JobRunner&) = delete;
  JobRunner& operator=(const JobRunner&) = delete;

  std::string start(SimulateRequest request, const Playground& playground);  // InputError if a job runs
  JobStatus status(const std::string& id) const;  // NotFound for an unknown id
  void cancel(const std::string& id);             // NotFound for an unknown id

 private:
  struct Job {
    std::atomic<bool> cancel{false};
    JobStatus status;  // guarded by JobRunner::mu_
  };

  void run(std::shared_ptr<Job> job, SimulateRequest request, ClusterConfig cluster);
  void update(const std::shared_ptr<Job>& job, const std::function<void(JobStatus&)>& fn);

  std::filesystem::path examples_dir_;
  ClusterConfig autoscale_types_;
  mutable std::mutex mu_;
  std::map<std::string, std::shared_ptr<Job>> jobs_;
  std::deque<std::string> order_;  // oldest first
  std::uint64_t next_id_ = 1;
  std::thread worker_;
};

}  // namespace ksim
