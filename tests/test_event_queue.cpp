#include "ksim/event_queue.hpp"

#include <gtest/gtest.h>

using namespace ksim;

TEST(EventQueueTest, PopsInTimeOrder) {
  EventQueue q;
  q.push(30, EventType::PodArrival, 0);
  q.push(10, EventType::PodArrival, 1);
  q.push(20, EventType::PodArrival, 2);
  EXPECT_EQ(q.pop().time, 10);
  EXPECT_EQ(q.pop().time, 20);
  EXPECT_EQ(q.pop().time, 30);
  EXPECT_TRUE(q.empty());
}

TEST(EventQueueTest, SameTimeOrderedByType) {
  EventQueue q;
  q.push(5, EventType::PodArrival, 0);
  q.push(5, EventType::PodFinish, 0);
  q.push(5, EventType::NodeFail, 0);
  EXPECT_EQ(q.pop().type, EventType::NodeFail);
  EXPECT_EQ(q.pop().type, EventType::PodFinish);
  EXPECT_EQ(q.pop().type, EventType::PodArrival);
}

TEST(EventQueueTest, SameTimeSameTypeFifo) {
  EventQueue q;
  q.push(5, EventType::PodArrival, 7);
  q.push(5, EventType::PodArrival, 3);
  EXPECT_EQ(q.size(), 2u);
  EXPECT_EQ(q.top().target, 7u);
  EXPECT_EQ(q.pop().target, 7u);
  EXPECT_EQ(q.pop().target, 3u);
}
