#include "ksim/telemetry.hpp"

#include "ksim/config.hpp"

#include <httplib.h>

#include <algorithm>
#include <cstdio>
#include <ostream>
#include <utility>

namespace ksim {
namespace {

std::string utc_now() {
  using namespace std::chrono;
  const auto now = time_point_cast<milliseconds>(system_clock::now());
  const auto day = floor<days>(now);
  const year_month_day d{day};
  const hh_mm_ss t{now - day};
  char buf[64];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ", static_cast<int>(d.year()), static_cast<unsigned>(d.month()),
                static_cast<unsigned>(d.day()), static_cast<int>(t.hours().count()), static_cast<int>(t.minutes().count()),
                static_cast<int>(t.seconds().count()), static_cast<int>(t.subseconds().count()));
  return buf;
}

}  // namespace

void JsonLog::write(const char* level, std::string_view msg, nlohmann::ordered_json fields) {
  nlohmann::ordered_json line = {{"ts", utc_now()}, {"level", level}, {"msg", msg}};
  for (auto& [k, v] : fields.items()) line[k] = std::move(v);
  // `replace`: a name with broken UTF-8 must not turn a log call into an exception.
  const std::string text = line.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
  std::lock_guard lock(mu_);
  out_ << text << std::endl;  // flushed: a log that is lost on a crash is no use
}

DurationHistogram::DurationHistogram(std::vector<double> upper_bounds_seconds)
    : bounds_(std::move(upper_bounds_seconds)), buckets_(bounds_.size() + 1) {}

void DurationHistogram::observe(std::chrono::nanoseconds d) {
  const double seconds = std::chrono::duration<double>(d).count();
  const auto i = static_cast<std::size_t>(std::lower_bound(bounds_.begin(), bounds_.end(), seconds) - bounds_.begin());
  buckets_[i].fetch_add(1, std::memory_order_relaxed);
  sum_ns_.fetch_add(d.count(), std::memory_order_relaxed);
}

void DurationHistogram::write(std::ostream& out, std::string_view name) const {
  std::uint64_t total = 0;
  for (std::size_t i = 0; i < buckets_.size(); ++i) {
    total += buckets_[i].load(std::memory_order_relaxed);
    out << name << "_bucket{le=\"";
    if (i < bounds_.size()) out << bounds_[i];
    else out << "+Inf";
    out << "\"} " << total << '\n';
  }
  out << name << "_sum " << static_cast<double>(sum_ns_.load(std::memory_order_relaxed)) / 1e9 << '\n';
  out << name << "_count " << total << '\n';
}

MetricsServer::MetricsServer(const std::string& host, int port, std::function<std::string()> text)
    : http_(std::make_unique<httplib::Server>()) {
  http_->Get("/metrics", [text = std::move(text)](const httplib::Request&, httplib::Response& res) {
    res.set_content(text(), "text/plain; version=0.0.4; charset=utf-8");
  });
  http_->Get("/healthz", [](const httplib::Request&, httplib::Response& res) { res.set_content("ok\n", "text/plain"); });
  http_->set_socket_options([]([[maybe_unused]] socket_t sock) {
#ifndef _WIN32
    httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);  // not SO_REUSEPORT, which would share a taken port
#endif
  });
  port_ = port == 0 ? http_->bind_to_any_port(host) : (http_->bind_to_port(host, port) ? port : -1);
  if (port_ < 0) throw InputError("cannot listen on " + host + ":" + std::to_string(port) + " for metrics");
  thread_ = std::thread([this] { http_->listen_after_bind(); });
}

MetricsServer::~MetricsServer() {
  http_->stop();
  thread_.join();
}

}  // namespace ksim
