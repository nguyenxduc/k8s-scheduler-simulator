#include "ksim/thread_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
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

TEST(ThreadPoolTest, GrainSplitsIntoThatSize) {
  ThreadPool pool(4);
  std::vector<std::atomic<int>> hits(1000);
  std::atomic<int> chunks{0};
  std::atomic<bool> aligned{true};
  pool.parallel_for(hits.size(),
                    [&](std::size_t b, std::size_t e) {
                      ++chunks;
                      if (b % 64 != 0 || (e - b != 64 && e != 1000)) aligned = false;
                      for (std::size_t i = b; i < e; ++i) ++hits[i];
                    },
                    64);
  EXPECT_EQ(chunks.load(), 16);  // ceil(1000 / 64)
  EXPECT_TRUE(aligned.load());
  for (const auto& h : hits) ASSERT_EQ(h.load(), 1);
}

TEST(ThreadPoolTest, LowestFailingChunkWins) {
  ThreadPool pool(4);
  for (int round = 0; round < 50; ++round) {  // whichever thread claimed it
    try {
      pool.parallel_for(100, [](std::size_t b, std::size_t) { if (b >= 30) throw std::runtime_error(std::to_string(b)); }, 10);
      FAIL() << "expected an exception";
    } catch (const std::runtime_error& e) {
      EXPECT_STREQ(e.what(), "30");
    }
  }
}

TEST(ThreadPoolTest, StopsWhileWorkersSpinOrSleep) {
  { ThreadPool idle(8); }  // destroyed before any worker ran a job
  {
    ThreadPool pool(8);
    pool.parallel_for(8, [](std::size_t, std::size_t) {});
  }  // workers still spinning
  ThreadPool slept(8);
  slept.parallel_for(8, [](std::size_t, std::size_t) {});
  std::this_thread::sleep_for(std::chrono::milliseconds(5));  // past the spin window
}
