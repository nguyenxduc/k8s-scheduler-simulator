#include "ksim/task_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <stdexcept>
#include <vector>

using ksim::TaskPool;
using namespace std::chrono_literals;

TEST(TaskPoolTest, FutureCarriesResult) {
  TaskPool pool(2);
  auto a = pool.submit([] { return 41 + 1; });
  auto b = pool.submit([] {});  // void works too
  EXPECT_EQ(a.get(), 42);
  EXPECT_NO_THROW(b.get());
}

TEST(TaskPoolTest, ExceptionReachesFutureAndPoolSurvives) {
  TaskPool pool(1);
  auto bad = pool.submit([]() -> int { throw std::runtime_error("boom"); });
  EXPECT_THROW(bad.get(), std::runtime_error);
  EXPECT_EQ(pool.submit([] { return 7; }).get(), 7);
}

TEST(TaskPoolTest, SpikeRunsEveryTaskOnce) {
  constexpr int kTasks = 10000;
  std::vector<std::atomic<int>> hits(kTasks);
  std::latch done(kTasks);
  TaskPool pool(4);
  for (int i = 0; i < kTasks; ++i) {
    pool.submit([&, i] {
      hits[static_cast<std::size_t>(i)].fetch_add(1);
      done.count_down();
    });
  }
  done.wait();
  for (const auto& h : hits) ASSERT_EQ(h.load(), 1);
}

TEST(TaskPoolTest, EmptyPoolStopsAtOnce) {
  const auto start = std::chrono::steady_clock::now();
  {
    TaskPool pool(8);
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
}

TEST(TaskPoolTest, DestructorRunsWhatIsQueued) {
  std::atomic<int> ran{0};
  {
    TaskPool pool(2);
    for (int i = 0; i < 200; ++i) {
      pool.submit([&] {
        std::this_thread::sleep_for(100us);
        ++ran;
      });
    }
  }
  EXPECT_EQ(ran.load(), 200);
}

TEST(TaskPoolTest, ShutdownPastItsLimitDropsOnlyUnstartedTasks) {
  TaskPool pool(1);
  std::promise<void> release;
  std::latch started(1);
  auto running = pool.submit([&, gate = release.get_future().share()] {
    started.count_down();
    gate.wait();
    return 1;
  });
  started.wait();
  auto waiting = pool.submit([] { return 2; });
  // The limit passes while the first task still runs; shutdown must then wait for that one.
  auto dropped = std::async(std::launch::async, [&] { return pool.shutdown(20ms); });
  EXPECT_EQ(waiting.wait_for(5s), std::future_status::ready);
  EXPECT_THROW(waiting.get(), std::future_error);  // broken promise, not a hang
  EXPECT_NE(dropped.wait_for(50ms), std::future_status::ready);
  release.set_value();
  EXPECT_EQ(dropped.get(), 1u);
  EXPECT_EQ(running.get(), 1);
}

TEST(TaskPoolTest, SubmitAfterShutdownThrows) {
  TaskPool pool(2);
  EXPECT_EQ(pool.shutdown(), 0u);
  EXPECT_EQ(pool.shutdown(), 0u);  // idempotent
  EXPECT_THROW(pool.submit([] {}), std::runtime_error);
}

TEST(TaskPoolTest, BusyTimeCountsTaskTime) {
  TaskPool pool(1);
  pool.submit([] { std::this_thread::sleep_for(20ms); }).get();
  pool.shutdown();  // the counter is updated just after the future is ready
  EXPECT_GE(pool.busy(), 20ms);
}
