#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace httplib {
class Server;
}

namespace ksim {

// One JSON object per line: {"ts":...,"level":...,"msg":...} plus the caller's fields. Any thread.
class JsonLog {
 public:
  explicit JsonLog(std::ostream& out) : out_(out) {}
  void info(std::string_view msg, nlohmann::ordered_json fields = {}) { write("info", msg, std::move(fields)); }
  void warn(std::string_view msg, nlohmann::ordered_json fields = {}) { write("warn", msg, std::move(fields)); }

 private:
  void write(const char* level, std::string_view msg, nlohmann::ordered_json fields);
  std::mutex mu_;
  std::ostream& out_;
};

// A Prometheus histogram of durations. observe() is lock-free, so it can sit on the decision path.
class DurationHistogram {
 public:
  explicit DurationHistogram(std::vector<double> upper_bounds_seconds);  // ascending; +Inf is implied
  void observe(std::chrono::nanoseconds d);
  void write(std::ostream& out, std::string_view name) const;  // the _bucket, _sum and _count lines

 private:
  std::vector<double> bounds_;
  std::vector<std::atomic<std::uint64_t>> buckets_;  // not cumulative; the last one is +Inf
  std::atomic<std::int64_t> sum_ns_{0};
};

// Serves GET /metrics (Prometheus text from `text`) and GET /healthz until destroyed.
class MetricsServer {
 public:
  // port 0 picks a free one. InputError when it cannot listen there.
  MetricsServer(const std::string& host, int port, std::function<std::string()> text);
  ~MetricsServer();
  MetricsServer(const MetricsServer&) = delete;
  MetricsServer& operator=(const MetricsServer&) = delete;
  int bound_port() const { return port_; }

 private:
  std::unique_ptr<httplib::Server> http_;
  int port_ = 0;
  std::thread thread_;
};

}  // namespace ksim
