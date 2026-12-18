#pragma once

#include <array>
#include <cstdint>

namespace ksim {

// Log-bucket (HDR-style) histogram. Values below 16 are exact; above that, each power of
// two is split into 16 linear sub-buckets, so a bucket is at most 1/16 of its values wide
// (about 6% relative error, about 3% using the midpoint). Memory is a fixed 1024 counters,
// however many values are recorded: storing every scheduling latency for a 1M-pod run
// and sorting it would cost megabytes and a sort.
class LogHistogram {
 public:
  void record(std::uint64_t value);
  // Nearest-rank percentile, p in [0, 100]. Returns 0 when empty.
  std::uint64_t percentile(double p) const;
  std::uint64_t count() const { return count_; }

 private:
  static constexpr int kSubBits = 4;
  static constexpr std::size_t kBuckets = 64 << kSubBits;
  static std::size_t bucket_of(std::uint64_t value);
  static std::uint64_t midpoint_of(std::size_t bucket);

  std::array<std::uint64_t, kBuckets> counts_{};
  std::uint64_t count_ = 0;
};

}  // namespace ksim
