#include "ksim/histogram.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace ksim {

namespace {
constexpr std::uint64_t kSubCount = 16;
}

std::size_t LogHistogram::bucket_of(std::uint64_t value) {
  if (value < kSubCount) return static_cast<std::size_t>(value);
  const int msb = 63 - std::countl_zero(value);  // >= 4
  const int shift = msb - kSubBits;
  const std::uint64_t sub = (value >> shift) & (kSubCount - 1);
  return static_cast<std::size_t>(msb - kSubBits + 1) * kSubCount + sub;
}

std::uint64_t LogHistogram::midpoint_of(std::size_t bucket) {
  if (bucket < kSubCount) return bucket;
  const std::size_t group = bucket / kSubCount;  // >= 1
  const std::uint64_t sub = bucket % kSubCount;
  const int shift = static_cast<int>(group) - 1;
  const std::uint64_t low = (kSubCount + sub) << shift;
  const std::uint64_t width = std::uint64_t{1} << shift;
  return low + (width - 1) / 2;
}

void LogHistogram::record(std::uint64_t value) {
  ++counts_[bucket_of(value)];
  ++count_;
}

std::uint64_t LogHistogram::percentile(double p) const {
  if (count_ == 0) return 0;
  const double clamped = std::clamp(p, 0.0, 100.0);
  const auto rank = std::max<std::uint64_t>(
      1, static_cast<std::uint64_t>(std::ceil(clamped / 100.0 * static_cast<double>(count_))));
  std::uint64_t seen = 0;
  for (std::size_t b = 0; b < kBuckets; ++b) {
    seen += counts_[b];
    if (seen >= rank) return midpoint_of(b);
  }
  return midpoint_of(kBuckets - 1);
}

}  // namespace ksim
