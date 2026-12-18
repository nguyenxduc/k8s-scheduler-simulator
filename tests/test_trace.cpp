#include "ksim/trace.hpp"

#include <gtest/gtest.h>

#include <sstream>
#include <string>
#include <vector>

using namespace ksim;

namespace {

const char* kHeader = "arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity\n";

std::string error_of(const std::string& csv) {
  std::istringstream in(csv);
  try {
    read_trace_csv(in, "t.csv");
  } catch (const InputError& e) {
    return e.what();
  }
  return "";
}

}  // namespace

TEST(TraceTest, RoundTrip) {
  std::vector<Pod> pods(3);
  pods[0].arrival_ms = 0;
  pods[0].duration_ms = 10;
  pods[0].requests = {250, 512};
  pods[1].arrival_ms = 5;
  pods[1].duration_ms = 20;
  pods[1].requests = {1000, 2048};
  pods[1].priority = 1000;
  pods[1].labels = {{"app", "web"}, {"tier", "fe"}};
  pods[1].node_selector = {{"zone", "a"}};
  pods[1].tolerations = {{"dedicated", "gpu"}, {"spot", "true"}};
  pods[1].anti_affinity = AntiAffinity{"zone", {"app", "web"}};
  pods[2].arrival_ms = 5;
  pods[2].duration_ms = 1;
  pods[2].requests = {1, 1};
  pods[2].anti_affinity = AntiAffinity{"hostname", {"app", "db"}};

  std::stringstream ss;
  write_trace_csv(ss, pods);
  std::vector<Pod> back = read_trace_csv(ss, "mem");
  ASSERT_EQ(back.size(), 3u);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(back[i].arrival_ms, pods[i].arrival_ms);
    EXPECT_EQ(back[i].duration_ms, pods[i].duration_ms);
    EXPECT_EQ(back[i].requests, pods[i].requests);
    EXPECT_EQ(back[i].priority, pods[i].priority);
    EXPECT_EQ(back[i].labels, pods[i].labels);
    EXPECT_EQ(back[i].node_selector, pods[i].node_selector);
    EXPECT_EQ(back[i].tolerations, pods[i].tolerations);
    ASSERT_EQ(back[i].anti_affinity.has_value(), pods[i].anti_affinity.has_value());
    if (pods[i].anti_affinity) {
      EXPECT_EQ(back[i].anti_affinity->topology_key, pods[i].anti_affinity->topology_key);
      EXPECT_EQ(back[i].anti_affinity->match, pods[i].anti_affinity->match);
    }
  }
}

TEST(TraceTest, AcceptsCrlf) {
  std::istringstream in(std::string(kHeader) + "0,10,100,100,0,,,,\r\n");
  EXPECT_EQ(read_trace_csv(in, "t.csv").size(), 1u);
}

TEST(TraceTest, RejectsUnsortedArrival) {
  const std::string err = error_of(std::string(kHeader) + "10,1,1,1,0,,,,\n5,1,1,1,0,,,,\n");
  EXPECT_NE(err.find("t.csv:3:"), std::string::npos) << err;
}

TEST(TraceTest, RejectsMissingColumn) {
  EXPECT_NE(error_of(std::string(kHeader) + "0,1,1,1,0,,,\n").find("t.csv:2:"), std::string::npos);
}

TEST(TraceTest, RejectsNonNumber) {
  EXPECT_NE(error_of(std::string(kHeader) + "0,1,abc,1,0,,,,\n").find("t.csv:2:"), std::string::npos);
  EXPECT_NE(error_of(std::string(kHeader) + "0,1,12x,1,0,,,,\n").find("t.csv:2:"), std::string::npos);
}

TEST(TraceTest, RejectsPriorityOutOfRange) {
  EXPECT_NE(error_of(std::string(kHeader) + "0,1,1,1,1000001,,,,\n").find("priority"), std::string::npos);
  EXPECT_NE(error_of(std::string(kHeader) + "0,1,1,1,-1,,,,\n").find("priority"), std::string::npos);
}

TEST(TraceTest, RejectsNonPositiveResources) {
  EXPECT_FALSE(error_of(std::string(kHeader) + "0,1,0,1,0,,,,\n").empty());
  EXPECT_FALSE(error_of(std::string(kHeader) + "0,0,1,1,0,,,,\n").empty());
}

TEST(TraceTest, RejectsBadAntiAffinity) {
  EXPECT_FALSE(error_of(std::string(kHeader) + "0,1,1,1,0,,,,rack|app=web\n").empty());
  EXPECT_FALSE(error_of(std::string(kHeader) + "0,1,1,1,0,,,,zone\n").empty());
}

TEST(TraceTest, RejectsBadHeader) {
  EXPECT_NE(error_of("arrival,duration\n0,1\n").find("t.csv:1:"), std::string::npos);
}

TEST(TraceTest, ReadsNodeEvents) {
  std::istringstream in("time_ms,action,target\n100,fail,small-0\n200,add,large\n");
  std::vector<NodeEvent> events = read_node_events_csv(in, "e.csv");
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].time_ms, 100);
  EXPECT_EQ(events[0].action, NodeEvent::Action::Fail);
  EXPECT_EQ(events[0].target, "small-0");
  EXPECT_EQ(events[1].action, NodeEvent::Action::Add);
  std::istringstream bad("time_ms,action,target\n100,explode,x\n");
  EXPECT_THROW(read_node_events_csv(bad, "e.csv"), InputError);
}

// Values past the caps would overflow the integer resource and time math downstream.
TEST(TraceTest, RejectsValuesOverCaps) {
  const std::string h(kHeader);
  EXPECT_NE(error_of(h + "0,1,100,4611686018427395840,0,,,,\n").find("t.csv:2:"), std::string::npos);
  EXPECT_NE(error_of(h + "0,1,4294967297,1,0,,,,\n").find("t.csv:2:"), std::string::npos);
  EXPECT_NE(error_of(h + "2199023255553,1,1,1,0,,,,\n").find("t.csv:2:"), std::string::npos);
  EXPECT_NE(error_of(h + "0,2199023255553,1,1,0,,,,\n").find("t.csv:2:"), std::string::npos);
  EXPECT_TRUE(error_of(h + "0,1,4294967296,4294967296,0,,,,\n").empty());  // exactly at the cap
}
