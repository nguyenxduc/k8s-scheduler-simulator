#include "ksim/kube_sync.hpp"

#include "ksim/config.hpp"
#include "ksim/kube_mapping.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <exception>
#include <unordered_set>
#include <utility>

namespace ksim {
namespace {

using json = nlohmann::json;
constexpr std::chrono::milliseconds kMaxBackoff = std::chrono::seconds(30);
constexpr std::size_t kMaxIgnored = 100;
constexpr int kListPage = 500;  // items per list page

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
  while (!overflowed_) {
    const std::size_t nl = bytes.find('\n');
    const std::size_t len = nl == std::string_view::npos ? bytes.size() : nl;
    if (tail_.size() + len > max_line_) {
      overflowed_ = true;
      tail_ = std::string();  // frees it
      break;
    }
    tail_.append(bytes.substr(0, len));
    if (nl == std::string_view::npos) break;
    lines.push_back(std::move(tail_));
    tail_.clear();
    bytes.remove_prefix(nl + 1);
  }
  return lines;
}

ProxyAddress parse_proxy_url(const std::string& url) {
  std::string_view u = url;
  const auto bad = [&] {
    throw InputError("kube proxy URL must be http://host:port (the address of kubectl proxy), got '" + url + "'");
  };
  if (!u.starts_with("http://")) bad();
  u.remove_prefix(7);
  if (u.ends_with('/')) u.remove_suffix(1);
  const std::size_t colon = u.rfind(':');
  if (colon == std::string_view::npos || colon == 0) bad();
  std::string_view host = u.substr(0, colon);
  const std::string_view port = u.substr(colon + 1);
  if (host.size() > 2 && host.front() == '[' && host.back() == ']') {  // IPv6, e.g. [::1]
    host = host.substr(1, host.size() - 2);
    if (host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string_view::npos) bad();
  } else if (host.find_first_of("/@?#:[] \t") != std::string_view::npos) {
    bad();
  }
  ProxyAddress out;
  const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), out.port);
  if (port.empty() || ec != std::errc() || end != port.data() + port.size() || out.port < 1 || out.port > 65535) bad();
  out.host = host;
  return out;
}

KubeSync::KubeSync(KubeSink& sink, std::string proxy_url, std::chrono::milliseconds initial_backoff,
                   std::chrono::milliseconds idle_timeout)
    : sink_(sink), initial_backoff_(initial_backoff), backoff_{initial_backoff, initial_backoff} {
  const ProxyAddress proxy = parse_proxy_url(proxy_url);
  host_ = proxy.host;
  port_ = proxy.port;
  for (auto& c : clients_) {
    c = std::make_unique<httplib::Client>(host_, port_);
    c->set_connection_timeout(5);
    c->set_read_timeout(idle_timeout);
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
  sink_.set_sync_connected(true);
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
  sink_.live_clear();
  sink_.set_sync_connected(false);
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
  s.last_error = error_[kNodes].empty() || error_[kPods].empty() ? error_[kNodes] + error_[kPods]
                                                                 : error_[kNodes] + "; " + error_[kPods];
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
        const auto began = std::chrono::steady_clock::now();
        const WatchEnd end = watch(k, rv);
        need_list = end == WatchEnd::Gone;  // 410: relist at once, no backoff
        failed = end == WatchEnd::Dropped;  // Closed (a server-side timeout): watch again at once
        // ...unless it closed at once: then something answers every watch with an empty body,
        // so pause as for a failure (no error: the stream did end cleanly).
        if (end == WatchEnd::Closed && std::chrono::steady_clock::now() - began < std::chrono::seconds(1)) {
          sleep_backoff(backoff_[k]);
          backoff_[k] = std::min(backoff_[k] * 2, kMaxBackoff);
        }
      }
    } catch (const std::exception& e) {
      set_error(k, std::string(kind_name(k)) + " sync error: " + e.what());
      failed = true;
    } catch (...) {
      set_error(k, std::string(kind_name(k)) + " sync error");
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
  const std::string kind = kind_name(k);
  const auto fail = [&](const std::string& why) {
    set_error(k, kind + " list: " + why);
    return false;
  };
  // Paged so no response holds the whole cluster. The relist applies only once the last page is
  // in: a failed page leaves the sink and rv as they were.
  for (int attempt = 0; attempt < 3; ++attempt) {
    std::vector<KubeNode> nodes;
    std::vector<KubePod> pods;
    std::unordered_set<std::string> known;
    std::vector<std::string> notes;
    std::string cont, page_rv;
    bool expired = false;
    do {
      std::string target = std::string(path_of(k)) + "?limit=" + std::to_string(kListPage);
      if (!cont.empty()) target += "&continue=" + httplib::encode_uri_component(cont);
      const auto res = clients_[k]->Get(target);
      if (!res) return fail(httplib::to_string(res.error()));
      if (res->status == 410 && !cont.empty()) {
        expired = true;  // the continue token expired: start again from the first page
        break;
      }
      if (res->status != 200) return fail("HTTP " + std::to_string(res->status));
      const json doc = json::parse(res->body, nullptr, false);
      if (!doc.is_object() || !doc.contains("items") || !doc["items"].is_array()) return fail("response is not a Kubernetes list");
      for (const json& item : doc["items"]) {
        try {
          if (k == kNodes) {
            nodes.push_back(map_node(item));
            known.insert(nodes.back().uid);
          } else {
            pods.push_back(map_pod(item));
            const KubePod& p = pods.back();
            for (const std::string& rule : p.ignored) notes.push_back(p.ns + "/" + p.name + ": " + rule);
            if (p.phase != "Succeeded" && p.phase != "Failed") known.insert(p.uid);
          }
        } catch (const std::exception& e) {
          notes.push_back(kind + " '" + meta(item, "name") + "' skipped: " + e.what());
        }
      }
      cont = meta(doc, "continue");
      page_rv = meta(doc, "resourceVersion");
    } while (!cont.empty());
    if (expired) continue;
    if (page_rv.empty()) return fail("no metadata.resourceVersion");

    if (k == kPods) {
      // Predictions need the nodes: hold the first pod list until the first node list is in.
      std::unique_lock lock(mu_);
      cv_.wait(lock, [&] { return nodes_listed_ || stopping_.load(); });
      if (stopping_) return false;
    }
    for (std::string& n : k == kNodes ? sink_.live_replace_nodes(nodes) : sink_.live_replace_pods(pods)) notes.push_back(std::move(n));
    rv = page_rv;
    known_[k] = std::move(known);
    for (std::string& n : notes) ignore(std::move(n));
    std::lock_guard lock(mu_);
    if (k == kNodes && !nodes_listed_) {
      nodes_listed_ = true;
      cv_.notify_all();
    }
    rv_[k] = rv;
    count_[k] = known_[k].size();
    error_[k].clear();
    return true;
  }
  return fail("continue token expired 3 times in a row");
}

KubeSync::WatchEnd KubeSync::watch(Kind k, std::string& rv) {
  const std::string target = std::string(path_of(k)) + "?watch=true&resourceVersion=" + httplib::encode_uri_component(rv) +
                             "&allowWatchBookmarks=true&timeoutSeconds=50";
  LineBuffer buf;
  WatchEnd end = WatchEnd::Dropped;
  int status = 0;
  bool error_event = false;  // an ERROR event ended the stream; apply_line recorded why
  const auto res = clients_[k]->Get(
      target,
      [&](const httplib::Response& r) {
        status = r.status;
        if (r.status == 410) end = WatchEnd::Gone;
        return r.status == 200 && !stopping_;
      },
      [&](const char* data, std::size_t n) {
        for (const std::string& line : buf.feed({data, n})) {
          if (!apply_line(k, line, rv, end)) {
            error_event = true;
            return false;
          }
        }
        return !stopping_ && !buf.overflowed();
      });
  if (stopping_ || end == WatchEnd::Gone || error_event) return end;
  const std::string kind = kind_name(k);
  if (buf.overflowed()) {
    set_error(k, kind + " watch: a line longer than " + std::to_string(LineBuffer::kMaxLine >> 20) + " MiB");
    return WatchEnd::Dropped;
  }
  // A clean end of a 200 stream is the server's watch timeout, not a failure.
  if (res && status == 200) return WatchEnd::Closed;
  if (status != 0 && status != 200) set_error(k, kind + " watch: HTTP " + std::to_string(status));
  else set_error(k, kind + " watch: " + httplib::to_string(res.error()));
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
    if (end == WatchEnd::Dropped) set_error(k, kind + " watch: ERROR event: " + clip(obj.dump()));
    return false;
  }
  try {
    if (type == "ADDED" || type == "MODIFIED") {
      if (k == kNodes) {
        const KubeNode n = map_node(obj);
        sink_.live_upsert_node(n);
        known_[k].insert(n.uid);
      } else {
        const KubePod p = map_pod(obj);
        for (const std::string& rule : p.ignored) ignore(p.ns + "/" + p.name + ": " + rule);
        sink_.live_upsert_pod(p);
        if (p.phase == "Succeeded" || p.phase == "Failed") known_[k].erase(p.uid);
        else known_[k].insert(p.uid);
      }
    } else if (type == "DELETED") {
      const std::string uid = meta(obj, "uid");
      if (k == kNodes) sink_.live_delete_node(uid);
      else sink_.live_delete_pod(uid);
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
  error_[k].clear();
  last_event_wall_ms_ =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  return true;
}

void KubeSync::set_state(Kind k, const char* state) {
  std::lock_guard lock(mu_);
  state_[k] = state;
}

void KubeSync::set_error(Kind k, std::string why) {
  std::lock_guard lock(mu_);
  error_[k] = std::move(why);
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
