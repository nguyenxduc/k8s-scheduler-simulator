#include "ksim/cluster_state.hpp"
#include "ksim/config.hpp"
#include "ksim/kube_mapping.hpp"
#include "ksim/plugins.hpp"

#include <gtest/gtest.h>

#include <fstream>

using namespace ksim;

namespace {
nlohmann::json load(const char* name) {
  std::ifstream in(std::string(KSIM_SOURCE_DIR) + "/tests/data/kube/" + name);
  return nlohmann::json::parse(in);
}
}  // namespace

TEST(KubeMapping, Quantities) {
  EXPECT_EQ(parse_cpu_millis("500m"), 500);
  EXPECT_EQ(parse_cpu_millis("2"), 2000);
  EXPECT_EQ(parse_cpu_millis("0.5"), 500);
  EXPECT_EQ(parse_cpu_millis("1.0001"), 1001);
  EXPECT_EQ(parse_mem_mib("1Gi", true), 1024);
  EXPECT_EQ(parse_mem_mib("1G", true), 954);
  EXPECT_EQ(parse_mem_mib("1G", false), 953);
  EXPECT_EQ(parse_mem_mib("128974848", true), 123);
  EXPECT_EQ(parse_mem_mib("1e9", true), 954);
  EXPECT_EQ(parse_mem_mib("512Ki", true), 1);
  EXPECT_EQ(parse_mem_mib("512Ki", false), 0);
  EXPECT_EQ(parse_mem_mib("1.5Gi", true), 1536);
  EXPECT_EQ(parse_cpu_millis(".5"), 500);
  EXPECT_EQ(parse_cpu_millis("0"), 0);
  EXPECT_EQ(parse_cpu_millis("1e-30"), 1);  // rounds up
}

// Everything resource.Quantity accepts: any suffix on any resource, E (exa), any number of
// digits, and a '+' sign. Values round up to whole millicores / MiB (down for allocatable).
TEST(KubeMapping, QuantitiesKubernetesAccepts) {
  EXPECT_EQ(parse_mem_mib("16777216000m", true), 16);  // 16 MiB in millibytes
  EXPECT_EQ(parse_mem_mib("1500m", true), 1);
  EXPECT_EQ(parse_mem_mib("1500m", false), 0);
  EXPECT_EQ(parse_mem_mib("1048576000000u", true), 1);
  EXPECT_EQ(parse_mem_mib("2097152000000000n", false), 2);
  EXPECT_EQ(parse_cpu_millis("100n"), 1);
  EXPECT_EQ(parse_cpu_millis("10u"), 1);
  EXPECT_EQ(parse_cpu_millis("2000000u"), 2000);
  EXPECT_EQ(parse_cpu_millis("1k"), 1000000);
  EXPECT_EQ(parse_cpu_millis("1Ki"), 1024000);
  EXPECT_EQ(parse_cpu_millis("1E-6"), 1);   // exponent, not exa
  EXPECT_EQ(parse_mem_mib("0.000001E", true), 953675);  // 1e12 bytes
  EXPECT_EQ(parse_mem_mib("0.001Ei", true), 1099511628);  // 2^40 / 1000 MiB
  EXPECT_THROW(parse_cpu_millis("1E"), InputError);    // 1e18 cores: too large, not unknown
  EXPECT_EQ(parse_cpu_millis("1.0000000000000000000"), 1000);
  EXPECT_EQ(parse_cpu_millis("100.305009609002541000"), 100306);
  EXPECT_EQ(parse_cpu_millis("1.00000000000000000000000001"), 1001);
  EXPECT_EQ(parse_mem_mib("0.0000000000000000000000000001Pi", false), 0);
  EXPECT_EQ(parse_mem_mib("1.00000000000000000000000001Gi", false), 1024);
  EXPECT_EQ(parse_mem_mib("1.00000000000000000000000001Gi", true), 1025);
  EXPECT_EQ(parse_mem_mib("000000000000000000000000001Mi", true), 1);
  EXPECT_EQ(parse_cpu_millis("0e+10199"), 0);
  EXPECT_EQ(parse_cpu_millis("1e-10199"), 1);
  EXPECT_EQ(parse_cpu_millis("+1"), 1000);
}

TEST(KubeMapping, QuantityErrors) {
  for (const char* q : {"abc", "", "-1", "1x", "1.2.3", "m", "1e", "99999999999999999999", "1e30"})
    EXPECT_THROW(parse_cpu_millis(q), InputError) << q;
  for (const char* q : {"-1Gi", "", "Gi", "8Ei", "5000000000Gi", "1e99999", "1e+", "1Ki2"})
    EXPECT_THROW(parse_mem_mib(q, true), InputError) << q;
}

TEST(KubeMapping, Node) {
  const KubeNode n = map_node(load("node.json"));
  EXPECT_EQ(n.uid, "node-uid-1");
  EXPECT_EQ(n.spec.name, "worker-1");
  EXPECT_FALSE(n.spec.schedulable);
  EXPECT_FALSE(n.spec.allow_overcommit);
  EXPECT_EQ(n.spec.allocatable.cpu_m, 1930);
  EXPECT_EQ(n.spec.allocatable.mem_mib, 7714);  // 7900000 Ki = 7714.84 MiB, rounded down
  EXPECT_EQ(n.spec.labels.at("zone"), "eu-west-1a");
  ASSERT_EQ(n.spec.taints.size(), 2u);  // PreferNoSchedule dropped
  EXPECT_EQ(n.spec.taints[0], (KeyValue{"dedicated", "gpu"}));
  EXPECT_EQ(n.spec.taints[1].key, "node.kubernetes.io/unreachable:NoExecute");  // the effect travels in the key
}

TEST(KubeMapping, Pod) {
  const KubePod p = map_pod(load("pod.json"));
  EXPECT_EQ(p.name, "web-0");
  EXPECT_EQ(p.ns, "prod");
  EXPECT_EQ(p.phase, "Running");
  EXPECT_EQ(p.node_name, "worker-1");
  EXPECT_EQ(p.pod.priority, 1000);
  EXPECT_EQ(p.pod.requests.cpu_m, 1000);  // init container (1000m) beats 250m + 100m
  EXPECT_EQ(p.pod.requests.mem_mib, 320);  // 256 + 64 beats init 128
  EXPECT_EQ(p.pod.node_selector.at("disk"), "ssd");
  ASSERT_EQ(p.pod.tolerations.size(), 4u);
  EXPECT_EQ(p.pod.tolerations[0], (KeyValue{"dedicated", "gpu"}));  // effect NoSchedule
  EXPECT_EQ(p.pod.tolerations[1], (KeyValue{"node.kubernetes.io/unreachable", "*"}));  // no effect: both
  EXPECT_EQ(p.pod.tolerations[2], (KeyValue{"node.kubernetes.io/unreachable:NoExecute", "*"}));
  EXPECT_EQ(p.pod.tolerations[3], (KeyValue{"*", "*"}));
  ASSERT_TRUE(p.pod.anti_affinity);
  EXPECT_EQ(p.pod.anti_affinity->topology_key, "hostname");
  EXPECT_EQ(p.pod.anti_affinity->match, (KeyValue{"app", "web"}));
  EXPECT_TRUE(p.ignored.empty());
}

TEST(KubeMapping, UnsupportedAffinityIsListed) {
  auto j = load("pod.json");
  j["spec"]["affinity"]["podAntiAffinity"][
      "requiredDuringSchedulingIgnoredDuringExecution"].push_back(
      {{"labelSelector", {{"matchLabels", {{"a", "b"}}}}}, {"topologyKey", "topology.kubernetes.io/zone"}});
  j["spec"]["affinity"]["nodeAffinity"]["requiredDuringSchedulingIgnoredDuringExecution"] = nlohmann::json::object();
  j["spec"]["affinity"]["podAntiAffinity"]["preferredDuringSchedulingIgnoredDuringExecution"] = nlohmann::json::array();
  const KubePod p = map_pod(j);
  EXPECT_FALSE(p.pod.anti_affinity);
  ASSERT_EQ(p.ignored.size(), 3u);
  EXPECT_EQ(p.ignored[0], "nodeAffinity");
  EXPECT_EQ(p.ignored[1], "preferredDuringScheduling podAntiAffinity");
  EXPECT_EQ(p.ignored[2], "podAntiAffinity: 2 terms");

  auto k = load("pod.json");  // single term with an unsupported topology key
  k["spec"]["affinity"]["podAntiAffinity"]["requiredDuringSchedulingIgnoredDuringExecution"][0]["topologyKey"] = "rack";
  EXPECT_FALSE(map_pod(k).pod.anti_affinity);
  EXPECT_EQ(map_pod(k).ignored.size(), 1u);

  auto z = load("pod.json");
  z["spec"]["affinity"]["podAntiAffinity"]["requiredDuringSchedulingIgnoredDuringExecution"][0]["topologyKey"] =
      "topology.kubernetes.io/zone";
  EXPECT_EQ(map_pod(z).pod.anti_affinity->topology_key, "zone");
}

TEST(KubeMapping, MalformedThrowsInputError) {
  auto j = load("pod.json");
  j["metadata"]["labels"]["app"] = 5;
  EXPECT_THROW(map_pod(j), InputError);
  EXPECT_THROW(map_node(nlohmann::json::array()), InputError);
  EXPECT_THROW(map_list(nlohmann::json::object()), InputError);
}

TEST(KubeMapping, List) {
  const KubeList l = map_list(load("list.json"));
  ASSERT_EQ(l.nodes.size(), 1u);
  EXPECT_EQ(l.nodes[0].spec.allocatable, (Resources{4000, 16384}));
  EXPECT_TRUE(l.nodes[0].spec.schedulable);
  ASSERT_EQ(l.pods.size(), 2u);
  EXPECT_EQ(l.pods[0].phase, "Succeeded");
  EXPECT_EQ(l.pods[0].node_name, "n1");
  EXPECT_EQ(l.pods[1].phase, "Pending");
  EXPECT_FALSE(l.pods[1].node_name);
  EXPECT_EQ(l.pods[1].pod.requests, (Resources{0, 1024}));
}

TEST(KubeMapping, MalformedListAndPriority) {
  EXPECT_THROW(map_list({{"items", {{{"kind", 5}}}}}), InputError);
  EXPECT_THROW(map_list({{"items", 5}}), InputError);
  auto j = load("pod.json");
  j["spec"]["priority"] = 3000000000LL;
  EXPECT_THROW(map_pod(j), InputError);
  j["spec"]["priority"] = "high";
  EXPECT_THROW(map_pod(j), InputError);
  j["spec"]["priority"] = -2147483648LL;
  EXPECT_EQ(map_pod(j).pod.priority, INT32_MIN);
}

TEST(KubeMapping, PriorityRejectsUnsignedOverflowAndFloats) {
  auto j = load("pod.json");
  j["spec"]["priority"] = 18446744073709551615u;
  EXPECT_THROW(map_pod(j), InputError);
  j["spec"]["priority"] = 2147483648u;
  EXPECT_THROW(map_pod(j), InputError);
  j["spec"]["priority"] = 1.5;
  EXPECT_THROW(map_pod(j), InputError);
  j["spec"]["priority"] = 1e30;
  EXPECT_THROW(map_pod(j), InputError);
  j["spec"]["priority"] = 2147483647u;
  EXPECT_EQ(map_pod(j).pod.priority, INT32_MAX);
}

// kube-scheduler's TaintToleration filter checks NoSchedule and NoExecute taints; a toleration
// matches a taint only if its effect is empty or the same.
TEST(KubeMapping, TolerationEffectMustMatchTaintEffect) {
  using nlohmann::json;
  const auto tolerated = [](const json& taint, const json& toleration) {
    ClusterState s({});
    const NodeId n = s.add_node(map_node({{"metadata", {{"name", "n"}}}, {"spec", {{"taints", json::array({taint})}}}}).spec, 0);
    const Pod pod = map_pod({{"metadata", {{"name", "p"}}}, {"spec", {{"tolerations", json::array({toleration})}}}}).pod;
    return filter_taint_toleration(s, pod, n);
  };
  const json not_ready_no_schedule = {{"key", "node.kubernetes.io/not-ready"}, {"effect", "NoSchedule"}};
  const json not_ready_no_execute = {{"key", "node.kubernetes.io/not-ready"}, {"effect", "NoExecute"}};
  // Every pod gets this one by default; it must not let pods onto a not-ready node.
  const json default_toleration = {
      {"key", "node.kubernetes.io/not-ready"}, {"operator", "Exists"}, {"effect", "NoExecute"}, {"tolerationSeconds", 300}};
  EXPECT_FALSE(tolerated(not_ready_no_schedule, default_toleration));
  EXPECT_TRUE(tolerated(not_ready_no_execute, default_toleration));

  const json any_effect = {{"key", "node.kubernetes.io/not-ready"}, {"operator", "Exists"}};
  EXPECT_TRUE(tolerated(not_ready_no_schedule, any_effect));
  EXPECT_TRUE(tolerated(not_ready_no_execute, any_effect));

  const json gpu = {{"key", "dedicated"}, {"value", "gpu"}, {"effect", "NoSchedule"}};
  EXPECT_TRUE(tolerated(gpu, {{"key", "dedicated"}, {"operator", "Equal"}, {"value", "gpu"}, {"effect", "NoSchedule"}}));
  EXPECT_TRUE(tolerated(gpu, {{"key", "dedicated"}, {"value", "gpu"}}));  // empty effect: every effect
  EXPECT_FALSE(tolerated(gpu, {{"key", "dedicated"}, {"value", "gpu"}, {"effect", "NoExecute"}}));
  EXPECT_FALSE(tolerated(gpu, {{"key", "dedicated"}, {"value", "gpu"}, {"effect", "PreferNoSchedule"}}));
  EXPECT_FALSE(tolerated({{"key", "dedicated"}, {"value", "gpu"}, {"effect", "NoExecute"}},
                         {{"key", "dedicated"}, {"value", "gpu"}, {"effect", "NoSchedule"}}));
  EXPECT_TRUE(tolerated(not_ready_no_schedule, {{"operator", "Exists"}}));  // no key, no effect: everything
}

// Native sidecars (init containers with restartPolicy Always) keep running: Kubernetes adds them
// to the containers' sum and to every regular init container that starts after them.
TEST(KubeMapping, SidecarInitContainersAddToRequests) {
  using nlohmann::json;
  const auto req = [](const char* cpu, const char* mem) { return json{{"requests", {{"cpu", cpu}, {"memory", mem}}}}; };
  auto j = load("pod.json");
  j["spec"]["containers"] = json::array({{{"name", "app"}, {"resources", req("300m", "200Mi")}}});
  j["spec"]["initContainers"] = json::array({{{"name", "proxy"}, {"restartPolicy", "Always"}, {"resources", req("200m", "100Mi")}},
                                             {{"name", "migrate"}, {"resources", req("1", "50Mi")}}});
  // max(app + proxy = 500m / 300Mi, migrate + proxy = 1200m / 150Mi), per resource
  EXPECT_EQ(map_pod(j).pod.requests, (Resources{1200, 300}));

  // A regular init container that runs before the sidecar does not add it.
  j["spec"]["initContainers"] = json::array({{{"name", "migrate"}, {"resources", req("1", "50Mi")}},
                                             {{"name", "proxy"}, {"restartPolicy", "Always"}, {"resources", req("200m", "100Mi")}}});
  EXPECT_EQ(map_pod(j).pod.requests, (Resources{1000, 300}));
}

TEST(KubeMapping, SchedulerNameDeletionAndOverhead) {
  auto j = load("pod.json");
  const KubePod before = map_pod(j);
  EXPECT_FALSE(before.deleting);
  j["spec"]["schedulerName"] = "cpp-scheduler";
  j["metadata"]["deletionTimestamp"] = "2026-01-01T00:00:00Z";
  j["spec"]["overhead"] = {{"cpu", "250m"}, {"memory", "120Mi"}};
  const KubePod p = map_pod(j);
  EXPECT_EQ(p.scheduler_name, "cpp-scheduler");
  EXPECT_TRUE(p.deleting);
  EXPECT_EQ(p.pod.requests - before.pod.requests, (Resources{250, 120}));
}

// Every hard rule ksim does not model, one at a time: none may slip through to a real binding.
TEST(KubeMapping, HardRulesOutsideTheModelAreUnsupported) {
  const auto parse = [](const char* text) { return nlohmann::json::parse(text); };
  const nlohmann::json plain = parse(R"({"metadata":{"name":"p"},"spec":{"containers":[
      {"name":"c","resources":{"requests":{"cpu":"1","memory":"1Gi","nvidia.com/gpu":"1"}},"ports":[{"containerPort":80}]}],
      "volumes":[{"name":"v","emptyDir":{}}],
      "tolerations":[{"operator":"Exists"},{"key":"a","operator":"Exists","effect":"NoSchedule"}],
      "topologySpreadConstraints":[{"whenUnsatisfiable":"ScheduleAnyway"}],
      "affinity":{"podAffinity":{"preferredDuringSchedulingIgnoredDuringExecution":[]}}}})");
  EXPECT_TRUE(map_pod(plain).unsupported.empty());

  const std::pair<const char*, const char*> cases[] = {
      {R"({"spec":{"topologySpreadConstraints":[{"whenUnsatisfiable":"DoNotSchedule"}]}})", "topologySpreadConstraints"},
      {R"({"spec":{"volumes":[{"persistentVolumeClaim":{"claimName":"x"}}]}})", "volume claims"},
      {R"({"spec":{"volumes":[{"ephemeral":{}}]}})", "volume claims"},
      {R"({"spec":{"containers":[{"ports":[{"hostPort":80}]}]}})", "hostPort"},
      {R"({"spec":{"initContainers":[{"resources":{"requests":{"example.com/fpga":"1"}}}]}})", "resource example.com/fpga"},
      {R"({"spec":{"containers":[{"resources":{"requests":{"ephemeral-storage":"1Gi"}}}]}})", "resource ephemeral-storage"},
      {R"({"spec":{"resources":{"requests":{"cpu":"4"}}}})", "pod-level resources"},
      {R"({"spec":{"schedulingGates":[{"name":"g"}]}})", "schedulingGates"},
      {R"({"spec":{"resourceClaims":[{"name":"r"}]}})", "resourceClaims"},
      {R"({"spec":{"tolerations":[{"key":"n","operator":"Gt","value":"5"}]}})", "toleration operator Gt"},
      {R"({"spec":{"tolerations":[{"operator":"Exists","effect":"NoSchedule"}]}})", "toleration of every NoSchedule taint"},
      {R"({"spec":{"affinity":{"podAffinity":{"requiredDuringSchedulingIgnoredDuringExecution":[{}]}}}})", "podAffinity"},
      {R"({"spec":{"affinity":{"podAntiAffinity":{"requiredDuringSchedulingIgnoredDuringExecution":[{"topologyKey":"rack"}]}}}})",
       "podAntiAffinity: 1 term"},
      {R"({"spec":{"affinity":{"nodeAffinity":{"requiredDuringSchedulingIgnoredDuringExecution":{"nodeSelectorTerms":[{"matchFields":[{}]}]}}}}})",
       "nodeAffinity matchFields"},
  };
  for (const auto& [patch, rule] : cases) {
    auto j = plain;
    j.merge_patch(parse(patch));
    EXPECT_EQ(map_pod(j).unsupported, std::vector<std::string>{rule}) << patch;
  }
}
