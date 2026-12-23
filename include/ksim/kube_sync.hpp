#pragma once

#include "ksim/kube_sink.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace httplib {
class Client;
}

namespace ksim {

struct SyncStatus {
  std::string state;                  // disconnected | listing | watching | reconnecting
  std::int64_t last_event_wall_ms = 0;  // ms since the Unix epoch; 0 before the first event
  std::string node_rv, pod_rv;        // last resourceVersion seen per kind
  std::uint32_t reconnects = 0;       // restarts after a failed list or a dropped watch
  std::size_t nodes = 0, pods = 0;    // live objects known per kind
  std::vector<std::string> ignored;   // skipped objects and unsupported rules, last 100 distinct
  std::string last_error;             // why each kind's last list or watch failed; "" once it succeeds again
};

// Splits a byte stream into complete lines; keeps the partial tail. A line longer than
// max_line sets overflowed() and stops the buffer, so a stream without newlines cannot
// exhaust memory.
class LineBuffer {
 public:
  static constexpr std::size_t kMaxLine = std::size_t{16} << 20;  // far above any watch event
  explicit LineBuffer(std::size_t max_line = kMaxLine) : max_line_(max_line) {}
  std::vector<std::string> feed(std::string_view bytes);
  bool overflowed() const { return overflowed_; }

 private:
  std::size_t max_line_;
  bool overflowed_ = false;
  std::string tail_;
};

struct ProxyAddress {
  std::string host;
  int port = 0;
};
// "http://host:port" (a trailing '/' is allowed); anything else throws InputError. Plain HTTP
// only: `kubectl proxy` does TLS and authentication, ksim holds no credentials.
ProxyAddress parse_proxy_url(const std::string& url);

// Follows a real cluster through `kubectl proxy` (plain HTTP): list-then-watch, one thread for
// nodes and one for pods, feeding a KubeSink. Sends GET only and never
// touches credentials. A KubeSync runs once: start() after stop() does nothing.
class KubeSync {
 public:
  // proxy_url: see parse_proxy_url().
  // A request that receives nothing for idle_timeout fails (a frozen proxy); watches ask the
  // server to end them after 50 s, so a quiet but healthy watch ends cleanly before that.
  KubeSync(KubeSink& sink, std::string proxy_url, std::chrono::milliseconds initial_backoff = std::chrono::seconds(1),
           std::chrono::milliseconds idle_timeout = std::chrono::seconds(60));
  ~KubeSync();  // stops and joins
  KubeSync(const KubeSync&) = delete;
  KubeSync& operator=(const KubeSync&) = delete;

  void start();  // two threads: nodes, pods
  void stop();   // returns once both threads have exited; drops all live objects. Idempotent.
  SyncStatus status() const;

 private:
  enum Kind { kNodes = 0, kPods = 1 };
  enum class WatchEnd { Gone, Dropped, Closed };  // Closed: the server ended the stream cleanly

  void run(Kind k);
  bool list(Kind k, std::string& rv);  // all pages, then one replace; false (and error_[k]) on failure
  WatchEnd watch(Kind k, std::string& rv);
  bool apply_line(Kind k, const std::string& line, std::string& rv, WatchEnd& end);  // false: end the stream
  void set_state(Kind k, const char* state);
  void set_error(Kind k, std::string why);
  void ignore(std::string what);
  void sleep_backoff(std::chrono::milliseconds d);  // wakes early on stop()

  KubeSink& sink_;
  std::string host_;
  int port_ = 0;
  std::chrono::milliseconds initial_backoff_;
  std::array<std::unique_ptr<httplib::Client>, 2> clients_;
  std::array<std::thread, 2> threads_;
  // Each index is touched only by its own thread.
  std::array<std::chrono::milliseconds, 2> backoff_;
  std::array<std::unordered_set<std::string>, 2> known_;  // live uids per kind

  std::mutex control_mu_;  // serializes start() and stop()
  mutable std::mutex mu_;  // guards everything below; never held across network I/O
  std::condition_variable cv_;
  bool started_ = false;
  std::atomic<bool> stopping_{false};  // also read without mu_ by the stream callbacks
  int exited_ = 0;                     // threads that have left run()
  bool nodes_listed_ = false;          // the first node list is applied; the pod thread waits for it
  std::array<const char*, 2> state_{"disconnected", "disconnected"};
  std::array<std::string, 2> rv_;
  std::array<std::size_t, 2> count_{0, 0};
  std::int64_t last_event_wall_ms_ = 0;
  std::uint32_t reconnects_ = 0;
  std::deque<std::string> ignored_;
  std::array<std::string, 2> error_;  // per kind, cleared by its next success; kept apart from ignored_
};

}  // namespace ksim
