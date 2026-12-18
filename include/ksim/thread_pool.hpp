#pragma once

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
class ThreadPool {
 public:
  explicit ThreadPool(std::uint32_t threads);
  ~ThreadPool();
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // Splits [0, n) into one contiguous chunk per thread, runs fn(begin, end) on each, and
  // blocks until all finish. If chunks throw, rethrows the lowest chunk's exception after
  // every chunk has finished. Not reentrant: one caller at a time.
  void parallel_for(std::size_t n, const std::function<void(std::size_t, std::size_t)>& fn);
  std::uint32_t size() const { return static_cast<std::uint32_t>(workers_.size()); }

 private:
  void work(std::uint32_t index);

  std::mutex mu_;
  std::condition_variable start_cv_;
  std::condition_variable done_cv_;
  const std::function<void(std::size_t, std::size_t)>* job_ = nullptr;
  std::size_t n_ = 0;
  std::uint64_t generation_ = 0;
  std::uint32_t remaining_ = 0;
  bool stopping_ = false;
  std::vector<std::exception_ptr> errors_;
  std::vector<std::jthread> workers_;  // last member: joined first on destruction
};

}  // namespace ksim
