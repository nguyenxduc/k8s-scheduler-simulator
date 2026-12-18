#include "ksim/generator.hpp"
#include "ksim/trace.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

using namespace ksim;

namespace {

std::string csv(const std::vector<Pod>& pods) {
  std::ostringstream out;
  write_trace_csv(out, pods);
  return out.str();
}

}  // namespace

TEST(GeneratorTest, Deterministic) {
  GeneratorConfig c;
  c.pods = 500;
  EXPECT_EQ(csv(generate_trace(c)), csv(generate_trace(c)));
  GeneratorConfig other = c;
  other.seed = 43;
  EXPECT_NE(csv(generate_trace(c)), csv(generate_trace(other)));
}

TEST(GeneratorTest, CountAndSorted) {
  GeneratorConfig c;
  c.pods = 1000;
  std::vector<Pod> pods = generate_trace(c);
  ASSERT_EQ(pods.size(), 1000u);
  EXPECT_TRUE(std::is_sorted(pods.begin(), pods.end(),
                             [](const Pod& a, const Pod& b) { return a.arrival_ms < b.arrival_ms; }));
  for (const Pod& p : pods) EXPECT_GE(p.duration_ms, 1);
}

TEST(GeneratorTest, ShapesFromMenu) {
  const std::vector<Resources> menu = {{250, 512}, {500, 1024}, {1000, 2048}, {2000, 4096}, {4000, 8192}};
  GeneratorConfig c;
  c.pods = 2000;
  for (const Pod& p : generate_trace(c)) {
    EXPECT_NE(std::find(menu.begin(), menu.end(), p.requests), menu.end());
  }
}

TEST(GeneratorTest, PriorityMixRoughly) {
  GeneratorConfig c;
  c.pods = 100000;
  std::vector<Pod> pods = generate_trace(c);
  const auto zero = std::count_if(pods.begin(), pods.end(), [](const Pod& p) { return p.priority == 0; });
  EXPECT_NEAR(static_cast<double>(zero) / static_cast<double>(pods.size()), 0.70, 0.02);
}

TEST(GeneratorTest, AntiAffinityPercent) {
  GeneratorConfig c;
  c.pods = 10000;
  c.anti_affinity_percent = 20;
  std::vector<Pod> pods = generate_trace(c);
  const auto with = std::count_if(pods.begin(), pods.end(), [](const Pod& p) { return p.anti_affinity.has_value(); });
  EXPECT_NEAR(static_cast<double>(with) / static_cast<double>(pods.size()), 0.20, 0.02);
  for (const Pod& p : pods) {
    if (p.anti_affinity) {
      EXPECT_EQ(p.anti_affinity->topology_key, "hostname");
      EXPECT_EQ(p.labels.at("app"), "web");
    }
  }
}
