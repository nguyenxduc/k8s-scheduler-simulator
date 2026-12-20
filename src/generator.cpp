#include "ksim/generator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <stdexcept>
#include <string>

namespace ksim {

namespace {

// <random> distributions are implementation-defined (libstdc++, libc++ and MSVC give
// different numbers for the same seed). Mapping raw mt19937_64 output ourselves keeps
// traces identical across compilers.
double uniform01(std::mt19937_64& rng) { return static_cast<double>(rng() >> 11) * 0x1.0p-53; }

template <std::size_t N>
std::size_t weighted_index(std::mt19937_64& rng, const std::array<std::uint64_t, N>& weights) {
  std::uint64_t total = 0;
  for (auto w : weights) total += w;
  std::uint64_t pick = rng() % total;  // modulo bias is negligible for totals of ~100
  for (std::size_t i = 0; i < N; ++i) {
    if (pick < weights[i]) return i;
    pick -= weights[i];
  }
  return N - 1;
}

SimTime exponential_ms(std::mt19937_64& rng, double mean) {
  return std::llround(-mean * std::log(1.0 - uniform01(rng)));
}

constexpr std::array<Resources, 5> kShapes = {{{250, 512}, {500, 1024}, {1000, 2048}, {2000, 4096}, {4000, 8192}}};
constexpr std::array<std::uint64_t, 5> kShapeWeights = {30, 30, 20, 15, 5};
constexpr std::array<std::int32_t, 3> kPriorities = {0, 100, 1000};
constexpr std::array<std::uint64_t, 3> kPriorityWeights = {70, 20, 10};

}  // namespace

std::vector<Pod> generate_trace(const GeneratorConfig& config) {
  if (config.rate_per_s <= 0) throw std::invalid_argument("rate_per_s must be positive");
  if (config.mean_duration_ms <= 0) throw std::invalid_argument("mean_duration_ms must be positive");
  // A sample is at most ~37 means (-ln of the smallest uniform01 step), so this keeps every
  // duration within what a trace may hold.
  if (config.mean_duration_ms > kMaxTimeMs / 64) {
    throw std::invalid_argument("mean_duration_ms must be at most " + std::to_string(kMaxTimeMs / 64));
  }
  if (config.anti_affinity_percent < 0 || config.anti_affinity_percent > 100) {
    throw std::invalid_argument("anti_affinity_percent must be 0..100");
  }
  std::mt19937_64 rng(config.seed);
  const double mean_gap_ms = 1000.0 / static_cast<double>(config.rate_per_s);
  std::vector<Pod> pods;
  pods.reserve(config.pods);
  SimTime now = 0;
  for (std::uint64_t i = 0; i < config.pods; ++i) {
    now += exponential_ms(rng, mean_gap_ms);
    if (now > kMaxTimeMs) throw std::invalid_argument("arrivals would pass " + std::to_string(kMaxTimeMs) + " ms; raise the rate or generate fewer pods");
    Pod p;
    p.arrival_ms = now;
    p.duration_ms = std::max<SimTime>(1, exponential_ms(rng, static_cast<double>(config.mean_duration_ms)));
    p.requests = kShapes[weighted_index(rng, kShapeWeights)];
    p.priority = kPriorities[weighted_index(rng, kPriorityWeights)];
    if (static_cast<std::int64_t>(rng() % 100) < config.anti_affinity_percent) {
      p.labels = {{"app", "web"}};
      p.anti_affinity = AntiAffinity{"hostname", {"app", "web"}};
    }
    pods.push_back(std::move(p));
  }
  return pods;
}

}  // namespace ksim
