#include "ksim/kube_mapping.hpp"

#include "ksim/config.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ksim {
namespace {

using json = nlohmann::json;

[[noreturn]] void bad(std::string_view q, const char* why) {
  throw InputError("invalid quantity '" + std::string(q) + "': " + why);
}

// Exact: value = D * 10^e * 2^s for a decimal digit string D of any length (Kubernetes keeps
// arbitrary precision). Multiplications first, divisions last, on the digit string, so the
// rounding sees every digit.
std::int64_t scale(std::string_view q, bool mem, bool round_up) {
  std::size_t i = 0;
  if (i < q.size() && q[i] == '+') ++i;  // a '-' is not a number: requests cannot be negative
  std::string d;
  std::int64_t e = 0;
  int s = 0;
  bool any = false, frac = false;
  for (; i < q.size(); ++i) {
    const char c = q[i];
    if (c == '.' && !frac) { frac = true; continue; }
    if (c < '0' || c > '9') break;
    any = true;
    d.push_back(c);
    if (frac) --e;
  }
  if (!any) bad(q, "not a number");
  const std::string_view suf = q.substr(i);
  static constexpr std::pair<std::string_view, std::pair<int, int>> kSuffix[] = {
      {"n", {-9, 0}}, {"u", {-6, 0}}, {"m", {-3, 0}}, {"k", {3, 0}},   {"M", {6, 0}},   {"G", {9, 0}},
      {"T", {12, 0}}, {"P", {15, 0}}, {"E", {18, 0}}, {"Ki", {0, 10}}, {"Mi", {0, 20}}, {"Gi", {0, 30}},
      {"Ti", {0, 40}}, {"Pi", {0, 50}}, {"Ei", {0, 60}}};
  const auto known = std::find_if(std::begin(kSuffix), std::end(kSuffix), [&](const auto& m) { return m.first == suf; });
  if (known != std::end(kSuffix)) {
    e += known->second.first;
    s = known->second.second;
  } else if (suf.size() > 1 && (suf[0] == 'e' || suf[0] == 'E')) {
    std::size_t j = 1;
    const bool neg = suf[j] == '-';
    if (neg || suf[j] == '+') ++j;
    if (j == suf.size()) bad(q, "bad exponent");
    std::int64_t x = 0;
    for (; j < suf.size(); ++j) {
      if (suf[j] < '0' || suf[j] > '9') bad(q, "bad exponent");
      x = std::min<std::int64_t>(x * 10 + (suf[j] - '0'), 1'000'000'000);  // saturates; out of range anyway
    }
    e += neg ? -x : x;
  } else if (!suf.empty()) {
    bad(q, "unknown suffix");
  }
  if (!mem) e += 3;  // cores -> millicores
  if (mem) s -= 20;  // bytes -> MiB

  d.erase(0, d.find_first_not_of('0'));
  if (d.empty()) return 0;
  // The result is at most 2^32 and the divisions below shrink by at most 2^20 more than
  // the digits drop, so a longer integer part is out of range.
  if (static_cast<std::int64_t>(d.size()) + e > 40) bad(q, "too large");
  if (e > 0) d.append(static_cast<std::size_t>(e), '0');
  if (s > 0) {  // times 2^s (s <= 60, CPU Ei): carry < 2^s, so digit * 2^s + carry < 10 * 2^60 < 2^64
    std::uint64_t carry = 0;
    for (auto it = d.rbegin(); it != d.rend(); ++it) {
      const std::uint64_t v = static_cast<std::uint64_t>(*it - '0') * (std::uint64_t{1} << s) + carry;
      *it = static_cast<char>('0' + v % 10);
      carry = v / 10;
    }
    for (; carry != 0; carry /= 10) d.insert(d.begin(), static_cast<char>('0' + carry % 10));
  }
  bool inexact = false;
  if (e < 0) {  // divide by 10^-e: drop digits
    const std::size_t drop = std::min(d.size(), static_cast<std::size_t>(-e));
    inexact = d.find_first_not_of('0', d.size() - drop) != std::string::npos;
    d.resize(d.size() - drop);
  }
  if (s < 0) {  // divide by 2^-s (s >= -20): long division
    std::uint64_t rem = 0;
    for (char& c : d) {
      rem = rem * 10 + static_cast<std::uint64_t>(c - '0');
      c = static_cast<char>('0' + (rem >> -s));
      rem &= (std::uint64_t{1} << -s) - 1;
    }
    inexact = inexact || rem != 0;
  }
  d.erase(0, d.find_first_not_of('0'));
  if (d.size() > 18) bad(q, "too large");
  std::uint64_t n = 0;
  for (char c : d) n = n * 10 + static_cast<std::uint64_t>(c - '0');
  if (round_up && inexact) ++n;
  if (n > static_cast<std::uint64_t>(kMaxResource)) bad(q, "too large");
  return static_cast<std::int64_t>(n);
}

Resources parse_resources(const json& r, bool round_up) {
  Resources out;
  if (!r.is_object()) return out;
  const auto get = [&](const char* k) -> const std::string* {
    const auto it = r.find(k);
    if (it == r.end()) return nullptr;
    if (!it->is_string()) throw InputError(std::string("resource ") + k + " must be a string");
    return &it->get_ref<const std::string&>();
  };
  if (const auto* c = get("cpu")) out.cpu_m = parse_cpu_millis(*c);
  if (const auto* m = get("memory")) out.mem_mib = parse_mem_mib(*m, round_up);
  if (const auto* g = get("nvidia.com/gpu")) {
    const std::int64_t millis = parse_cpu_millis(*g);
    if (millis % 1000 != 0) throw InputError("resource nvidia.com/gpu must be a whole number, got '" + *g + "'");
    out.gpu = millis / 1000;
  }
  return out;
}

// Field accessors: absent or null is empty; any other wrong type is an InputError, so a
// malformed object is refused rather than read as zero or empty.
Labels string_map(const json& j) {
  Labels out;
  for (const auto& [k, v] : j.items()) {
    if (!v.is_string()) throw InputError("label '" + k + "' must have a string value");
    out[k] = v.get<std::string>();
  }
  return out;
}

std::string str(const json& o, const char* k) {
  const auto it = o.find(k);
  if (it == o.end() || it->is_null()) return "";
  if (!it->is_string()) throw InputError(std::string("field '") + k + "' must be a string");
  return it->get<std::string>();
}

const json& sub(const json& o, const char* k) {
  static const json empty = json::object();
  const auto it = o.find(k);
  if (it == o.end() || it->is_null()) return empty;
  if (!it->is_object()) throw InputError(std::string("field '") + k + "' must be an object");
  return *it;
}

// An array of objects.
const json& objects(const json& o, const char* k) {
  static const json empty = json::array();
  const auto it = o.find(k);
  if (it == o.end() || it->is_null()) return empty;
  if (!it->is_array()) throw InputError(std::string("field '") + k + "' must be an array");
  for (const json& e : *it) {
    if (!e.is_object()) throw InputError(std::string("field '") + k + "' must hold objects");
  }
  return *it;
}

// kube-scheduler filters on NoSchedule and NoExecute taints, and a toleration with an effect
// matches only taints with that effect. The engine matches key and value only, so a NoExecute
// taint carries its effect in the key; a NoSchedule one keeps the plain key.
constexpr const char* kNoExecute = ":NoExecute";

constexpr const char* kRequired = "requiredDuringSchedulingIgnoredDuringExecution";
constexpr const char* kPreferred = "preferredDuringSchedulingIgnoredDuringExecution";

void map_affinity(const json& aff, KubePod& out) {
  const auto refuse = [&](const std::string& rule) {
    out.ignored.push_back(rule);
    out.unsupported.push_back(rule);
  };
  if (const auto& na = sub(aff, "nodeAffinity"); !na.empty()) {
    const auto term = [&](const json& t) {
      NodeTerm reqs;
      for (const json& e : objects(t, "matchExpressions")) {
        NodeRequirement r{str(e, "key"), parse_node_op(str(e, "operator"), "pod " + out.name + ": "), {}};
        if (const auto v = e.find("values"); v != e.end() && !v->is_null()) r.values = v->get<std::vector<std::string>>();
        check_requirement(r, "pod " + out.name + ": ");
        reqs.push_back(std::move(r));
      }
      return reqs;
    };
    if (na.contains(kRequired)) {
      const json& terms = objects(sub(na, kRequired), "nodeSelectorTerms");
      const bool by_field = std::any_of(terms.begin(), terms.end(), [](const json& t) { return !objects(t, "matchFields").empty(); });
      if (terms.empty() || by_field) {
        refuse(by_field ? "nodeAffinity matchFields" : "nodeAffinity");
      } else {
        for (const json& t : terms) out.pod.node_affinity.required.push_back(term(t));
      }
    }
    for (const json& p : objects(na, kPreferred)) {
      PreferredNodeTerm t{p.value("weight", 1), term(sub(p, "preference"))};
      if (t.weight < 1 || t.weight > 100) throw InputError("preferred nodeAffinity weight must be 1 to 100");
      if (!t.term.empty()) out.pod.node_affinity.preferred.push_back(std::move(t));  // an empty one is a no-op
    }
  }
  if (const auto& pa = sub(aff, "podAffinity"); !pa.empty()) {
    if (pa.contains(kRequired)) refuse("podAffinity");
    if (pa.contains(kPreferred)) out.ignored.push_back("preferredDuringScheduling podAffinity");
  }
  const auto& anti = sub(aff, "podAntiAffinity");
  if (anti.contains(kPreferred)) out.ignored.push_back("preferredDuringScheduling podAntiAffinity");
  if (!anti.contains(kRequired)) return;
  const auto& terms = objects(anti, kRequired);
  const std::string desc = "podAntiAffinity: " + std::to_string(terms.size()) + (terms.size() == 1 ? " term" : " terms");
  if (terms.size() != 1) {
    if (!terms.empty()) refuse(desc);
    return;
  }
  const auto& t = terms[0];
  const std::string key = str(t, "topologyKey");
  const auto& sel = sub(t, "labelSelector");
  const auto& ml = sub(sel, "matchLabels");
  const bool simple = ml.is_object() && ml.size() == 1 && !sel.contains("matchExpressions") && !t.contains("namespaces") &&
                      !t.contains("namespaceSelector") &&
                      (key == "kubernetes.io/hostname" || key == "topology.kubernetes.io/zone");
  if (!simple) {
    refuse(desc);
    return;
  }
  out.pod.anti_affinity =
      AntiAffinity{key == "kubernetes.io/hostname" ? "hostname" : "zone", {ml.begin().key(), ml.begin()->get<std::string>()}};
}

// Hard rules outside `affinity` that the engine has no notion of.
void find_unsupported(const json& spec, KubePod& out) {
  const auto refuse = [&](std::string rule) {
    if (std::find(out.unsupported.begin(), out.unsupported.end(), rule) == out.unsupported.end()) out.unsupported.push_back(std::move(rule));
  };
  for (const char* list : {"containers", "initContainers"}) {
    for (const json& c : objects(spec, list)) {
      for (const auto& [name, amount] : sub(sub(c, "resources"), "requests").items()) {
        if (name != "cpu" && name != "memory" && name != "nvidia.com/gpu") refuse("resource " + name);
      }
      for (const json& port : objects(c, "ports")) {
        if (port.value("hostPort", 0) != 0) refuse("hostPort");
      }
    }
  }
  if (!sub(spec, "resources").empty()) refuse("pod-level resources");
  for (const json& c : objects(spec, "topologySpreadConstraints")) {
    if (str(c, "whenUnsatisfiable") != "ScheduleAnyway") refuse("topologySpreadConstraints");
  }
  for (const json& v : objects(spec, "volumes")) {
    if (v.contains("persistentVolumeClaim") || v.contains("ephemeral")) refuse("volume claims");
  }
  for (const json& t : objects(spec, "tolerations")) {
    const std::string op = str(t, "operator"), effect = str(t, "effect");
    if (!op.empty() && op != "Equal" && op != "Exists") refuse("toleration operator " + op);
    // map_pod widens this one to both effects.
    if (str(t, "key").empty() && (effect == "NoSchedule" || effect == "NoExecute")) refuse("toleration of every " + effect + " taint");
  }
  if (!objects(spec, "schedulingGates").empty()) refuse("schedulingGates");
  if (!objects(spec, "resourceClaims").empty()) refuse("resourceClaims");
}

template <class F>
auto wrap(F&& f) {
  try {
    return f();
  } catch (const json::exception& e) {
    const std::string what = e.what();  // drop the library's "[json.exception.type_error.302] " prefix
    throw InputError("malformed Kubernetes object: " + what.substr(what.find("] ") == std::string::npos ? 0 : what.find("] ") + 2));
  }
}

}  // namespace

std::int64_t parse_cpu_millis(std::string_view q) { return scale(q, false, true); }
std::int64_t parse_mem_mib(std::string_view q, bool round_up) { return scale(q, true, round_up); }

KubeNode map_node(const json& obj) {
  return wrap([&] {
    if (!obj.is_object()) throw InputError("node must be a JSON object");
    const auto& meta = sub(obj, "metadata");
    KubeNode n;
    n.uid = str(meta, "uid");
    n.spec.name = str(meta, "name");
    if (n.spec.name.empty()) throw InputError("node without metadata.name");
    n.spec.labels = string_map(sub(meta, "labels"));
    if (const auto z = n.spec.labels.find("topology.kubernetes.io/zone"); z != n.spec.labels.end())
      n.spec.labels["zone"] = z->second;
    const auto& allocatable = sub(sub(obj, "status"), "allocatable");
    n.spec.allocatable = parse_resources(allocatable, false);
    if (const std::string pods = str(allocatable, "pods"); !pods.empty()) n.spec.max_pods = parse_cpu_millis(pods) / 1000;
    const auto& spec = sub(obj, "spec");
    n.spec.schedulable = !spec.value("unschedulable", false);
    for (const auto& t : objects(spec, "taints")) {
      const std::string effect = str(t, "effect");
      if (effect == "NoSchedule") n.spec.taints.push_back({str(t, "key"), str(t, "value")});
      if (effect == "NoExecute") n.spec.taints.push_back({str(t, "key") + kNoExecute, str(t, "value")});
    }
    return n;
  });
}

KubePod map_pod(const json& obj) {
  return wrap([&] {
    if (!obj.is_object()) throw InputError("pod must be a JSON object");
    const auto& meta = sub(obj, "metadata");
    const auto& spec = sub(obj, "spec");
    KubePod p;
    p.uid = str(meta, "uid");
    p.name = str(meta, "name");
    p.ns = str(meta, "namespace");
    if (p.name.empty()) throw InputError("pod without metadata.name");
    p.phase = sub(obj, "status").value("phase", "Pending");
    if (const std::string nn = str(spec, "nodeName"); !nn.empty()) p.node_name = nn;
    p.scheduler_name = str(spec, "schedulerName");
    p.deleting = !str(meta, "deletionTimestamp").empty();
    p.pod.labels = string_map(sub(meta, "labels"));
    p.pod.node_selector = string_map(sub(spec, "nodeSelector"));
    if (const auto it = spec.find("priority"); it != spec.end() && !it->is_null()) {
      // Same checks as config.cpp: nlohmann would wrap uint64 and truncate floats silently.
      const bool fits = it->is_number_unsigned()  ? std::in_range<std::int32_t>(it->get<std::uint64_t>())
                        : it->is_number_integer() ? std::in_range<std::int32_t>(it->get<std::int64_t>())
                                                  : false;
      if (!fits) throw InputError("pod priority must be an integer in int32 range");
      p.pod.priority = it->get<std::int32_t>();
    }

    // As Kubernetes: native sidecars (init containers with restartPolicy Always) keep running, so
    // they add to the containers' sum and to every init container that starts after them.
    Resources sum, init_max, sidecars;
    for (const auto& c : objects(spec, "containers")) sum += parse_resources(sub(sub(c, "resources"), "requests"), true);
    for (const auto& c : objects(spec, "initContainers")) {
      Resources r = parse_resources(sub(sub(c, "resources"), "requests"), true);
      if (str(c, "restartPolicy") == "Always") {
        sum += r;
        sidecars += r;
        r = sidecars;
      } else {
        r += sidecars;
      }
      init_max = max_each(init_max, r);
    }
    p.pod.requests = max_each(sum, init_max);
    p.pod.requests += parse_resources(sub(spec, "overhead"), true);  // the RuntimeClass's own cost

    for (const auto& t : objects(spec, "tolerations")) {
      const std::string key = str(t, "key"), effect = str(t, "effect");
      const bool exists = str(t, "operator") == "Exists";
      const bool no_schedule = effect.empty() || effect == "NoSchedule", no_execute = effect.empty() || effect == "NoExecute";
      if (exists && key.empty()) {
        // shortcut: a key-less Exists with one effect tolerates the other effect too here (the
        // engine's "*" matches every taint); emit per-effect wildcards if that ever matters.
        if (no_schedule || no_execute) p.pod.tolerations.push_back({"*", "*"});
        continue;
      }
      const std::string value = exists ? "*" : str(t, "value");
      if (no_schedule) p.pod.tolerations.push_back({key, value});
      if (no_execute) p.pod.tolerations.push_back({key + kNoExecute, value});
    }
    map_affinity(sub(spec, "affinity"), p);
    find_unsupported(spec, p);
    return p;
  });
}

KubeList map_list(const json& doc) {
  if (!doc.is_object() || !doc.contains("items") || !doc.at("items").is_array())
    throw InputError("expected a Kubernetes List with an items array");
  return wrap([&] {
    KubeList out;
    for (const auto& item : doc.at("items")) {
      const std::string kind = item.is_object() ? str(item, "kind") : "";
      if (kind == "Node") out.nodes.push_back(map_node(item));
      else if (kind == "Pod") out.pods.push_back(map_pod(item));
      else throw InputError("items must be Node or Pod objects (from kubectl get nodes,pods -o json), got " + (item.is_object() ? "kind '" + kind + "'" : std::string(item.type_name())));
    }
    return out;
  });
}

}  // namespace ksim
