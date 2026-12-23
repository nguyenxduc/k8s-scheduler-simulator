#include "ksim/framework.hpp"

#include <utility>

namespace ksim {
namespace {

std::string res_text(Resources r, bool with_gpu) {
  std::string s = std::to_string(r.cpu_m) + "m CPU / " + std::to_string(r.mem_mib) + "Mi";
  return with_gpu ? s + " / " + std::to_string(r.gpu) + " GPU" : s;
}

struct NodeUnschedulable final : FilterPlugin {
  std::string_view name() const override { return "NodeUnschedulable"; }
  bool passes(const ClusterState& s, const Pod& p, NodeId n) const override { return filter_node_unschedulable(s, p, n); }
  std::string reason(const ClusterState&, const Pod&, NodeId) const override { return "node is cordoned"; }
};

struct NodeResourcesFit final : FilterPlugin {
  std::string_view name() const override { return "NodeResourcesFit"; }
  bool eviction_helps() const override { return true; }
  bool passes(const ClusterState& s, const Pod& p, NodeId n) const override { return filter_resources_fit(s, p, n); }
  std::string reason(const ClusterState& s, const Pod& p, NodeId n) const override {
    if (s.columns().pod_slots[n] <= 0) return "node already runs its maximum of " + std::to_string(s.node(n).max_pods) + " pods";
    const bool gpu = p.requests.gpu > 0;
    return "needs " + res_text(p.requests, gpu) + ", free " + res_text(s.free(n), gpu);
  }
};

struct NodeSelector final : FilterPlugin {
  std::string_view name() const override { return "NodeSelector"; }
  bool applies(const Pod& p) const override { return !p.node_selector.empty(); }
  bool passes(const ClusterState& s, const Pod& p, NodeId n) const override { return filter_node_selector(s, p, n); }
  std::string reason(const ClusterState& s, const Pod& p, NodeId n) const override {
    const auto missing = first_missing_label(s, p, n);
    return missing ? "label " + missing->key + "=" + missing->value + " missing" : "";
  }
};

struct NodeAffinityFilter final : FilterPlugin {
  std::string_view name() const override { return "NodeAffinity"; }
  bool applies(const Pod& p) const override { return !p.node_affinity.required.empty(); }
  bool passes(const ClusterState& s, const Pod& p, NodeId n) const override {
    return required_affinity_matches(p.node_affinity, s.node(n).labels);
  }
  std::string reason(const ClusterState&, const Pod& p, NodeId) const override {
    return "no required term matches: " + format_node_affinity({p.node_affinity.required, {}});
  }
};

struct TaintToleration final : FilterPlugin {
  std::string_view name() const override { return "TaintToleration"; }
  bool passes(const ClusterState& s, const Pod& p, NodeId n) const override { return filter_taint_toleration(s, p, n); }
  std::string reason(const ClusterState& s, const Pod& p, NodeId n) const override {
    const auto taint = first_untolerated_taint(s, p, n);
    return taint ? "taint " + taint->key + "=" + taint->value + " not tolerated" : "";
  }
};

struct PodAntiAffinity final : FilterPlugin {
  std::string_view name() const override { return "PodAntiAffinity"; }
  bool applies(const Pod& p) const override { return p.anti_affinity.has_value(); }
  bool passes(const ClusterState& s, const Pod& p, NodeId n) const override { return filter_pod_anti_affinity(s, p, n); }
  std::string reason(const ClusterState& s, const Pod& p, NodeId n) const override {
    const AntiAffinity& t = *p.anti_affinity;
    return "pod with " + t.match.key + "=" + t.match.value + " already in " + t.topology_key + " " + s.topology_value(n, t.topology_key);
  }
};

struct LeastAllocated final : ScorePlugin {
  std::string_view name() const override { return "LeastAllocated"; }
  std::int64_t score(const ClusterState& s, const Pod& p, NodeId n) const override { return score_least_allocated(s, p, n); }
};

struct MostAllocated final : ScorePlugin {
  std::string_view name() const override { return "MostAllocated"; }
  std::int64_t score(const ClusterState& s, const Pod& p, NodeId n) const override { return score_most_allocated(s, p, n); }
};

struct BalancedAllocation final : ScorePlugin {
  std::string_view name() const override { return "BalancedAllocation"; }
  std::int64_t score(const ClusterState& s, const Pod& p, NodeId n) const override { return score_balanced_allocation(s, p, n); }
};

// kube-scheduler divides by the best node's matched weight, which needs a second pass over every
// node; dividing by the pod's total weight ranks nodes the same way and keeps one pass.
struct NodeAffinityScore final : ScorePlugin {
  std::string_view name() const override { return "NodeAffinity"; }
  bool applies(const Pod& p) const override { return !p.node_affinity.preferred.empty(); }
  std::int64_t score(const ClusterState& s, const Pod& p, NodeId n) const override {
    return preferred_affinity_score(p.node_affinity, s.node(n).labels);
  }
};

}  // namespace

Framework::ForPod Framework::for_pod(const Pod& pod) const {
  ForPod out;
  out.filters_.reserve(filters_.size());
  out.scorers_.reserve(scorers_.size());
  for (const auto& f : filters_) {
    if (f->applies(pod)) out.filters_.push_back(f.get());
  }
  for (const Weighted& s : scorers_) {
    if (s.weight != 0 && s.plugin->applies(pod)) out.scorers_.emplace_back(s.plugin.get(), s.weight);
  }
  return out;
}

Framework default_framework(const ScoreWeights& w) {
  Framework f;
  f.add(std::make_unique<NodeUnschedulable>());  // cheapest first
  f.add(std::make_unique<NodeResourcesFit>());
  f.add(std::make_unique<NodeSelector>());
  f.add(std::make_unique<NodeAffinityFilter>());
  f.add(std::make_unique<TaintToleration>());
  f.add(std::make_unique<PodAntiAffinity>());
  f.add(std::make_unique<LeastAllocated>(), w.least_allocated);
  f.add(std::make_unique<MostAllocated>(), w.most_allocated);
  f.add(std::make_unique<BalancedAllocation>(), w.balanced_allocation);
  f.add(std::make_unique<NodeAffinityScore>(), w.node_affinity);
  return f;
}

}  // namespace ksim
