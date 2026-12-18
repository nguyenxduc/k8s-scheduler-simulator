#pragma once

#include "ksim/model.hpp"

#include <vector>

namespace ksim {

struct GeneratorConfig {
  std::uint64_t pods = 1000;
  std::uint64_t seed = 42;
  std::int64_t rate_per_s = 50;            // mean Poisson arrival rate
  SimTime mean_duration_ms = 300000;       // exponential pod runtimes
  std::int64_t anti_affinity_percent = 0;  // share of pods labelled app=web with hostname anti-affinity
};

// Seeded synthetic workload: Poisson arrivals, exponential durations, a fixed menu of pod
// shapes and priority classes. Same config -> same trace.
std::vector<Pod> generate_trace(const GeneratorConfig& config);

}  // namespace ksim
