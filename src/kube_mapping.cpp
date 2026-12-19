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

std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b, std::string_view q) {
  if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) bad(q, "too large");
  return a * b;
}

std::uint64_t pow10(int n) {
  std::uint64_t r = 1;
  for (int i = 0; i < n; ++i) r *= 10;
  return r;
}

// Exact: value = N * 10^e * 2^s, in integer arithmetic. Divisions come last; chained floor (or
// ceil) divisions equal one division by the product, so rounding stays exact.
std::int64_t scale(std::string_view q, bool mem, bool round_up) {
  std::size_t i = 0;
  std::uint64_t n = 0;
  int digits = 0, e = 0, s = 0;
  bool any = false, frac = false;
  for (; i < q.size(); ++i) {
    const char c = q[i];
    if (c == '.' && !frac) { frac = true; continue; }
    if (c < '0' || c > '9') break;
    any = true;
    if (n != 0 || c != '0') {
      if (++digits > 18) bad(q, "too many digits");
      n = n * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (frac) --e;
  }
  if (!any) bad(q, "not a number");
  const std::string_view suf = q.substr(i);
  if (!suf.empty() && (suf[0] == 'e' || suf[0] == 'E') && suf.size() > 1) {
    std::size_t j = 1;
    const bool neg = suf[j] == '-';
    if (neg || suf[j] == '+') ++j;
    if (j == suf.size() || suf.size() - j > 4) bad(q, "bad exponent");
    int x = 0;
    for (; j < suf.size(); ++j) {
      if (suf[j] < '0' || suf[j] > '9') bad(q, "bad exponent");
      x = x * 10 + (suf[j] - '0');
    }
    e += neg ? -x : x;
  } else if (!suf.empty()) {
    static constexpr std::pair<std::string_view, std::pair<int, int>> kMem[] = {
        {"Ki", {0, 10}}, {"Mi", {0, 20}}, {"Gi", {0, 30}}, {"Ti", {0, 40}}, {"Pi", {0, 50}},
        {"k", {3, 0}},   {"M", {6, 0}},   {"G", {9, 0}},   {"T", {12, 0}},  {"P", {15, 0}}};
    if (!mem && suf == "m") {
      e -= 3;
    } else if (mem) {
      const auto it = std::find_if(std::begin(kMem), std::end(kMem), [&](const auto& m) { return m.first == suf; });
      if (it == std::end(kMem)) bad(q, "unknown suffix");
      e += it->second.first;
      s = it->second.second;
    } else {
      bad(q, "unknown suffix");
    }
  }
  if (!mem) e += 3;  // cores -> millicores
  if (mem) s -= 20;  // bytes -> MiB
  if (n == 0) return 0;
  while (e > 0) { n = checked_mul(n, 10, q); --e; }
  if (s > 0) n = checked_mul(n, std::uint64_t{1} << s, q);
  const auto div = [&](std::uint64_t d) { n = n / d + (round_up && n % d != 0 ? 1 : 0); };
  while (e < 0) {
    const int step = std::min(-e, 18);
    div(pow10(step));
    e += step;
  }
  if (s < 0) div(std::uint64_t{1} << -s);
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
  return out;
}

Labels string_map(const json& j) {
  Labels out;
  if (!j.is_object()) return out;
  for (const auto& [k, v] : j.items()) out[k] = v.get<std::string>();
  return out;
}

std::string str(const json& o, const char* k) { return o.contains(k) ? o.at(k).get<std::string>() : std::string(); }

const json& sub(const json& o, const char* k) {
  static const json empty = json::object();
  const auto it = o.find(k);
  return it == o.end() || it->is_null() ? empty : *it;
}

// kube-scheduler filters on NoSchedule and NoExecute taints, and a toleration with an effect
// matches only taints with that effect. The engine matches key and value only, so a NoExecute
// taint carries its effect in the key; a NoSchedule one keeps the plain key.
constexpr const char* kNoExecute = ":NoExecute";

constexpr const char* kRequired = "requiredDuringSchedulingIgnoredDuringExecution";
constexpr const char* kPreferred = "preferredDuringSchedulingIgnoredDuringExecution";

void map_affinity(const json& aff, KubePod& out) {
  if (const auto& na = sub(aff, "nodeAffinity"); !na.empty()) {
    if (na.contains(kRequired)) out.ignored.push_back("nodeAffinity");
    if (na.contains(kPreferred)) out.ignored.push_back("preferredDuringScheduling nodeAffinity");
  }
  if (const auto& pa = sub(aff, "podAffinity"); !pa.empty()) {
    if (pa.contains(kRequired)) out.ignored.push_back("podAffinity");
    if (pa.contains(kPreferred)) out.ignored.push_back("preferredDuringScheduling podAffinity");
  }
  const auto& anti = sub(aff, "podAntiAffinity");
  if (anti.contains(kPreferred)) out.ignored.push_back("preferredDuringScheduling podAntiAffinity");
  if (!anti.contains(kRequired)) return;
  const auto& terms = anti.at(kRequired);
  const std::string desc = "podAntiAffinity: " + std::to_string(terms.size()) + (terms.size() == 1 ? " term" : " terms");
  if (terms.size() != 1) {
    if (!terms.empty()) out.ignored.push_back(desc);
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
    out.ignored.push_back(desc);
    return;
  }
  out.pod.anti_affinity =
      AntiAffinity{key == "kubernetes.io/hostname" ? "hostname" : "zone", {ml.begin().key(), ml.begin()->get<std::string>()}};
}

template <class F>
auto wrap(F&& f) {
  try {
    return f();
  } catch (const json::exception& e) {
    throw InputError(std::string("malformed Kubernetes object: ") + e.what());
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
    n.spec.allocatable = parse_resources(sub(sub(obj, "status"), "allocatable"), false);
    const auto& spec = sub(obj, "spec");
    n.spec.schedulable = !spec.value("unschedulable", false);
    for (const auto& t : sub(spec, "taints")) {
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
    for (const auto& c : sub(spec, "containers")) sum += parse_resources(sub(sub(c, "resources"), "requests"), true);
    for (const auto& c : sub(spec, "initContainers")) {
      Resources r = parse_resources(sub(sub(c, "resources"), "requests"), true);
      if (str(c, "restartPolicy") == "Always") {
        sum += r;
        sidecars += r;
        r = sidecars;
      } else {
        r += sidecars;
      }
      init_max = {std::max(init_max.cpu_m, r.cpu_m), std::max(init_max.mem_mib, r.mem_mib)};
    }
    p.pod.requests = {std::max(sum.cpu_m, init_max.cpu_m), std::max(sum.mem_mib, init_max.mem_mib)};

    for (const auto& t : sub(spec, "tolerations")) {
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
    return p;
  });
}

KubeList map_list(const json& doc) {
  if (!doc.is_object() || !doc.contains("items") || !doc.at("items").is_array())
    throw InputError("expected a Kubernetes List with an items array");
  return wrap([&] {
    KubeList out;
    for (const auto& item : doc.at("items")) {
      const std::string kind = item.is_object() ? item.value("kind", "") : "";
      if (kind == "Node") out.nodes.push_back(map_node(item));
      else if (kind == "Pod") out.pods.push_back(map_pod(item));
    }
    return out;
  });
}

}  // namespace ksim
