#include "ksim/config.hpp"
#include "ksim/kube_mapping.hpp"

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

TEST(KubeMapping, QuantityErrors) {
  for (const char* q : {"abc", "", "-1", "1x", "1.2.3", "m", "1e", "99999999999999999999", "1e30"})
    EXPECT_THROW(parse_cpu_millis(q), InputError) << q;
  for (const char* q : {"-1Gi", "", "1m", "Gi", "8Ei", "5000000000Gi", "1e99999"})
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
  EXPECT_EQ(n.spec.taints[1].key, "node.kubernetes.io/unreachable");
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
  ASSERT_EQ(p.pod.tolerations.size(), 3u);
  EXPECT_EQ(p.pod.tolerations[0], (KeyValue{"dedicated", "gpu"}));
  EXPECT_EQ(p.pod.tolerations[1], (KeyValue{"node.kubernetes.io/unreachable", "*"}));
  EXPECT_EQ(p.pod.tolerations[2], (KeyValue{"*", "*"}));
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
