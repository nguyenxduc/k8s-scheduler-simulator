#include "ksim/node_search.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace ksim {

namespace {

bool available(const Node& n) { return n.alive && n.schedulable; }

class LinearSearch final : public NodeSearch {
 public:
  explicit LinearSearch(const ClusterState& state) : state_(state) {}

  void update(NodeId) override {}  // reads state directly; nothing cached

  void for_each_fit(Resources req, const std::function<bool(NodeId)>& visit) const override {
    for (NodeId n = 0; n < state_.node_count(); ++n) {
      if (available(state_.node(n)) && fits_in(req, state_.free(n)) && !visit(n)) return;
    }
  }

 private:
  const ClusterState& state_;
};

// Segment tree over node ids. Each tree node stores the max free CPU and the max free
// memory in its range, so a query skips any range where no node can have enough of either
// resource. On a busy cluster most ranges are skipped, which turns an O(n) scan into
// roughly O(log n) per hit. The two maxima may come from different nodes, so a range can
// pass the check and still hold no node that fits both; leaves are therefore checked exactly.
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
    for (NodeId n = 0; n < state_.node_count(); ++n) set_leaf(capacity_ + n, n);
    for (std::size_t i = capacity_ - 1; i >= 1; --i) pull(i);
  }

  void set_leaf(std::size_t i, NodeId node) {
    if (node < state_.node_count() && available(state_.node(node))) {
      const Resources f = state_.free(node);
      cpu_[i] = f.cpu_m;
      mem_[i] = f.mem_mib;
    } else {
      cpu_[i] = mem_[i] = -1;  // dead or not yet created: never matches
    }
  }

  void pull(std::size_t i) {
    cpu_[i] = std::max(cpu_[2 * i], cpu_[2 * i + 1]);
    mem_[i] = std::max(mem_[2 * i], mem_[2 * i + 1]);
  }

  // Returns false when the visitor asked to stop.
  bool descend(std::size_t i, Resources req, const std::function<bool(NodeId)>& visit) const {
    if (cpu_[i] < req.cpu_m || mem_[i] < req.mem_mib) return true;  // prune
    if (i >= capacity_) return visit(static_cast<NodeId>(i - capacity_));  // leaf: both dims checked above
    return descend(2 * i, req, visit) && descend(2 * i + 1, req, visit);
  }

  const ClusterState& state_;
  std::size_t capacity_ = 1;
  std::vector<std::int64_t> cpu_;
  std::vector<std::int64_t> mem_;
};

}  // namespace

std::unique_ptr<NodeSearch> make_node_search(std::string_view mode, const ClusterState& state) {
  if (mode == "linear") return std::make_unique<LinearSearch>(state);
  if (mode == "segtree") return std::make_unique<SegTreeSearch>(state);
  throw std::invalid_argument("unknown node search mode: " + std::string(mode));
}

}  // namespace ksim
