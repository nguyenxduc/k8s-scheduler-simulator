#include "ksim/thread_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <stdexcept>
#include <vector>

using ksim::ThreadPool;

TEST(ThreadPoolTest, CoversRangeOnce) {
  ThreadPool pool(8);
  EXPECT_EQ(pool.size(), 8u);
  std::vector<std::atomic<int>> hits(10007);
  for (int round = 0; round < 3; ++round) {  // reuse the pool across jobs
    pool.parallel_for(hits.size(), [&](std::size_t begin, std::size_t end) {
      for (std::size_t i = begin; i < end; ++i) hits[i].fetch_add(1);
    });
  }
  for (const auto& h : hits) ASSERT_EQ(h.load(), 3);
}

TEST(ThreadPoolTest, PropagatesException) {
  ThreadPool pool(4);
  EXPECT_THROW(pool.parallel_for(100,
                                 [](std::size_t begin, std::size_t) {
                                   if (begin > 0) throw std::runtime_error("boom");
                                 }),
               std::runtime_error);
  std::atomic<int> after{0};
  pool.parallel_for(10, [&](std::size_t b, std::size_t e) { after += static_cast<int>(e - b); });
  EXPECT_EQ(after.load(), 10);  // still usable
}

TEST(ThreadPoolTest, ZeroItems) {
  ThreadPool pool(4);
  bool called = false;
  pool.parallel_for(0, [&](std::size_t, std::size_t) { called = true; });
  EXPECT_FALSE(called);
}

TEST(ThreadPoolTest, FewerItemsThanThreads) {
  ThreadPool pool(8);
  std::atomic<int> total{0};
  pool.parallel_for(3, [&](std::size_t b, std::size_t e) { total += static_cast<int>(e - b); });
  EXPECT_EQ(total.load(), 3);
}
