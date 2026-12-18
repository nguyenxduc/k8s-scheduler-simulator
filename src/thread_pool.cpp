#include "ksim/thread_pool.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace ksim {

namespace {
// Polls `done` for up to 200 us before the caller falls back to sleeping. Time-based, not an
// iteration count: under contention a fixed count can expire before a slow wake-up lands,
// one late worker then makes every job long, and the whole pool degrades to sleeping.
// 200 us covers back-to-back decisions in a scheduling pass; an idle pool sleeps soon after.
template <class Done>
void spin_until(Done done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
  for (unsigned i = 1; !done(); ++i) {
    if ((i & 63) == 0 && std::chrono::steady_clock::now() > deadline) return;
  }
}
}  // namespace

ThreadPool::ThreadPool(std::uint32_t threads) : threads_(threads) {
  if (threads == 0) throw std::invalid_argument("ThreadPool needs at least one thread");
  errors_.resize(threads);
  workers_.reserve(threads - 1);
  for (std::uint32_t i = 1; i < threads; ++i) workers_.emplace_back([this, i] { work(i); });
}

ThreadPool::~ThreadPool() {
  {
    std::lock_guard lock(mu_);
    stopping_ = true;
  }
  start_cv_.notify_all();
  // workers_ (jthread) join as members are destroyed.
}

void ThreadPool::run_chunk(std::uint32_t index) {
  const std::size_t chunk = (n_ + threads_ - 1) / threads_;
  const std::size_t begin = std::min(n_, index * chunk);
  const std::size_t end = std::min(n_, begin + chunk);
  errors_[index] = nullptr;
  if (begin >= end) return;
  try {
    (*job_)(begin, end);
  } catch (...) {
    errors_[index] = std::current_exception();
  }
}

void ThreadPool::parallel_for(std::size_t n, const std::function<void(std::size_t, std::size_t)>& fn) {
  if (n == 0) return;
  {
    std::lock_guard lock(mu_);
    job_ = &fn;
    n_ = n;
    remaining_.store(threads_ - 1, std::memory_order_relaxed);
    generation_.fetch_add(1, std::memory_order_release);  // publishes job_, n_, remaining_
  }
  start_cv_.notify_all();
  run_chunk(0);  // the caller does a share instead of waiting idle

  spin_until([&] { return remaining_.load(std::memory_order_acquire) == 0; });
  if (remaining_.load(std::memory_order_acquire) != 0) {
    std::unique_lock lock(mu_);
    done_cv_.wait(lock, [this] { return remaining_.load(std::memory_order_acquire) == 0; });
  }
  job_ = nullptr;
  for (const auto& e : errors_) {
    if (e) std::rethrow_exception(e);
  }
}

void ThreadPool::work(std::uint32_t index) {
  std::uint64_t seen = 0;
  while (true) {
    spin_until([&] {
      return generation_.load(std::memory_order_acquire) != seen || stopping_.load(std::memory_order_relaxed);
    });
    if (generation_.load(std::memory_order_acquire) == seen) {
      std::unique_lock lock(mu_);
      start_cv_.wait(lock, [&] { return stopping_.load() || generation_.load() != seen; });
    }
    if (stopping_.load()) return;
    seen = generation_.load(std::memory_order_acquire);
    run_chunk(index);
    // acq_rel: this chunk's writes happen-before the caller's acquire load that sees 0.
    if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      std::lock_guard lock(mu_);  // the caller checks its predicate under mu_: no lost wake-up
      done_cv_.notify_one();
    }
  }
}

}  // namespace ksim
