#pragma once

// Test double for `kubectl proxy`: a cpp-httplib server on 127.0.0.1 and an ephemeral port that
// answers list and watch requests for nodes and pods from a script, accepts bindings, and logs
// every request.

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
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
    svr_.Post(R"(/api/v1/namespaces/([^/]+)/pods/([^/]+)/binding)",
              [this](const httplib::Request& req, httplib::Response& res) { bind(req, res); });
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

  // List requests for page `page` (0-based, counted in the client's `limit`) of `kind` are
  // answered with HTTP `status`, `times` times. times = 0 heals.
  void fail_list_page(const std::string& kind, std::size_t page, int status, std::size_t times = SIZE_MAX) {
    std::lock_guard lock(mu_);
    fail_[kind] = {page, status, times};
  }

  struct Binding {
    std::string ns, pod;  // from the path
    nlohmann::json body;
  };
  // Every binding request received, refused ones included.
  std::vector<Binding> bindings() const {
    std::lock_guard lock(mu_);
    return bindings_;
  }
  // The next `times` bindings are refused with this HTTP status.
  void fail_bindings(int status, std::size_t times) {
    std::lock_guard lock(mu_);
    bind_status_ = status;
    bind_failures_ = times;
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

  // Cuts every watch stream of `kind` open now mid-body, as a lost connection does; later ones
  // are not affected.
  void drop_watch(const std::string& kind) {
    {
      std::lock_guard lock(mu_);
      dropped_upto_[kind] = streams_[kind];
    }
    cv_.notify_all();
  }

  // Ends every watch stream of `kind` open now cleanly, as a server-side watch timeout does.
  void end_watch(const std::string& kind) {
    {
      std::lock_guard lock(mu_);
      ended_upto_[kind] = streams_[kind];
    }
    cv_.notify_all();
  }

  // From now on every watch stream of `kind` ends cleanly as soon as it opens.
  void end_watches_at_once(const std::string& kind) {
    {
      std::lock_guard lock(mu_);
      ended_upto_[kind] = UINT64_MAX;
    }
    cv_.notify_all();
  }

  // Watch streams of `kind` that reached the handler. The request log counts a watch earlier,
  // before the handler has opened its stream.
  std::uint64_t streams(const std::string& kind) const {
    std::lock_guard lock(mu_);
    const auto it = streams_.find(kind);
    return it == streams_.end() ? 0 : it->second;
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
  struct Failure {
    std::size_t page = 0;
    int status = 0;
    std::size_t times = 0;
  };

  // As the API server: refuses, or sets nodeName on the listed pod and tells the watch.
  void bind(const httplib::Request& req, httplib::Response& res) {
    const std::string ns = req.matches[1], name = req.matches[2];
    const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, false);
    nlohmann::json confirmed;
    {
      std::lock_guard lock(mu_);
      bindings_.push_back({ns, name, body});
      if (bind_failures_ > 0) {
        --bind_failures_;
        res.status = bind_status_;
        res.set_content(R"({"kind":"Status","status":"Failure","message":"refused by the test"})", "application/json");
        return;
      }
      for (nlohmann::json& pod : lists_["pods"].items) {
        if (pod["metadata"]["namespace"] != ns || pod["metadata"]["name"] != name) continue;
        pod["spec"]["nodeName"] = body["target"]["name"];
        confirmed = pod;
      }
    }
    if (!confirmed.is_null()) push_event("pods", "MODIFIED", confirmed);
    res.status = 201;
    res.set_content(R"({"kind":"Status","status":"Success"})", "application/json");
  }

  void serve(const std::string& kind, const httplib::Request& req, httplib::Response& res) {
    std::unique_lock lock(mu_);
    if (req.get_param_value("watch") != "true") {
      // Paged when `limit` is given; the continue token is the offset of the next item.
      const List& l = lists_[kind];
      const std::size_t limit = req.has_param("limit") ? std::stoul(req.get_param_value("limit")) : l.items.size();
      const std::size_t from = req.has_param("continue") ? std::stoul(req.get_param_value("continue")) : 0;
      if (Failure& f = fail_[kind]; f.times > 0 && limit > 0 && from / limit == f.page) {
        --f.times;
        res.status = f.status;
        res.set_content(nlohmann::json{{"kind", "Status"}, {"code", f.status}}.dump(), "application/json");
        return;
      }
      const std::size_t to = std::min(l.items.size(), from + std::max<std::size_t>(limit, 1));
      nlohmann::json body = {{"kind", kind == "nodes" ? "NodeList" : "PodList"},
                             {"metadata", {{"resourceVersion", l.rv}}},
                             {"items", nlohmann::json::array()}};
      for (std::size_t i = from; i < to; ++i) body["items"].push_back(l.items[i]);
      if (to < l.items.size()) body["metadata"]["continue"] = std::to_string(to);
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
      cv_.wait_for(l, std::chrono::milliseconds(20), [&] {
        return closing_ || dropped_upto_[kind] >= gen || ended_upto_[kind] >= gen || !queue_[kind].empty();
      });
      if (dropped_upto_[kind] >= gen) return false;  // closes the connection without the last chunk
      if (closing_ || ended_upto_[kind] >= gen) {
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
  std::map<std::string, Failure> fail_;
  std::map<std::string, bool> gone_next_;
  std::map<std::string, std::uint64_t> streams_;       // watch streams opened, per kind
  std::map<std::string, std::uint64_t> dropped_upto_;  // streams with gen <= this are cut
  std::map<std::string, std::uint64_t> ended_upto_;    // streams with gen <= this are ended cleanly
  std::vector<Request> log_;
  std::vector<Binding> bindings_;
  int bind_status_ = 0;
  std::size_t bind_failures_ = 0;
  httplib::Server svr_;
  int port_ = 0;
  std::thread thread_;
};

}  // namespace ksim::test
