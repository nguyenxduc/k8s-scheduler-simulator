#include "ksim/scheduling_queue.hpp"

#include <gtest/gtest.h>

#include <vector>

using namespace ksim;

namespace {

class SchedulingQueueTest : public ::testing::Test {
 protected:
  PodId add(std::int32_t priority, SimTime arrival) {
    Pod p;
    p.requests = {100, 100};
    p.priority = priority;
    p.arrival_ms = arrival;
    p.duration_ms = 1;
    return state.add_pod(p);
  }
  ClusterState state{std::vector<NodeType>{}};
  SchedulingQueue queue{state, BackoffConfig{}};
};

}  // namespace

TEST_F(SchedulingQueueTest, PopOrdersByPriorityThenArrival) {
  PodId low = add(0, 1);
  PodId high_late = add(100, 2);
  PodId high_early = add(100, 0);
  queue.add(low);
  queue.add(high_late);
  queue.add(high_early);
  EXPECT_EQ(queue.pending_count(), 3u);
  EXPECT_EQ(queue.pop_ready(10), (std::vector<PodId>{high_early, high_late, low}));
  EXPECT_EQ(queue.pending_count(), 0u);
}

TEST_F(SchedulingQueueTest, UnschedulableWaitsForClusterChange) {
  PodId p = add(0, 0);
  queue.mark_unschedulable(p);
  EXPECT_TRUE(queue.pop_ready(1'000'000).empty());
  EXPECT_EQ(queue.unschedulable_count(), 1u);
  EXPECT_EQ(queue.unschedulable(), (std::vector<PodId>{p}));
  EXPECT_EQ(queue.next_backoff_ready(), std::nullopt);
  EXPECT_EQ(queue.pending_count(), 1u);
}

TEST_F(SchedulingQueueTest, BackoffDoubles) {
  PodId p = add(0, 0);
  std::vector<SimTime> seen;
  for (int attempt = 1; attempt <= 5; ++attempt) {
    queue.mark_unschedulable(p);
    queue.on_cluster_change(0);
    seen.push_back(*queue.next_backoff_ready());
    ASSERT_EQ(queue.pop_ready(seen.back()), (std::vector<PodId>{p}));
  }
  EXPECT_EQ(seen, (std::vector<SimTime>{1000, 2000, 4000, 8000, 10000}));
}

TEST_F(SchedulingQueueTest, PodNotReadyBeforeBackoff) {
  PodId p = add(0, 0);
  queue.mark_unschedulable(p);
  queue.on_cluster_change(0);
  EXPECT_EQ(queue.unschedulable_count(), 0u);
  EXPECT_TRUE(queue.pop_ready(999).empty());
  EXPECT_EQ(queue.pop_ready(1000), (std::vector<PodId>{p}));
}

TEST_F(SchedulingQueueTest, RetryLaterBacksOffWithoutAClusterChange) {
  PodId p = add(0, 0);
  queue.retry_later(p, 100);
  EXPECT_EQ(queue.next_backoff_ready(), 1100);
  EXPECT_TRUE(queue.pop_ready(1099).empty());
  EXPECT_EQ(queue.pop_ready(1100), (std::vector<PodId>{p}));
  queue.retry_later(p, 1100);
  EXPECT_EQ(queue.next_backoff_ready(), 3100);  // the delay doubled
}

TEST_F(SchedulingQueueTest, RemoveTakesThePodOutOfEveryQueueAndForgetsFailures) {
  PodId active = add(0, 0), parked = add(0, 0), waiting = add(0, 0);
  queue.add(active);
  queue.mark_unschedulable(parked);
  queue.retry_later(waiting, 0);
  for (PodId p : {active, parked, waiting}) queue.remove(p);
  EXPECT_EQ(queue.pending_count(), 0u);
  queue.retry_later(waiting, 0);
  EXPECT_EQ(queue.next_backoff_ready(), 1000);  // as after a first failure
}
