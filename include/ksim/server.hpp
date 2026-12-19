#pragma once

#include "ksim/jobs.hpp"
#include "ksim/kube_sync.hpp"
#include "ksim/playground.hpp"

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace httplib {
class Server;
}

namespace ksim {

struct ServeOptions {
  std::string host = "127.0.0.1";
  int port = 3000;  // 0 = ephemeral
  std::filesystem::path web_dir = "web";
  std::optional<std::string> kube_proxy;  // start live sync at launch
  std::filesystem::path cluster = "examples/cluster.json";  // its directory also holds the Simulate traces and strategies
  std::filesystem::path strategy = "examples/strategy-default.json";
};

// `ksim serve`: the JSON API of spec section 4 plus the static files of web_dir. Binds in the
// constructor (InputError on bad options or a port in use); run() serves until stop(), which
// any thread may call. Handlers run on cpp-httplib's thread pool; Playground and JobRunner are
// thread-safe, and the one KubeSync is guarded by mu_.
class Server {
 public:
  static constexpr std::size_t kMaxBody = 50u * 1024 * 1024;

  explicit Server(ServeOptions options);
  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  int bound_port() const { return port_; }
  void run();   // blocks
  void stop();  // stops sync, cancels the running job, stops serving. Idempotent.

 private:
  void routes();
  void start_sync(const std::string& proxy_url);

  ServeOptions opt_;
  std::filesystem::path examples_dir_;
  Playground pg_;
  JobRunner jobs_;
  std::mutex mu_;  // guards sync_ and last_job_
  std::unique_ptr<KubeSync> sync_;
  std::string last_job_;
  std::unique_ptr<httplib::Server> http_;
  int port_ = 0;
  std::vector<std::string> allowed_hosts_;  // "name:port", lower case; fixed before run()
};

}  // namespace ksim
