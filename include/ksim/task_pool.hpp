#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ksim {

// A FIFO queue of independent tasks run by a fixed set of threads. Separate from ThreadPool on
// purpose: that one splits a CPU-bound loop and spins between jobs, while these tasks block on
// the network, and a blocked task must not take a scoring thread with it.
class TaskPool {
 public:
  explicit TaskPool(std::uint32_t threads);
  ~TaskPool();  // runs everything still queued, then joins
  TaskPool(const TaskPool&) = delete;
  TaskPool& operator=(const TaskPool&) = delete;

  // The future carries the task's result or exception. Throws std::runtime_error after shutdown().
  template <class F>
  auto submit(F&& f) -> std::future<std::invoke_result_t<std::decay_t<F>>> {
    using R = std::invoke_result_t<std::decay_t<F>>;
    // shared_ptr: std::function needs a copyable target and packaged_task only moves.
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(f));
    std::future<R> result = task->get_future();
    enqueue([task] { (*task)(); });
    return result;
  }

  // Refuses new tasks, then waits for the queued and running ones. After `limit` the tasks not
  // yet started are dropped (their futures report broken_promise); one already running is always
  // waited for. Returns how many were dropped. Idempotent.
  std::size_t shutdown(std::optional<std::chrono::milliseconds> limit = std::nullopt);

  std::uint32_t size() const { return threads_; }
  std::size_t queued() const;  // waiting, not running
  // Total time threads have spent inside finished tasks.
  std::chrono::nanoseconds busy() const { return std::chrono::nanoseconds(busy_ns_.load(std::memory_order_relaxed)); }

 private:
  void enqueue(std::function<void()> task);
  void work();

  const std::uint32_t threads_;
  mutable std::mutex mu_;
  std::condition_variable work_cv_;  // a task arrived, or stopping
  std::condition_variable idle_cv_;  // nothing queued and nothing running
  std::deque<std::function<void()>> queue_;
  std::uint32_t running_ = 0;
  bool stopping_ = false;
  std::atomic<std::int64_t> busy_ns_{0};
  std::vector<std::thread> workers_;
};

}  // namespace ksim
