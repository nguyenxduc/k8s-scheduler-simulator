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

void ThreadPool::run_chunks(std::uint32_t index) {
  errors_[index].what = nullptr;
  const auto start = std::chrono::steady_clock::now();
  while (true) {
    const std::size_t begin = next_.fetch_add(grain_, std::memory_order_relaxed);
    if (begin >= n_) break;
    try {
      (*job_)(begin, std::min(n_, begin + grain_));
    } catch (...) {
      // A thread claims chunks in ascending order, so its first error is its lowest.
      if (!errors_[index].what) errors_[index] = {begin, std::current_exception()};
    }
  }
  busy_ns_.fetch_add(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count(), std::memory_order_relaxed);
}

void ThreadPool::parallel_for(std::size_t n, const std::function<void(std::size_t, std::size_t)>& fn, std::size_t grain) {
  if (n == 0) return;
  {
    std::lock_guard lock(mu_);
    job_ = &fn;
    n_ = n;
    grain_ = grain != 0 ? grain : (n + threads_ - 1) / threads_;
    next_.store(0, std::memory_order_relaxed);
    remaining_.store(threads_ - 1, std::memory_order_relaxed);
    generation_.fetch_add(1, std::memory_order_release);  // publishes the fields above
  }
  start_cv_.notify_all();
  run_chunks(0);  // the caller does a share instead of waiting idle

  spin_until([&] { return remaining_.load(std::memory_order_acquire) == 0; });
  if (remaining_.load(std::memory_order_acquire) != 0) {
    std::unique_lock lock(mu_);
    done_cv_.wait(lock, [this] { return remaining_.load(std::memory_order_acquire) == 0; });
  }
  job_ = nullptr;
  const Error* first = nullptr;
  for (const Error& e : errors_) {
    if (e.what && (first == nullptr || e.begin < first->begin)) first = &e;
  }
  if (first != nullptr) std::rethrow_exception(first->what);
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
    run_chunks(index);
    // acq_rel: this thread's writes happen-before the caller's acquire load that sees 0.
    if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      std::lock_guard lock(mu_);  // the caller checks its predicate under mu_: no lost wake-up
      done_cv_.notify_one();
    }
  }
}

}  // namespace ksim
