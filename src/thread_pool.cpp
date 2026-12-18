#include "ksim/thread_pool.hpp"

#include <algorithm>
#include <stdexcept>

namespace ksim {

ThreadPool::ThreadPool(std::uint32_t threads) {
  if (threads == 0) throw std::invalid_argument("ThreadPool needs at least one thread");
  errors_.resize(threads);
  workers_.reserve(threads);
  for (std::uint32_t i = 0; i < threads; ++i) workers_.emplace_back([this, i] { work(i); });
}

ThreadPool::~ThreadPool() {
  {
    std::lock_guard lock(mu_);
    stopping_ = true;
  }
  start_cv_.notify_all();
  // workers_ (jthread) join as members are destroyed.
}

void ThreadPool::parallel_for(std::size_t n, const std::function<void(std::size_t, std::size_t)>& fn) {
  if (n == 0) return;
  {
    std::lock_guard lock(mu_);
    job_ = &fn;
    n_ = n;
    std::fill(errors_.begin(), errors_.end(), nullptr);
    remaining_ = size();
    ++generation_;
  }
  start_cv_.notify_all();
  std::unique_lock lock(mu_);
  done_cv_.wait(lock, [this] { return remaining_ == 0; });
  job_ = nullptr;
  for (const auto& e : errors_) {
    if (e) std::rethrow_exception(e);
  }
}

void ThreadPool::work(std::uint32_t index) {
  std::uint64_t seen = 0;
  while (true) {
    const std::function<void(std::size_t, std::size_t)>* job;
    std::size_t n;
    {
      std::unique_lock lock(mu_);
      start_cv_.wait(lock, [&] { return stopping_ || generation_ != seen; });
      if (stopping_) return;
      seen = generation_;
      job = job_;
      n = n_;
    }
    const std::size_t threads = workers_.size();
    const std::size_t chunk = (n + threads - 1) / threads;
    const std::size_t begin = std::min(n, index * chunk);
    const std::size_t end = std::min(n, begin + chunk);
    std::exception_ptr error;
    if (begin < end) {
      try {
        (*job)(begin, end);
      } catch (...) {
        error = std::current_exception();
      }
    }
    {
      std::lock_guard lock(mu_);
      errors_[index] = error;
      if (--remaining_ == 0) done_cv_.notify_one();
    }
  }
}

}  // namespace ksim
