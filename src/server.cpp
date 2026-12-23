#include "ksim/server.hpp"

#include "ksim/metrics.hpp"

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdint>
#include <exception>
#include <memory>
#include <regex>
#include <string_view>
#include <utility>

namespace ksim {
namespace {

using json = nlohmann::json;
using httplib::Request;
using httplib::Response;

[[noreturn]] void fail(const std::string& message) { throw InputError(message); }

// ---- responses ----

void reply(Response& res, const json& j) {
  // replace: a name with invalid UTF-8 (from a URL path) must not make dump() throw.
  res.set_content(j.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}

void ok(Response& res) { reply(res, {{"ok", true}}); }

// ---- request input: every shape and range is checked; bad input is an InputError ----

constexpr int kMaxDepth = 64;

// nlohmann parses iteratively but copies, dumps and destroys recursively: a deeply nested body
// would overflow the stack. Count bracket depth outside strings before anything parses it.
void check_depth(std::string_view body) {
  int depth = 0;
  bool in_string = false;
  for (std::size_t i = 0; i < body.size(); ++i) {
    const char c = body[i];
    if (in_string) {
      if (c == '\\') {
        ++i;  // skip the escaped character
      } else if (c == '"') {
        in_string = false;
      }
    } else if (c == '"') {
      in_string = true;
    } else if (c == '[' || c == '{') {
      if (++depth > kMaxDepth) fail("request body is nested deeper than " + std::to_string(kMaxDepth) + " levels");
    } else if (c == ']' || c == '}') {
      --depth;
    }
  }
}

json body_json(const Request& req) {
  check_depth(req.body);
  json j = json::parse(req.body, nullptr, false);
  if (j.is_discarded()) fail("request body is not valid JSON");
  return j;
}

json body_object(const Request& req) {
  json j = body_json(req);
  if (!j.is_object()) fail("request body must be a JSON object");
  return j;
}

const json* field(const json& obj, const char* key) {
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &*it;
}

const json& required(const json& obj, const char* key, const std::string& where) {
  if (!obj.is_object()) fail(where + " must be an object");
  if (const json* f = field(obj, key)) return *f;
  fail(where + ": missing field '" + key + "'");
}

std::int64_t as_int(const json& j, const std::string& what, std::int64_t lo, std::int64_t hi) {
  if (!j.is_number_integer()) fail(what + " must be an integer");
  if (j.is_number_unsigned() && j.get<std::uint64_t>() > static_cast<std::uint64_t>(hi)) fail(what + " is out of range");
  const auto v = j.get<std::int64_t>();
  if (v < lo || v > hi) fail(what + " is out of range");
  return v;
}

std::string as_string(const json& j, const std::string& what) {
  if (!j.is_string()) fail(what + " must be a string");
  return j.get<std::string>();
}

bool as_bool(const json& j, const std::string& what) {
  if (!j.is_boolean()) fail(what + " must be true or false");
  return j.get<bool>();
}

Labels as_labels(const json& j, const std::string& what) {
  if (!j.is_object()) fail(what + " must be an object of strings");
  Labels out;
  for (const auto& [k, v] : j.items()) out[k] = as_string(v, what + "." + k);
  return out;
}

std::vector<KeyValue> as_kv_list(const json& j, const std::string& what) {
  if (!j.is_array()) fail(what + " must be an array of {\"key\", \"value\"}");
  std::vector<KeyValue> out;
  for (const json& e : j) {
    out.push_back({as_string(required(e, "key", what), what + ".key"), as_string(required(e, "value", what), what + ".value")});
  }
  return out;
}

std::optional<std::int64_t> as_price(const json& j) {
  if (j.is_null()) return std::nullopt;
  return as_int(j, "hourly_cost_cents", 0, kMaxResource);
}

template <class Int>
Int parse_uint(const std::string& text, const std::string& what) {
  Int v{};
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  // from_chars on an unsigned type takes digits only: no sign, no space, no exponent.
  if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) {
    fail(what + " must be a non-negative integer, got '" + text + "'");
  }
  return v;
}

PodId pod_id(const Request& req) { return parse_uint<PodId>(req.matches[1].str(), "pod id"); }

NodeSpec node_spec(const json& b) {
  NodeSpec spec;
  spec.name = as_string(required(b, "name", "node"), "name");
  spec.allocatable = {as_int(required(b, "cpu_m", "node"), "cpu_m", 0, kMaxResource),
                      as_int(required(b, "mem_mib", "node"), "mem_mib", 0, kMaxResource)};
  if (const json* f = field(b, "gpu")) spec.allocatable.gpu = as_int(*f, "gpu", 0, kMaxResource);
  if (const json* f = field(b, "labels")) spec.labels = as_labels(*f, "labels");
  if (const json* f = field(b, "taints")) spec.taints = as_kv_list(*f, "taints");
  return spec;
}

Pod pod_spec(const json& b) {
  Pod pod;
  pod.requests = {as_int(required(b, "cpu_m", "pod"), "cpu_m", 0, kMaxResource),
                  as_int(required(b, "mem_mib", "pod"), "mem_mib", 0, kMaxResource)};
  if (const json* f = field(b, "gpu")) pod.requests.gpu = as_int(*f, "gpu", 0, kMaxResource);
  if (const json* f = field(b, "priority")) pod.priority = static_cast<std::int32_t>(as_int(*f, "priority", INT32_MIN, INT32_MAX));
  if (const json* f = field(b, "labels")) pod.labels = as_labels(*f, "labels");
  if (const json* f = field(b, "node_selector")) pod.node_selector = as_labels(*f, "node_selector");
  if (const json* f = field(b, "node_affinity")) pod.node_affinity = parse_node_affinity(as_string(*f, "node_affinity"), "");
  if (const json* f = field(b, "tolerations")) pod.tolerations = as_kv_list(*f, "tolerations");
  if (const json* f = field(b, "anti_affinity"); f && !f->is_null()) {
    pod.anti_affinity = AntiAffinity{as_string(required(*f, "topology", "anti_affinity"), "anti_affinity.topology"),
                                     {as_string(required(*f, "key", "anti_affinity"), "anti_affinity.key"),
                                      as_string(required(*f, "value", "anti_affinity"), "anti_affinity.value")}};
  }
  return pod;
}

// ---- JSON out ----

json opt(const std::optional<std::string>& v) { return v ? json(*v) : json(nullptr); }
json opt(const std::optional<std::int64_t>& v) { return v ? json(*v) : json(nullptr); }

json sync_json(const SyncStatus& s) {
  return {{"state", s.state},           {"last_event_wall_ms", s.last_event_wall_ms},
          {"node_rv", s.node_rv},       {"pod_rv", s.pod_rv},
          {"reconnects", s.reconnects}, {"nodes", s.nodes},
          {"pods", s.pods},             {"ignored", s.ignored},
          {"last_error", s.last_error}};
}

json agreement_json(const Agreement& a) { return {{"decided", a.decided}, {"exact", a.exact}, {"tie", a.tie}}; }

json predictions_json(const std::vector<Prediction>& ps) {
  json out = json::array();
  for (const Prediction& p : ps) {
    out.push_back({{"pod_uid", p.pod_uid},
                   {"pod_name", p.pod_name},
                   {"predicted_node", p.predicted_node.empty() ? json(nullptr) : json(p.predicted_node)},
                   {"predicted_score", p.predicted_score},
                   {"real_node", opt(p.real_node)},
                   {"real_node_score", opt(p.real_node_score)}});
  }
  return out;
}

// Node and pod names by id, so explanations can show names. An id that is gone by now (a node
// removed since an old attempt) maps to null.
struct Names {
  const Playground& pg;
  json node(NodeId id) const { return opt(pg.node_name(id)); }
  json pod(PodId id) const { return opt(pg.pod_name(id)); }
};

json explanation_json(const Explanation& ex, const Names& names) {
  json nodes = json::array();
  for (const NodeExplanation& n : ex.nodes) {
    json filters = json::array();
    for (const FilterResult& f : n.filters) filters.push_back({{"plugin", f.plugin}, {"passed", f.passed}, {"reason", f.reason}});
    json scores = json::array();
    for (const ScoreResult& s : n.scores) {
      scores.push_back({{"plugin", s.plugin}, {"raw", s.raw}, {"weight", s.weight}, {"weighted", s.weighted}});
    }
    nodes.push_back({{"node", n.node},
                     {"name", names.node(n.node)},
                     {"filters", std::move(filters)},
                     {"feasible", n.feasible},
                     {"scored", n.scored},
                     {"sampled_out", n.sampled_out},
                     {"scores", std::move(scores)},
                     {"total", n.total},
                     {"placement_note", n.placement_note}});
  }
  json preemption = nullptr;
  if (ex.preemption) {
    json victims = json::array();
    for (PodId v : ex.preemption->victims) victims.push_back({{"id", v}, {"name", names.pod(v)}});
    preemption = {{"node", ex.preemption->node},
                  {"node_name", names.node(ex.preemption->node)},
                  {"victims", std::move(victims)},
                  {"cost", ex.preemption->cost}};
  }
  return {{"strategy", ex.strategy},
          {"chosen", ex.chosen ? json(*ex.chosen) : json(nullptr)},
          {"chosen_name", ex.chosen ? names.node(*ex.chosen) : json(nullptr)},
          {"preemption", std::move(preemption)},
          {"failure", ex.failure},
          {"nodes", std::move(nodes)}};
}

json job_json(const JobStatus& s) {
  json rows = json::array();
  for (const SimulateRow& r : s.rows) {
    json summary = json::parse(summary_to_json(r.summary));  // the CLI's summary.json fields
    if (!r.cost_usd) summary["cost_dollars"] = nullptr;      // unpriced nodes: no meaningful cost
    json timeline = json::array();
    for (const TimelineRow& t : r.timeline) {
      timeline.push_back({{"time_ms", t.time_ms},
                          {"alive_nodes", t.alive_nodes},
                          {"cpu_util", t.cpu_util},
                          {"mem_util", t.mem_util},
                          {"pending_pods", t.pending_pods},
                          {"running_pods", t.running_pods}});
    }
    rows.push_back({{"strategy", r.strategy},
                    {"summary", std::move(summary)},
                    {"cost_usd", r.cost_usd ? json(*r.cost_usd) : json(nullptr)},
                    {"timeline", std::move(timeline)}});
  }
  return {{"id", s.id},       {"state", s.state},       {"progress", s.progress}, {"rows", std::move(rows)},
          {"unpriced_nodes", s.unpriced_nodes}, {"error", s.error}};
}

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trim(std::string s) {
  const auto b = s.find_first_not_of(" \t");
  if (b == std::string::npos) return "";
  return s.substr(b, s.find_last_not_of(" \t") - b + 1);
}

bool safe_name(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  }
  return true;
}

}  // namespace

Server::Server(ServeOptions options)
    : opt_(std::move(options)),
      examples_dir_(opt_.cluster.parent_path()),
      pg_(load_cluster_config(opt_.cluster), load_strategy_config(opt_.strategy)),
      jobs_(examples_dir_, load_cluster_config(opt_.cluster)),
      http_(std::make_unique<httplib::Server>()) {
  if (!http_->set_mount_point("/", opt_.web_dir.string())) fail(opt_.web_dir.string() + ":0: web directory not found");
  http_->set_payload_max_length(kMaxBody);
  // Each connection holds a worker until it sends a whole request or times out. A large
  // ceiling (threads start on demand and exit when idle) keeps a few hundred stalled
  // connections from starving the API. shortcut: thread per connection, so thousands of
  // stalled sockets still would; move to an event loop if that ever matters on localhost.
  http_->new_task_queue = [] { return new httplib::ThreadPool(CPPHTTPLIB_THREAD_POOL_COUNT, 1024); };
  // httplib's default SO_REUSEPORT lets a second server bind the same port and take half the
  // requests. Allow only a quick restart (TIME_WAIT) on POSIX.
  http_->set_socket_options([]([[maybe_unused]] socket_t sock) {
#ifndef _WIN32
    httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    // Windows: none; its default refuses a second listener, and unlike SO_EXCLUSIVEADDRUSE allows a rebind while old connections linger.
  });
  routes();
  port_ = opt_.port == 0 ? http_->bind_to_any_port(opt_.host) : (http_->bind_to_port(opt_.host, opt_.port) ? opt_.port : -1);
  if (port_ < 0) fail("cannot listen on " + opt_.host + ":" + std::to_string(opt_.port));
  // Host values a browser sends for this server; Origin is "http://" + one of them.
  const std::string bound = opt_.host.find(':') == std::string::npos ? opt_.host : "[" + opt_.host + "]";
  for (const std::string& name : {std::string("localhost"), std::string("127.0.0.1"), std::string("[::1]"), lower(bound)}) {
    allowed_hosts_.push_back(name + ":" + std::to_string(port_));
    if (port_ == 80) allowed_hosts_.push_back(name);  // the default port is left out
  }
  try {
    if (opt_.kube_proxy) start_sync(*opt_.kube_proxy);
  } catch (...) {
    http_->stop();  // release the bound socket: no destructor runs for a throwing constructor
    throw;
  }
}

Server::~Server() { stop(); }

void Server::run() { http_->listen_after_bind(); }

void Server::stop() {
  http_->stop();
  std::unique_ptr<KubeSync> sync;
  std::string job;
  {
    std::lock_guard lock(mu_);
    sync = std::move(sync_);
    job = last_job_;
  }
  if (sync) sync->stop();
  try {
    if (!job.empty()) jobs_.cancel(job);  // a finished job ignores it
  } catch (const NotFound&) {
    // already dropped from the runner's history: nothing to cancel
  }
}

void Server::start_sync(const std::string& proxy_url) {
  std::lock_guard lock(mu_);
  if (sync_) fail("sync is already running; stop it first");
  auto sync = std::make_unique<KubeSync>(pg_, proxy_url);  // InputError on a bad URL
  sync->start();
  sync_ = std::move(sync);
}

void Server::routes() {
  httplib::Server& h = *http_;
  // Every API route and its method, so a known path asked with another method gets 405.
  auto table = std::make_shared<std::vector<std::pair<std::regex, std::string>>>();
  auto route = [table](const char* method, const std::string& pattern) {
    table->emplace_back(std::regex(pattern), method);
    return pattern;
  };

  // Errors are JSON: whatever set a status >= 400 without a body (no route, 413, 403) gets one.
  h.set_error_handler([table](const Request& req, Response& res) {
    if (!res.body.empty()) return;
    if (res.status == httplib::StatusCode::NotFound_404) {
      std::string allow;
      try {  // httplib does not catch exceptions thrown by the error handler
        for (const auto& [re, method] : *table) {
          if (std::regex_match(req.path, re)) allow += (allow.empty() ? "" : ", ") + method;
        }
      } catch (...) {
        allow.clear();
      }
      if (!allow.empty()) {
        res.status = httplib::StatusCode::MethodNotAllowed_405;
        res.set_header("Allow", allow);
      }
    }
    reply(res, {{"error", res.status == httplib::StatusCode::PayloadTooLarge_413 ? std::string("request body is larger than 50 MB")
                                                                                 : std::string(httplib::status_message(res.status))}});
  });
  // DNS rebinding: a page on another name that resolves here sends its own name as Host.
  // CSRF: a cross-site page cannot send Content-Type: application/json without a CORS preflight,
  // which this server never answers; Origin, when sent, must be this server.
  h.set_pre_routing_handler([this](const Request& req, Response& res) {
    auto allowed = [this](const std::string& host) {
      return std::find(allowed_hosts_.begin(), allowed_hosts_.end(), lower(host)) != allowed_hosts_.end();
    };
    std::string why;
    if (!allowed(req.get_header_value("Host"))) {
      why = "Host '" + req.get_header_value("Host") + "' is not allowed; use http://127.0.0.1:" + std::to_string(port_) + "/";
    } else if (req.method != "GET" && req.method != "HEAD") {
      const std::string type = req.get_header_value("Content-Type");
      const std::string origin = req.get_header_value("Origin");
      if (trim(lower(type.substr(0, type.find(';')))) != "application/json") {
        why = "write requests need Content-Type: application/json";
      } else if (req.has_header("Origin") && !(lower(origin).rfind("http://", 0) == 0 && allowed(origin.substr(7)))) {
        why = "Origin '" + origin + "' is not allowed";
      }
    }
    if (why.empty()) return httplib::Server::HandlerResponse::Unhandled;
    res.status = httplib::StatusCode::Forbidden_403;
    reply(res, {{"error", why}});
    return httplib::Server::HandlerResponse::Handled;
  });
  // An oversized body announced with "Expect: 100-continue" (curl, cpp-httplib) is refused before
  // it is sent, so the client reads the 413 instead of a reset connection.
  h.set_expect_100_continue_handler([](const Request& req, Response&) {
    return req.get_header_value_u64("Content-Length") > kMaxBody ? httplib::StatusCode::PayloadTooLarge_413
                                                                  : httplib::StatusCode::Continue_100;
  });
  h.set_exception_handler([](const Request&, Response& res, std::exception_ptr ep) {
    int status = 500;
    std::string message = "unknown error";
    try {
      std::rethrow_exception(ep);
    } catch (const NotFound& e) {  // before InputError: it is one
      status = 404;
      message = e.what();
    } catch (const InputError& e) {
      status = 400;
      message = e.what();
    } catch (const json::exception& e) {  // a shape the checks above missed is still bad input
      status = 400;
      message = e.what();
      if (const auto at = message.find("] "); at != std::string::npos) message.erase(0, at + 2);  // "[json.exception...] "
    } catch (const std::exception& e) {
      message = e.what();
    } catch (...) {
    }
    res.status = status;
    reply(res, {{"error", message}});
  });

  h.Get(route("GET", "/api/state"), [this](const Request& req, Response& res) {
    std::optional<std::uint64_t> since;
    if (req.has_param("since")) since = parse_uint<std::uint64_t>(req.get_param_value("since"), "since");
    json sync = {{"state", "disconnected"}};
    bool syncing = false;
    {
      std::lock_guard lock(mu_);
      if (sync_) {
        sync = sync_json(sync_->status());
        syncing = true;
      }
    }
    if (since && *since == pg_.version()) {
      // Never 304 while a sync runs: its status changes without a playground version bump.
      if (!syncing) {
        res.status = 304;
        return;
      }
      reply(res, {{"unchanged", true}, {"version", *since}, {"sync", std::move(sync)}, {"agreement", agreement_json(pg_.agreement())}});
      return;
    }
    json st = pg_.state_json();
    st["sync"] = std::move(sync);
    st["agreement"] = agreement_json(pg_.agreement());
    st["disagreements"] = predictions_json(pg_.disagreements());
    reply(res, st);
  });

  h.Post(route("POST", "/api/nodes"), [this](const Request& req, Response& res) {
    const json b = body_object(req);
    NodeId id = 0;
    if (const json* type = field(b, "type")) {
      id = pg_.add_local_node_of_type(as_string(*type, "type"));
    } else {
      std::optional<std::int64_t> price;
      if (const json* f = field(b, "hourly_cost_cents")) price = as_price(*f);
      id = pg_.add_local_node(node_spec(b), price);
    }
    reply(res, {{"id", id}});
  });
  h.Delete(route("DELETE", R"(/api/nodes/(.+))"), [this](const Request& req, Response& res) {
    pg_.remove_local_node(req.matches[1].str());
    ok(res);
  });
  h.Put(route("PUT", R"(/api/nodes/(.+)/price)"), [this](const Request& req, Response& res) {
    const json b = body_object(req);
    pg_.set_node_price(req.matches[1].str(), as_price(required(b, "hourly_cost_cents", "body")));
    ok(res);
  });

  h.Post(route("POST", "/api/pods"), [this](const Request& req, Response& res) {
    const json b = body_object(req);
    std::string name = as_string(required(b, "name", "pod"), "name");
    reply(res, {{"id", pg_.add_local_pod(pod_spec(b), std::move(name))}});
  });
  h.Delete(route("DELETE", R"(/api/pods/([^/]+))"), [this](const Request& req, Response& res) {
    pg_.remove_local_pod(pod_id(req));
    ok(res);
  });
  h.Post(route("POST", R"(/api/pods/([^/]+)/schedule)"), [this](const Request& req, Response& res) {
    const Explanation ex = pg_.schedule(pod_id(req));
    reply(res, explanation_json(ex, Names{pg_}));
  });
  h.Post(route("POST", R"(/api/pods/([^/]+)/explain)"), [this](const Request& req, Response& res) {
    const Explanation ex = pg_.explain(pod_id(req));
    reply(res, explanation_json(ex, Names{pg_}));
  });
  h.Get(route("GET", R"(/api/pods/([^/]+)/history)"), [this](const Request& req, Response& res) {
    const std::vector<Attempt> attempts = pg_.history(pod_id(req));
    const Names names{pg_};
    json out = json::array();
    for (const Attempt& a : attempts) {
      out.push_back({{"wall_ms", a.wall_ms}, {"strategy", a.strategy}, {"explanation", explanation_json(a.explanation, names)}});
    }
    reply(res, out);
  });

  h.Put(route("PUT", "/api/strategy"), [this](const Request& req, Response& res) {
    check_depth(req.body);
    pg_.set_strategy(parse_strategy_config(req.body, "strategy"));
    ok(res);
  });
  h.Post(route("POST", "/api/reset"), [this](const Request&, Response& res) {
    pg_.reset_local();
    ok(res);
  });
  h.Get(route("GET", "/api/snapshot"), [this](const Request&, Response& res) { reply(res, pg_.export_snapshot()); });
  h.Post(route("POST", "/api/snapshot"), [this](const Request& req, Response& res) {
    pg_.import_snapshot(body_json(req));
    ok(res);
  });
  h.Post(route("POST", "/api/import/kubectl"), [this](const Request& req, Response& res) {
    pg_.import_kubectl(body_json(req));
    ok(res);
  });

  h.Post(route("POST", "/api/sync/start"), [this](const Request& req, Response& res) {
    std::optional<std::string> url = opt_.kube_proxy;
    if (!req.body.empty()) {
      const json b = body_object(req);
      if (const json* f = field(b, "proxy_url")) url = as_string(*f, "proxy_url");
    }
    if (!url) fail("proxy_url is required (or start ksim serve with --kube-proxy)");
    start_sync(*url);
    ok(res);
  });
  h.Post(route("POST", "/api/sync/stop"), [this](const Request&, Response& res) {
    std::lock_guard lock(mu_);
    if (sync_) {
      sync_->stop();  // drops every live object
      sync_.reset();
    }
    ok(res);
  });

  h.Post(route("POST", "/api/simulate"), [this](const Request& req, Response& res) {
    const json b = body_object(req);
    SimulateRequest r;
    r.trace = as_string(required(b, "trace", "simulate"), "trace");
    if (const json* f = field(b, "generate_pods")) r.generate_pods = static_cast<std::uint32_t>(as_int(*f, "generate_pods", 0, UINT32_MAX));
    if (const json* f = field(b, "use_playground_nodes")) r.use_playground_nodes = as_bool(*f, "use_playground_nodes");
    const std::string simulate = "simulate";
    const json& list = required(b, "strategies", simulate);
    if (!list.is_array()) fail("strategies must be an array");
    for (std::size_t i = 0; i < list.size(); ++i) {
      const json& s = list[i];
      const std::string where = "strategies[" + std::to_string(i) + "]";
      if (s.is_string()) {  // a bundled strategy file, by name: letters, digits, '-' and '_' only
        const std::string name = s.get<std::string>();
        if (!safe_name(name)) fail(where + ": '" + name + "' is not a bundled strategy name");
        r.strategies.push_back(load_strategy_config(examples_dir_ / (name + ".json")));
      } else if (s.is_object()) {
        r.strategies.push_back(parse_strategy_config(s.dump(), where));
      } else {
        fail(where + " must be a strategy object or a bundled strategy name");
      }
    }
    const std::string id = jobs_.start(std::move(r), pg_);
    {
      std::lock_guard lock(mu_);
      last_job_ = id;
    }
    reply(res, {{"id", id}});
  });
  h.Get(route("GET", R"(/api/jobs/([^/]+))"), [this](const Request& req, Response& res) { reply(res, job_json(jobs_.status(req.matches[1].str()))); });
  h.Delete(route("DELETE", R"(/api/jobs/([^/]+))"), [this](const Request& req, Response& res) {
    jobs_.cancel(req.matches[1].str());
    ok(res);
  });
}

}  // namespace ksim
