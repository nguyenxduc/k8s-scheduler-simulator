#include "ksim/node_search.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace ksim {

namespace {

class LinearSearch final : public NodeSearch {
 public:
  explicit LinearSearch(const ClusterState& state) : state_(state) {}

  void update(NodeId) override {}  // reads state directly; nothing cached

  void for_each_fit(Resources req, const std::function<bool(NodeId)>& visit) const override {
    const NodeColumns& columns = state_.columns();
    for (NodeId n = 0; n < state_.node_count(); ++n) {
      if (columns.fits(n, req) && !visit(n)) return;
    }
  }

 private:
  const ClusterState& state_;
};

// Segment tree over node ids. Each tree node stores the max free CPU, memory and GPUs in its
// range, so a query skips any range where no node can have enough of one of them. On a busy cluster most ranges are skipped, which turns an O(n) scan into
// roughly O(log n) per hit. The maxima may come from different nodes, so a range can
// pass the check and still hold no node that fits all; leaves are therefore checked exactly.
class SegTreeSearch final : public NodeSearch {
 public:
  explicit SegTreeSearch(const ClusterState& state) : state_(state) { rebuild(capacity_for(state.node_count())); }

  void update(NodeId node) override {
    if (node >= capacity_) {
      rebuild(capacity_for(static_cast<std::size_t>(node) + 1));
      return;
    }
    std::size_t i = capacity_ + node;
    set_leaf(i, node);
    for (i /= 2; i >= 1; i /= 2) pull(i);
  }

  void for_each_fit(Resources req, const std::function<bool(NodeId)>& visit) const override {
    descend(1, req, visit);
  }

 private:
  static std::size_t capacity_for(std::size_t n) {
    std::size_t cap = 1;
    while (cap < n) cap *= 2;
    return cap;
  }

  void rebuild(std::size_t capacity) {
    capacity_ = capacity;
    cpu_.assign(2 * capacity_, -1);
    mem_.assign(2 * capacity_, -1);
    gpu_.assign(2 * capacity_, -1);
    for (NodeId n = 0; n < state_.node_count(); ++n) set_leaf(capacity_ + n, n);
    for (std::size_t i = capacity_ - 1; i >= 1; --i) pull(i);
  }

  void set_leaf(std::size_t i, NodeId node) {
    if (node < state_.node_count() && state_.columns().available[node] != 0) {
      const Resources f = state_.free(node);
      cpu_[i] = f.cpu_m;
      mem_[i] = f.mem_mib;
      gpu_[i] = f.gpu;
    } else {
      cpu_[i] = mem_[i] = gpu_[i] = -1;  // dead or not yet created: never matches
    }
  }

  void pull(std::size_t i) {
    cpu_[i] = std::max(cpu_[2 * i], cpu_[2 * i + 1]);
    mem_[i] = std::max(mem_[2 * i], mem_[2 * i + 1]);
    gpu_[i] = std::max(gpu_[2 * i], gpu_[2 * i + 1]);
  }

  // Returns false when the visitor asked to stop.
  bool descend(std::size_t i, Resources req, const std::function<bool(NodeId)>& visit) const {
    if (cpu_[i] < req.cpu_m || mem_[i] < req.mem_mib || gpu_[i] < req.gpu) return true;  // prune
    if (i >= capacity_) return visit(static_cast<NodeId>(i - capacity_));  // leaf: every dimension checked above
    return descend(2 * i, req, visit) && descend(2 * i + 1, req, visit);
  }

  const ClusterState& state_;
  std::size_t capacity_ = 1;
  std::vector<std::int64_t> cpu_;
  std::vector<std::int64_t> mem_;
  std::vector<std::int64_t> gpu_;
};

}  // namespace

std::unique_ptr<NodeSearch> make_node_search(std::string_view mode, const ClusterState& state) {
  if (mode == "linear") return std::make_unique<LinearSearch>(state);
  if (mode == "segtree") return std::make_unique<SegTreeSearch>(state);
  throw std::invalid_argument("unknown node search mode: " + std::string(mode));
}

}  // namespace ksim
