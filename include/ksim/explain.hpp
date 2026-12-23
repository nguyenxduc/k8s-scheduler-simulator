#pragma once

#include "ksim/preemption.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ksim {

struct FilterResult {
  std::string plugin;
  bool passed = true;
  std::string reason;  // empty when passed
};

struct ScoreResult {
  std::string plugin;
  std::int64_t raw = 0;
  std::int64_t weight = 0;
  std::int64_t weighted = 0;
};

struct NodeExplanation {
  NodeId node = 0;
  std::vector<FilterResult> filters;  // every filter plugin, in the order they run
  bool feasible = false;
  bool scored = false;                // false when skipped by sample_percent or placement isn't kube-default
  bool sampled_out = false;           // kube-default, feasible, and skipped by sample_percent
  std::vector<ScoreResult> scores;    // kube-default and scored only; plugins with a say on this pod
  std::int64_t total = 0;
  std::string placement_note;         // first-fit / best-fit reason, else empty
};

struct Explanation {
  std::string strategy;
  std::vector<NodeExplanation> nodes;        // ascending node id, alive nodes only
  std::optional<NodeId> chosen;
  std::optional<PreemptionPlan> preemption;  // set when chosen came from preemption
  std::string failure;                       // set when nothing was chosen
};

}  // namespace ksim
