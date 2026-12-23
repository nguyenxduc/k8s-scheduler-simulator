#pragma once

#include "ksim/types.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ksim {

struct NodeRequirement {
  enum class Op { In, NotIn, Exists, DoesNotExist, Gt, Lt };
  std::string key;
  Op op = Op::Exists;
  std::vector<std::string> values;  // In, NotIn: at least one; Gt, Lt: one integer; else none

  friend bool operator==(const NodeRequirement&, const NodeRequirement&) = default;
};

using NodeTerm = std::vector<NodeRequirement>;  // every requirement must hold; an empty term matches nothing

struct PreferredNodeTerm {
  std::int32_t weight = 1;  // 1..100
  NodeTerm term;

  friend bool operator==(const PreferredNodeTerm&, const PreferredNodeTerm&) = default;
};

struct NodeAffinity {
  std::vector<NodeTerm> required;  // at least one must match; none listed: every node will do
  std::vector<PreferredNodeTerm> preferred;

  bool empty() const { return required.empty() && preferred.empty(); }
  friend bool operator==(const NodeAffinity&, const NodeAffinity&) = default;
};

bool term_matches(const NodeTerm& term, const Labels& labels);
bool required_affinity_matches(const NodeAffinity& affinity, const Labels& labels);
// Weight of the preferred terms that match, as a percentage of all of them; 0 when there are none.
std::int64_t preferred_affinity_score(const NodeAffinity& affinity, const Labels& labels);

// Throws InputError unless the requirement has the values its operator needs.
void check_requirement(const NodeRequirement& r, const std::string& where);
NodeRequirement::Op parse_node_op(std::string_view name, const std::string& where);  // InputError if unknown

// Text form, for the trace CSV and the web UI: terms joined by '|', requirements by '&', each
// requirement `key:Op` or `key:Op:v1/v2`. `weight@` in front makes a term preferred:
//   zone:In:a/b&gpu:Exists|80@disk:In:ssd
// "" is no affinity. parse throws InputError with `where` in front.
NodeAffinity parse_node_affinity(std::string_view text, const std::string& where);
std::string format_node_affinity(const NodeAffinity& affinity);

}  // namespace ksim
