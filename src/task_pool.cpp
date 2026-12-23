#include "ksim/task_pool.hpp"

#include <stdexcept>

namespace ksim {

TaskPool::TaskPool(std::uint32_t threads) : threads_(threads) {
  if (threads == 0) throw std::invalid_argument("TaskPool needs at least one thread");
  workers_.reserve(threads);
  for (std::uint32_t i = 0; i < threads; ++i) workers_.emplace_back([this] { work(); });
}

TaskPool::~TaskPool() { shutdown(); }

std::size_t TaskPool::queued() const {
  std::lock_guard lock(mu_);
  return queue_.size();
}

void TaskPool::enqueue(std::function<void()> task) {
  {
    std::lock_guard lock(mu_);
    if (stopping_) throw std::runtime_error("TaskPool: submit after shutdown");
    queue_.push_back(std::move(task));
  }
  work_cv_.notify_one();
}

std::size_t TaskPool::shutdown(std::optional<std::chrono::milliseconds> limit) {
  std::size_t dropped = 0;
  std::deque<std::function<void()>> unstarted;
  {
    std::unique_lock lock(mu_);
    stopping_ = true;
    const auto idle = [this] { return queue_.empty() && running_ == 0; };
    if (limit) {
      idle_cv_.wait_for(lock, *limit, idle);
    } else {
      idle_cv_.wait(lock, idle);
    }
    unstarted.swap(queue_);
  }
  dropped = unstarted.size();
  unstarted.clear();  // outside the lock; breaks their promises before the join below can block
  work_cv_.notify_all();
  for (std::thread& t : workers_) {
    if (t.joinable()) t.join();
  }
  return dropped;
}

void TaskPool::work() {
  std::unique_lock lock(mu_);
  while (true) {
    work_cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
    if (queue_.empty()) return;  // stopping
    std::function<void()> task = std::move(queue_.front());
    queue_.pop_front();
    ++running_;
    lock.unlock();
    const auto start = std::chrono::steady_clock::now();
    task();  // a packaged_task: exceptions go to its future
    task = nullptr;  // free the captures before taking the lock again
    busy_ns_.fetch_add(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count(), std::memory_order_relaxed);
    lock.lock();
    --running_;
    if (queue_.empty() && running_ == 0) idle_cv_.notify_all();
  }
}

}  // namespace ksim
