#include "ksim/node_affinity.hpp"

#include "ksim/config.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <utility>

namespace ksim {
namespace {

using Op = NodeRequirement::Op;

constexpr std::pair<std::string_view, Op> kOps[] = {{"In", Op::In},         {"NotIn", Op::NotIn},
                                                    {"Exists", Op::Exists}, {"DoesNotExist", Op::DoesNotExist},
                                                    {"Gt", Op::Gt},         {"Lt", Op::Lt}};

std::optional<std::int64_t> to_int(std::string_view s) {
  std::int64_t v = 0;
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
  return v;
}

bool holds(const NodeRequirement& r, const Labels& labels) {
  const auto it = labels.find(r.key);
  const bool present = it != labels.end();
  const auto listed = [&] { return std::find(r.values.begin(), r.values.end(), it->second) != r.values.end(); };
  switch (r.op) {
    case Op::In: return present && listed();
    case Op::NotIn: return !present || !listed();  // as Kubernetes: an absent label is "not in"
    case Op::Exists: return present;
    case Op::DoesNotExist: return !present;
    case Op::Gt:
    case Op::Lt: break;
  }
  if (!present || r.values.empty()) return false;
  const auto have = to_int(it->second), want = to_int(r.values[0]);
  return have && want && (r.op == Op::Gt ? *have > *want : *have < *want);
}

// Calls f on each part of `text` between separators; an empty text is one empty part.
template <class F>
void for_each_part(std::string_view text, char sep, F f) {
  while (true) {
    const std::size_t pos = text.find(sep);
    f(text.substr(0, pos));
    if (pos == std::string_view::npos) return;
    text.remove_prefix(pos + 1);
  }
}

}  // namespace

bool term_matches(const NodeTerm& term, const Labels& labels) {
  return !term.empty() && std::all_of(term.begin(), term.end(), [&](const NodeRequirement& r) { return holds(r, labels); });
}

bool required_affinity_matches(const NodeAffinity& a, const Labels& labels) {
  return a.required.empty() ||
         std::any_of(a.required.begin(), a.required.end(), [&](const NodeTerm& t) { return term_matches(t, labels); });
}

std::int64_t preferred_affinity_score(const NodeAffinity& a, const Labels& labels) {
  std::int64_t matched = 0, all = 0;
  for (const PreferredNodeTerm& p : a.preferred) {
    all += p.weight;
    if (term_matches(p.term, labels)) matched += p.weight;
  }
  return all == 0 ? 0 : matched * 100 / all;
}

Op parse_node_op(std::string_view name, const std::string& where) {
  for (const auto& [text, op] : kOps) {
    if (text == name) return op;
  }
  throw InputError(where + "unknown node affinity operator '" + std::string(name) + "'");
}

void check_requirement(const NodeRequirement& r, const std::string& where) {
  const auto bad = [&](const char* why) { throw InputError(where + "node affinity on '" + r.key + "' " + why); };
  if (r.key.empty()) throw InputError(where + "node affinity needs a label key");
  switch (r.op) {
    case Op::In:
    case Op::NotIn:
      if (r.values.empty()) bad("needs at least one value");
      break;
    case Op::Exists:
    case Op::DoesNotExist:
      if (!r.values.empty()) bad("takes no value with this operator");
      break;
    case Op::Gt:
    case Op::Lt:
      if (r.values.size() != 1 || !to_int(r.values[0])) bad("needs one integer value");
      break;
  }
}

NodeAffinity parse_node_affinity(std::string_view text, const std::string& where) {
  NodeAffinity out;
  if (text.empty()) return out;
  for_each_part(text, '|', [&](std::string_view part) {
    std::optional<std::int64_t> weight;
    if (const std::size_t at = part.find('@'); at != std::string_view::npos) {
      weight = to_int(part.substr(0, at));
      if (!weight || *weight < 1 || *weight > 100) throw InputError(where + "node affinity weight must be 1 to 100");
      part.remove_prefix(at + 1);
    }
    NodeTerm term;
    for_each_part(part, '&', [&](std::string_view req) {
      const std::size_t colon = req.find(':');
      if (colon == std::string_view::npos) {
        throw InputError(where + "node affinity must be key:Op or key:Op:v1/v2, got '" + std::string(req) + "'");
      }
      NodeRequirement r;
      r.key = std::string(req.substr(0, colon));
      req.remove_prefix(colon + 1);
      const std::size_t values = req.find(':');
      r.op = parse_node_op(req.substr(0, values), where);
      if (values != std::string_view::npos) {
        for_each_part(req.substr(values + 1), '/', [&](std::string_view v) { r.values.emplace_back(v); });
      }
      check_requirement(r, where);
      term.push_back(std::move(r));
    });
    if (weight) {
      out.preferred.push_back({static_cast<std::int32_t>(*weight), std::move(term)});
    } else {
      out.required.push_back(std::move(term));
    }
  });
  return out;
}

std::string format_node_affinity(const NodeAffinity& a) {
  std::string out;
  const auto add = [&](const NodeTerm& term, std::int32_t weight) {
    if (!out.empty()) out += '|';
    if (weight != 0) out += std::to_string(weight) + '@';
    for (std::size_t i = 0; i < term.size(); ++i) {
      if (i != 0) out += '&';
      out += term[i].key + ':';
      out += std::find_if(std::begin(kOps), std::end(kOps), [&](const auto& o) { return o.second == term[i].op; })->first;
      for (std::size_t v = 0; v < term[i].values.size(); ++v) out += (v == 0 ? ':' : '/') + term[i].values[v];
    }
  };
  for (const NodeTerm& t : a.required) add(t, 0);
  for (const PreferredNodeTerm& p : a.preferred) add(p.term, p.weight);
  return out;
}

}  // namespace ksim
