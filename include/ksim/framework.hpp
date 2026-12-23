#pragma once

#include "ksim/cluster_state.hpp"
#include "ksim/plugins.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ksim {

// Extension points of the scheduling cycle, after kube-scheduler's framework. Plugins are called
// from several threads at once on a state nobody changes meanwhile: keep them free of side effects.

class FilterPlugin {
 public:
  virtual ~FilterPlugin() = default;
  virtual std::string_view name() const = 0;
  // False when no node could fail this pod (say, it has no node selector): the plugin then sits
  // out the whole decision, like a PreFilter that returns Skip.
  virtual bool applies(const Pod&) const { return true; }
  virtual bool passes(const ClusterState& state, const Pod& pod, NodeId node) const = 0;
  // Why passes() is false, for people. Only explanations call it.
  virtual std::string reason(const ClusterState& state, const Pod& pod, NodeId node) const = 0;
  // True when evicting pods can turn a failure into a pass, so preemption may still try the node.
  virtual bool eviction_helps() const { return false; }
};

class ScorePlugin {
 public:
  virtual ~ScorePlugin() = default;
  virtual std::string_view name() const = 0;
  virtual bool applies(const Pod&) const { return true; }  // false: 0 on every node for this pod
  virtual std::int64_t score(const ClusterState& state, const Pod& pod, NodeId node) const = 0;  // 0..100
};

// The plugins of one scheduler, in the order they run.
class Framework {
 public:
  struct Weighted {
    std::unique_ptr<ScorePlugin> plugin;
    std::int64_t weight = 1;
  };

  // The plugins with a say on one pod, picked once per decision. Borrows from the framework.
  class ForPod {
   public:
    bool passes(const ClusterState& state, const Pod& pod, NodeId node) const {
      for (const FilterPlugin* f : filters_) {
        if (!f->passes(state, pod, node)) return false;
      }
      return true;
    }
    // Every filter eviction cannot help with passes: the nodes where preemption could work.
    bool worth_preempting(const ClusterState& state, const Pod& pod, NodeId node) const {
      for (const FilterPlugin* f : filters_) {
        if (!f->eviction_helps() && !f->passes(state, pod, node)) return false;
      }
      return true;
    }
    std::int64_t score(const ClusterState& state, const Pod& pod, NodeId node) const {
      std::int64_t total = 0;
      for (const auto& [plugin, weight] : scorers_) total += weight * plugin->score(state, pod, node);
      return total;
    }

   private:
    friend class Framework;
    std::vector<const FilterPlugin*> filters_;
    std::vector<std::pair<const ScorePlugin*, std::int64_t>> scorers_;
  };

  void add(std::unique_ptr<FilterPlugin> plugin) { filters_.push_back(std::move(plugin)); }
  void add(std::unique_ptr<ScorePlugin> plugin, std::int64_t weight) { scorers_.push_back({std::move(plugin), weight}); }

  ForPod for_pod(const Pod& pod) const;
  const std::vector<std::unique_ptr<FilterPlugin>>& filters() const { return filters_; }
  const std::vector<Weighted>& scorers() const { return scorers_; }

 private:
  std::vector<std::unique_ptr<FilterPlugin>> filters_;
  std::vector<Weighted> scorers_;
};

// NodeUnschedulable, NodeResourcesFit, NodeSelector, NodeAffinity, TaintToleration and
// PodAntiAffinity; LeastAllocated, MostAllocated, BalancedAllocation and NodeAffinity.
Framework default_framework(const ScoreWeights& weights = {});

}  // namespace ksim
