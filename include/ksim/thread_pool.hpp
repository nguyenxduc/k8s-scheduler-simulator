#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace ksim {

// Fixed set of worker threads that run one data-parallel job at a time. Threads are created
// once and reused: spawning threads per scheduling decision would cost more than the work.
//
// A scheduling decision is ~100 us of work, so a futex wake-up per job (tens of us each in
// practice) would eat the gain. Workers therefore spin briefly on an atomic job counter
// before sleeping, and the calling thread runs one chunk itself instead of waiting idle.
class ThreadPool {
 public:
  // `threads` counts the calling thread: ThreadPool(4) starts 3 workers.
  explicit ThreadPool(std::uint32_t threads);
  ~ThreadPool();
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // Splits [0, n) into one contiguous chunk per thread, runs fn(begin, end) on each, and
  // blocks until all finish. If chunks throw, rethrows the lowest chunk's exception after
  // every chunk has finished. Not reentrant: one caller at a time.
  void parallel_for(std::size_t n, const std::function<void(std::size_t, std::size_t)>& fn);
  std::uint32_t size() const { return threads_; }

 private:
  void work(std::uint32_t index);
  void run_chunk(std::uint32_t index);

  const std::uint32_t threads_;
  std::mutex mu_;
  std::condition_variable start_cv_;
  std::condition_variable done_cv_;
  const std::function<void(std::size_t, std::size_t)>* job_ = nullptr;
  std::size_t n_ = 0;
  std::atomic<std::uint64_t> generation_{0};  // bumped once per job
  std::atomic<std::uint32_t> remaining_{0};   // workers still running the current job
  std::atomic<bool> stopping_{false};
  std::vector<std::exception_ptr> errors_;  // one slot per chunk; chunk i written only by thread i
  std::vector<std::jthread> workers_;       // last member: joined first on destruction
};

}  // namespace ksim
