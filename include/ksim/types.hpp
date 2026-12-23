#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>

namespace ksim {

using SimTime = std::int64_t;  // simulated milliseconds
using NodeId = std::uint32_t;  // dense index into ClusterState's node vector, never reused
using PodId = std::uint32_t;   // dense index into ClusterState's pod vector

// Input caps, checked when files are parsed. Far past any real cluster (4.3 million cores,
// 4 PiB of memory, 35 years), and small enough that sums over billions of pods and sums of
// times cannot overflow int64.
inline constexpr std::int64_t kMaxResource = std::int64_t{1} << 32;
inline constexpr SimTime kMaxTimeMs = SimTime{1} << 41;

// Integer resources only: floating point would make placement decisions depend on
// rounding, which breaks determinism across compilers and platforms.
struct Resources {
  std::int64_t cpu_m = 0;    // millicores
  std::int64_t mem_mib = 0;  // MiB
  std::int64_t gpu = 0;      // whole devices (nvidia.com/gpu)

  friend bool operator==(const Resources&, const Resources&) = default;
};

inline Resources operator+(Resources a, Resources b) {
  return {a.cpu_m + b.cpu_m, a.mem_mib + b.mem_mib, a.gpu + b.gpu};
}
inline Resources operator-(Resources a, Resources b) {
  return {a.cpu_m - b.cpu_m, a.mem_mib - b.mem_mib, a.gpu - b.gpu};
}
inline Resources& operator+=(Resources& a, Resources b) { return a = a + b; }
inline Resources& operator-=(Resources& a, Resources b) { return a = a - b; }

// True when `need` fits in `available` in every dimension.
inline bool fits_in(Resources need, Resources available) {
  return need.cpu_m <= available.cpu_m && need.mem_mib <= available.mem_mib && need.gpu <= available.gpu;
}

// The larger amount in each dimension on its own.
inline Resources max_each(Resources a, Resources b) {
  return {std::max(a.cpu_m, b.cpu_m), std::max(a.mem_mib, b.mem_mib), std::max(a.gpu, b.gpu)};
}

struct KeyValue {
  std::string key;
  std::string value;

  friend bool operator==(const KeyValue&, const KeyValue&) = default;
};

// std::map rather than unordered_map: iteration order is part of the output (CSV, JSON),
// so it must be deterministic.
using Labels = std::map<std::string, std::string>;

}  // namespace ksim
