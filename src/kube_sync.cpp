#include "ksim/kube_sync.hpp"

#include "ksim/config.hpp"
#include "ksim/kube_mapping.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <exception>
#include <utility>

namespace ksim {
namespace {

using json = nlohmann::json;
constexpr std::chrono::milliseconds kMaxBackoff = std::chrono::seconds(30);
constexpr std::size_t kMaxIgnored = 100;

const char* path_of(int k) { return k == 0 ? "/api/v1/nodes" : "/api/v1/pods"; }
const char* kind_name(int k) { return k == 0 ? "node" : "pod"; }

// metadata.<field> as a string, or "" when absent or not a string.
std::string meta(const json& obj, const char* field) {
  if (!obj.is_object()) return "";
  const auto m = obj.find("metadata");
  if (m == obj.end() || !m->is_object()) return "";
  const auto f = m->find(field);
  return f != m->end() && f->is_string() ? f->get<std::string>() : "";
}

std::string clip(std::string_view s) { return std::string(s.substr(0, 80)) + (s.size() > 80 ? "..." : ""); }

}  // namespace

std::vector<std::string> LineBuffer::feed(std::string_view bytes) {
  std::vector<std::string> lines;
  for (std::size_t nl; (nl = bytes.find('\n')) != std::string_view::npos; bytes.remove_prefix(nl + 1)) {
    tail_.append(bytes.substr(0, nl));
    lines.push_back(std::move(tail_));
    tail_.clear();
  }
  tail_.append(bytes);
  return lines;
}

KubeSync::KubeSync(Playground& pg, std::string proxy_url, std::chrono::milliseconds initial_backoff)
    : pg_(pg), initial_backoff_(initial_backoff), backoff_{initial_backoff, initial_backoff} {
  // Plain HTTP to `kubectl proxy` only: it does TLS and authentication, ksim holds no credentials.
  std::string_view u = proxy_url;
  const auto bad = [&] {
    throw InputError("kube proxy URL must be http://host:port (the address of kubectl proxy), got '" + proxy_url + "'");
  };
  if (!u.starts_with("http://")) bad();
  u.remove_prefix(7);
  if (u.ends_with('/')) u.remove_suffix(1);
  const std::size_t colon = u.rfind(':');
  if (colon == std::string_view::npos || colon == 0) bad();
  const std::string_view host = u.substr(0, colon), port = u.substr(colon + 1);
  if (host.find_first_of("/@?#:[] \t") != std::string_view::npos) bad();
  const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), port_);
  if (port.empty() || ec != std::errc() || end != port.data() + port.size() || port_ < 1 || port_ > 65535) bad();
  host_ = host;
  for (auto& c : clients_) {
    c = std::make_unique<httplib::Client>(host_, port_);
    c->set_connection_timeout(5);
  }
}

KubeSync::~KubeSync() { stop(); }

void KubeSync::start() {
  std::lock_guard control(control_mu_);
  {
    std::lock_guard lock(mu_);
    if (started_) return;
    started_ = true;
  }
  pg_.set_sync_connected(true);
  threads_[kNodes] = std::thread(&KubeSync::run, this, kNodes);
  threads_[kPods] = std::thread(&KubeSync::run, this, kPods);
}

void KubeSync::stop() {
  std::lock_guard control(control_mu_);
  {
    std::lock_guard lock(mu_);
    if (!started_ || stopping_) return;
    stopping_ = true;
  }
  cv_.notify_all();
  // Client::stop() aborts a request in flight but is lost if it lands just before one starts,
  // so repeat it until both threads have exited.
  for (;;) {
    for (auto& c : clients_) c->stop();
    std::unique_lock lock(mu_);
    if (cv_.wait_for(lock, std::chrono::milliseconds(10), [&] { return exited_ == 2; })) break;
  }
  for (auto& t : threads_) t.join();
  pg_.live_clear();
  pg_.set_sync_connected(false);
  std::lock_guard lock(mu_);
  state_ = {"disconnected", "disconnected"};
  count_ = {0, 0};
}

SyncStatus KubeSync::status() const {
  std::lock_guard lock(mu_);
  SyncStatus s;
  const std::string_view a = state_[kNodes], b = state_[kPods];
  s.state = a == "reconnecting" || b == "reconnecting" ? "reconnecting"
            : a == "listing" || b == "listing"         ? "listing"
            : a == "watching" && b == "watching"       ? "watching"
                                                       : "disconnected";
  s.last_event_wall_ms = last_event_wall_ms_;
  s.node_rv = rv_[kNodes];
  s.pod_rv = rv_[kPods];
  s.reconnects = reconnects_;
  s.nodes = count_[kNodes];
  s.pods = count_[kPods];
  s.ignored.assign(ignored_.begin(), ignored_.end());
  return s;
}

void KubeSync::run(Kind k) {
  std::string rv;
  bool need_list = true;
  while (!stopping_) {
    bool failed = false;
    try {
      if (need_list) {
        set_state(k, "listing");
        failed = !list(k, rv);
        need_list = failed;
      }
      if (!failed) {
        set_state(k, "watching");
        const WatchEnd end = watch(k, rv);
        need_list = end == WatchEnd::Gone;  // 410: relist at once, no backoff
        failed = end == WatchEnd::Dropped;
      }
    } catch (const std::exception& e) {
      ignore(std::string(kind_name(k)) + " sync error: " + e.what());
      failed = true;
    } catch (...) {
      failed = true;
    }
    if (failed && !stopping_) {
      {
        std::lock_guard lock(mu_);
        ++reconnects_;
        state_[k] = "reconnecting";
      }
      sleep_backoff(backoff_[k]);
      backoff_[k] = std::min(backoff_[k] * 2, kMaxBackoff);
    }
  }
  std::lock_guard lock(mu_);
  ++exited_;
  cv_.notify_all();
}

bool KubeSync::list(Kind k, std::string& rv) {
  const auto res = clients_[k]->Get(path_of(k));
  if (!res || res->status != 200) return false;
  const json doc = json::parse(res->body, nullptr, false);
  if (!doc.is_object() || !doc.contains("items") || !doc["items"].is_array()) return false;

  auto& known = known_[k];
  known.clear();
  std::vector<KubeNode> nodes;
  std::vector<KubePod> pods;
  for (const json& item : doc["items"]) {
    try {
      if (k == kNodes) {
        nodes.push_back(map_node(item));
        known.insert(nodes.back().uid);
      } else {
        pods.push_back(map_pod(item));
        const KubePod& p = pods.back();
        for (const std::string& rule : p.ignored) ignore(p.ns + "/" + p.name + ": " + rule);
        if (p.phase != "Succeeded" && p.phase != "Failed") known.insert(p.uid);
      }
    } catch (const std::exception& e) {
      ignore(std::string(kind_name(k)) + " '" + meta(item, "name") + "' skipped: " + e.what());
    }
  }
  if (k == kNodes) pg_.live_replace_nodes(nodes);
  else pg_.live_replace_pods(pods);
  rv = meta(doc, "resourceVersion");
  set_rv(k, rv);
  set_count(k, known.size());
  return true;
}

KubeSync::WatchEnd KubeSync::watch(Kind k, std::string& rv) {
  const std::string target = std::string(path_of(k)) + "?watch=true&resourceVersion=" + httplib::encode_uri_component(rv) +
                             "&allowWatchBookmarks=true";
  LineBuffer buf;
  WatchEnd end = WatchEnd::Dropped;
  clients_[k]->Get(
      target,
      [&](const httplib::Response& r) {
        if (r.status == 410) end = WatchEnd::Gone;
        return r.status == 200 && !stopping_;
      },
      [&](const char* data, std::size_t n) {
        for (const std::string& line : buf.feed({data, n})) {
          if (!apply_line(k, line, rv, end)) return false;
        }
        return !stopping_;
      });
  return end;
}

bool KubeSync::apply_line(Kind k, const std::string& line, std::string& rv, WatchEnd& end) {
  if (line.find_first_not_of(" \t\r") == std::string::npos) return true;
  const std::string kind = kind_name(k);
  const json ev = json::parse(line, nullptr, false);
  if (!ev.is_object() || !ev.contains("type") || !ev["type"].is_string()) {
    ignore(kind + " watch: not an event: " + clip(line));
    return true;
  }
  const std::string type = ev["type"].get<std::string>();
  const json obj = ev.contains("object") ? ev["object"] : json::object();
  if (type == "ERROR") {
    const auto code = obj.is_object() ? obj.find("code") : obj.end();
    end = code != obj.end() && code->is_number_integer() && code->get<std::int64_t>() == 410 ? WatchEnd::Gone : WatchEnd::Dropped;
    return false;
  }
  try {
    if (type == "ADDED" || type == "MODIFIED") {
      if (k == kNodes) {
        const KubeNode n = map_node(obj);
        pg_.live_upsert_node(n);
        known_[k].insert(n.uid);
      } else {
        const KubePod p = map_pod(obj);
        for (const std::string& rule : p.ignored) ignore(p.ns + "/" + p.name + ": " + rule);
        pg_.live_upsert_pod(p);
        if (p.phase == "Succeeded" || p.phase == "Failed") known_[k].erase(p.uid);
        else known_[k].insert(p.uid);
      }
    } else if (type == "DELETED") {
      const std::string uid = meta(obj, "uid");
      if (k == kNodes) pg_.live_delete_node(uid);
      else pg_.live_delete_pod(uid);
      known_[k].erase(uid);
    } else if (type != "BOOKMARK") {
      ignore(kind + " watch: unknown event type '" + clip(type) + "'");
    }
  } catch (const std::exception& e) {
    ignore(kind + " '" + meta(obj, "name") + "' " + type + " skipped: " + e.what());
  }
  if (const std::string v = meta(obj, "resourceVersion"); !v.empty()) rv = v;
  backoff_[k] = initial_backoff_;
  std::lock_guard lock(mu_);
  rv_[k] = rv;
  count_[k] = known_[k].size();
  last_event_wall_ms_ =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  return true;
}

void KubeSync::set_state(Kind k, const char* state) {
  std::lock_guard lock(mu_);
  state_[k] = state;
}

void KubeSync::set_rv(Kind k, const std::string& rv) {
  std::lock_guard lock(mu_);
  rv_[k] = rv;
}

void KubeSync::set_count(Kind k, std::size_t n) {
  std::lock_guard lock(mu_);
  count_[k] = n;
}

void KubeSync::ignore(std::string what) {
  std::lock_guard lock(mu_);
  if (std::find(ignored_.begin(), ignored_.end(), what) != ignored_.end()) return;
  ignored_.push_back(std::move(what));
  if (ignored_.size() > kMaxIgnored) ignored_.pop_front();
}

void KubeSync::sleep_backoff(std::chrono::milliseconds d) {
  std::unique_lock lock(mu_);
  cv_.wait_for(lock, d, [&] { return stopping_.load(); });
}

}  // namespace ksim
