#pragma once

// Test double for `kubectl proxy`: a cpp-httplib server on 127.0.0.1 and an ephemeral port that
// answers list and watch requests for nodes and pods from a script, and logs every request.

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ksim::test {

class FakeKubeApi {
 public:
  struct Request {
    std::string method;
    std::string target;  // path and query, as sent
  };

  FakeKubeApi() {
    svr_.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response&) {
      std::lock_guard lock(mu_);
      log_.push_back({req.method, req.target});
      return httplib::Server::HandlerResponse::Unhandled;
    });
    svr_.Get("/api/v1/nodes", [this](const httplib::Request& req, httplib::Response& res) { serve("nodes", req, res); });
    svr_.Get("/api/v1/pods", [this](const httplib::Request& req, httplib::Response& res) { serve("pods", req, res); });
    port_ = svr_.bind_to_any_port("127.0.0.1");
    thread_ = std::thread([this] { svr_.listen_after_bind(); });
    svr_.wait_until_ready();
  }

  ~FakeKubeApi() {
    {
      std::lock_guard lock(mu_);
      closing_ = true;
    }
    cv_.notify_all();
    svr_.stop();
    thread_.join();
  }

  FakeKubeApi(const FakeKubeApi&) = delete;
  FakeKubeApi& operator=(const FakeKubeApi&) = delete;

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

  // kind is "nodes" or "pods". Every later list request returns these items at version rv.
  void set_list(const std::string& kind, std::vector<nlohmann::json> items, std::string rv) {
    std::lock_guard lock(mu_);
    lists_[kind] = {std::move(items), std::move(rv)};
  }

  // Raw bytes for the watch stream of `kind`; each call is written as one HTTP chunk. Bytes
  // pushed while no watch is open wait for the next one.
  void push(const std::string& kind, std::string bytes) {
    {
      std::lock_guard lock(mu_);
      queue_[kind].push_back(std::move(bytes));
    }
    cv_.notify_all();
  }

  void push_event(const std::string& kind, const std::string& type, const nlohmann::json& object) {
    push(kind, nlohmann::json{{"type", type}, {"object", object}}.dump() + "\n");
  }

  // The next watch request of `kind` is answered with HTTP 410 Gone.
  void gone_next_watch(const std::string& kind) {
    std::lock_guard lock(mu_);
    gone_next_[kind] = true;
  }

  // Ends every watch stream of `kind` open now; later ones are not affected.
  void drop_watch(const std::string& kind) {
    {
      std::lock_guard lock(mu_);
      dropped_upto_[kind] = streams_[kind];
    }
    cv_.notify_all();
  }

  std::vector<Request> log() const {
    std::lock_guard lock(mu_);
    return log_;
  }

  // Requests whose target starts with `prefix` and (if given) contains `part`.
  std::size_t count(const std::string& prefix, const std::string& part = "") const {
    std::lock_guard lock(mu_);
    std::size_t n = 0;
    for (const Request& r : log_) {
      if (r.target.rfind(prefix, 0) == 0 && r.target.find(part) != std::string::npos) ++n;
    }
    return n;
  }
  std::size_t watches(const std::string& kind) const { return count("/api/v1/" + kind + "?", "watch=true"); }
  std::size_t lists(const std::string& kind) const {
    return count("/api/v1/" + kind) - watches(kind);
  }
  std::string last_watch(const std::string& kind) const {
    std::lock_guard lock(mu_);
    for (auto it = log_.rbegin(); it != log_.rend(); ++it) {
      if (it->target.rfind("/api/v1/" + kind + "?", 0) == 0 && it->target.find("watch=true") != std::string::npos)
        return it->target;
    }
    return "";
  }

 private:
  struct List {
    std::vector<nlohmann::json> items;
    std::string rv;
  };

  void serve(const std::string& kind, const httplib::Request& req, httplib::Response& res) {
    std::unique_lock lock(mu_);
    if (req.get_param_value("watch") != "true") {
      const List& l = lists_[kind];
      const nlohmann::json body = {{"kind", kind == "nodes" ? "NodeList" : "PodList"},
                                   {"metadata", {{"resourceVersion", l.rv}}},
                                   {"items", l.items}};
      res.set_content(body.dump(), "application/json");
      return;
    }
    if (gone_next_[kind]) {
      gone_next_[kind] = false;
      res.status = 410;
      res.set_content(R"({"kind":"Status","status":"Failure","reason":"Expired","code":410})", "application/json");
      return;
    }
    const std::uint64_t gen = ++streams_[kind];
    lock.unlock();
    res.set_chunked_content_provider("application/json", [this, kind, gen](std::size_t, httplib::DataSink& sink) {
      std::unique_lock l(mu_);
      cv_.wait_for(l, std::chrono::milliseconds(20),
                   [&] { return closing_ || dropped_upto_[kind] >= gen || !queue_[kind].empty(); });
      if (closing_ || dropped_upto_[kind] >= gen) {
        l.unlock();
        sink.done();
        return true;
      }
      auto& q = queue_[kind];
      while (!q.empty()) {
        const std::string chunk = std::move(q.front());
        q.pop_front();
        l.unlock();
        if (!sink.write(chunk.data(), chunk.size())) return false;
        l.lock();
      }
      return sink.is_writable();
    });
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool closing_ = false;
  std::map<std::string, List> lists_;
  std::map<std::string, std::deque<std::string>> queue_;
  std::map<std::string, bool> gone_next_;
  std::map<std::string, std::uint64_t> streams_;       // watch streams opened, per kind
  std::map<std::string, std::uint64_t> dropped_upto_;  // streams with gen <= this are ended
  std::vector<Request> log_;
  httplib::Server svr_;
  int port_ = 0;
  std::thread thread_;
};

}  // namespace ksim::test
