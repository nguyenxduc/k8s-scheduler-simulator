#include "ksim/node_affinity.hpp"

#include "ksim/autoscaler.hpp"
#include "ksim/config.hpp"
#include "ksim/kube_mapping.hpp"
#include "ksim/node_search.hpp"
#include "ksim/playground.hpp"
#include "ksim/scheduler.hpp"
#include "ksim/trace.hpp"

#include <gtest/gtest.h>

#include <sstream>
#include <string>

using namespace ksim;
using json = nlohmann::json;

namespace {

bool matches(const std::string& text, const Labels& labels) {
  return required_affinity_matches(parse_node_affinity(text, "t: "), labels);
}

}  // namespace

TEST(NodeAffinityTest, Operators) {
  const Labels l{{"zone", "a"}, {"cores", "16"}, {"disk", ""}};
  EXPECT_TRUE(matches("zone:In:b/a", l));
  EXPECT_FALSE(matches("zone:In:b/c", l));
  EXPECT_FALSE(matches("rack:In:a", l));
  EXPECT_TRUE(matches("zone:NotIn:b", l));
  EXPECT_FALSE(matches("zone:NotIn:b/a", l));
  EXPECT_TRUE(matches("rack:NotIn:a", l));  // absent counts as not in
  EXPECT_TRUE(matches("disk:Exists", l));   // even with an empty value
  EXPECT_FALSE(matches("rack:Exists", l));
  EXPECT_TRUE(matches("rack:DoesNotExist", l));
  EXPECT_FALSE(matches("disk:DoesNotExist", l));
  EXPECT_TRUE(matches("cores:Gt:15", l));
  EXPECT_FALSE(matches("cores:Gt:16", l));
  EXPECT_TRUE(matches("cores:Lt:17", l));
  EXPECT_FALSE(matches("zone:Gt:1", l));  // not a number
  EXPECT_TRUE(matches("disk:In:", l));    // the empty value
}

TEST(NodeAffinityTest, TermsAreOredAndRequirementsAnded) {
  const std::string text = "zone:In:a&disk:In:ssd|zone:In:b";
  EXPECT_TRUE(matches(text, {{"zone", "a"}, {"disk", "ssd"}}));
  EXPECT_FALSE(matches(text, {{"zone", "a"}}));
  EXPECT_TRUE(matches(text, {{"zone", "b"}}));
  EXPECT_TRUE(matches("", {}));                // no affinity
  EXPECT_FALSE(term_matches({}, {{"a", "b"}}));  // an empty term matches nothing
}

TEST(NodeAffinityTest, PreferredScoreIsShareOfWeight) {
  const NodeAffinity a = parse_node_affinity("80@disk:In:ssd|20@zone:In:a", "");
  EXPECT_TRUE(a.required.empty());
  EXPECT_EQ(preferred_affinity_score(a, {{"disk", "ssd"}, {"zone", "a"}}), 100);
  EXPECT_EQ(preferred_affinity_score(a, {{"disk", "ssd"}}), 80);
  EXPECT_EQ(preferred_affinity_score(a, {{"zone", "a"}}), 20);
  EXPECT_EQ(preferred_affinity_score(a, {}), 0);
  EXPECT_EQ(preferred_affinity_score({}, {}), 0);
}

TEST(NodeAffinityTest, TextRoundTrips) {
  for (const char* text : {"", "zone:In:a/b", "kubernetes.io/arch:NotIn:arm64&gpu:Exists|x:DoesNotExist", "a:Gt:3|80@b:Lt:-4&c:In:"}) {
    const NodeAffinity a = parse_node_affinity(text, "");
    EXPECT_EQ(format_node_affinity(a), text);
    EXPECT_EQ(parse_node_affinity(format_node_affinity(a), ""), a);
  }
}

TEST(NodeAffinityTest, RejectsBadText) {
  for (const char* text : {"zone", ":In:a", "zone:Near:a", "zone:In", "zone:Exists:a", "zone:Gt:x", "zone:Gt:1/2", "0@zone:Exists",
                           "101@zone:Exists", "x@zone:Exists", "@zone:Exists", "zone:In:a|", "zone:In:a&", "|"}) {
    EXPECT_THROW(parse_node_affinity(text, "f:3: "), InputError) << text;
  }
  try {
    parse_node_affinity("zone", "f:3: ");
  } catch (const InputError& e) {
    EXPECT_EQ(std::string(e.what()).rfind("f:3: ", 0), 0u) << e.what();
  }
}

TEST(NodeAffinityTest, SchedulerObeysRequiredAndFollowsPreferred) {
  ClusterState s({});
  s.add_node({.name = "a", .allocatable = {4000, 8192}, .labels = {{"zone", "a"}}}, 0);
  s.add_node({.name = "b", .allocatable = {4000, 8192}, .labels = {{"zone", "b"}}}, 0);
  s.add_node({.name = "c", .allocatable = {4000, 8192}, .labels = {{"zone", "c"}}}, 0);
  const auto search = make_node_search("segtree", s);
  s.set_node_listener([&](NodeId n) { search->update(n); });
  Scheduler sched(s, StrategyConfig{}, *search);
  const auto place = [&](const char* affinity) {
    Pod p;
    p.requests = {100, 128};
    p.node_affinity = parse_node_affinity(affinity, "");
    const PodId id = s.add_pod(p);
    const Explanation ex = sched.explain(id);
    const auto got = sched.schedule_one(id, 0).node;
    EXPECT_EQ(ex.chosen, got);
    if (got) s.finish(id);
    return got;
  };
  EXPECT_EQ(place("zone:In:b/c"), NodeId{1});
  EXPECT_EQ(place("60@zone:In:c|40@zone:In:b"), NodeId{2});
  EXPECT_EQ(place("zone:In:a/b|60@zone:In:c|40@zone:In:b"), NodeId{1});  // required beats preferred
  EXPECT_EQ(place("zone:In:x"), std::nullopt);
}

TEST(NodeAffinityTest, TraceColumnsAreOptionalAndRoundTrip) {
  const std::string old = "arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity\n0,1,100,128,0,,,,\n";
  const std::string ext =
      "arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity,gpu,node_affinity\n"
      "0,1,100,128,0,,,,,2,zone:In:a/b|80@disk:Exists\n5,1,100,128,0,,,,hostname|app=web,0,\n";
  for (const std::string& text : {old, ext}) {
    std::istringstream in(text);
    std::ostringstream out;
    write_trace_csv(out, read_trace_csv(in, "t"));
    EXPECT_EQ(out.str(), text);
  }
  std::istringstream in(ext);
  EXPECT_EQ(read_trace_csv(in, "t")[0].requests.gpu, 2);
  std::istringstream bad(ext.substr(0, ext.find("zone:In")) + "zone\n");
  EXPECT_THROW(read_trace_csv(bad, "t"), InputError);
}

TEST(NodeAffinityTest, MappedFromKubernetes) {
  json pod = {{"metadata", {{"name", "p"}}}, {"spec", json::object()}};
  json& na = pod["spec"]["affinity"]["nodeAffinity"];
  na["requiredDuringSchedulingIgnoredDuringExecution"]["nodeSelectorTerms"] = {
      {{"matchExpressions", {{{"key", "zone"}, {"operator", "In"}, {"values", {"a", "b"}}}, {{"key", "gpu"}, {"operator", "Exists"}}}}}};
  na["preferredDuringSchedulingIgnoredDuringExecution"] = {
      {{"weight", 80}, {"preference", {{"matchExpressions", {{{"key", "disk"}, {"operator", "In"}, {"values", {"ssd"}}}}}}}}};
  const KubePod p = map_pod(pod);
  EXPECT_EQ(format_node_affinity(p.pod.node_affinity), "zone:In:a/b&gpu:Exists|80@disk:In:ssd");
  EXPECT_TRUE(p.ignored.empty());

  // DaemonSet pods select their node by field, which the engine does not model.
  na.clear();
  na["requiredDuringSchedulingIgnoredDuringExecution"]["nodeSelectorTerms"] = {
      {{"matchFields", {{{"key", "metadata.name"}, {"operator", "In"}, {"values", {"n1"}}}}}}};
  const KubePod d = map_pod(pod);
  EXPECT_TRUE(d.pod.node_affinity.empty());
  EXPECT_EQ(d.ignored, std::vector<std::string>{"nodeAffinity matchFields"});
}

TEST(NodeAffinityTest, AutoscalerBuysOnlyMatchingTypes) {
  NodeType t;
  t.labels = {{"disk", "ssd"}};
  t.zones = {"a", "b"};
  Pod p;
  p.node_affinity = parse_node_affinity("zone:In:b&disk:In:ssd", "");
  EXPECT_TRUE(type_can_host(t, p));
  p.node_affinity = parse_node_affinity("zone:In:c", "");
  EXPECT_FALSE(type_can_host(t, p));
  p.node_affinity = parse_node_affinity("90@zone:In:c", "");  // a wish does not rule a type out
  EXPECT_TRUE(type_can_host(t, p));
}

TEST(NodeAffinityTest, SnapshotRoundTrips) {
  Playground pg(ClusterConfig{}, StrategyConfig{});
  pg.add_local_node({.name = "n", .allocatable = {4000, 8192}, .labels = {{"zone", "a"}}, .max_pods = 1}, std::nullopt);
  Pod p;
  p.requests = {100, 128};
  p.node_affinity = parse_node_affinity("zone:In:a|10@disk:Exists", "");
  pg.schedule(pg.add_local_pod(p, "x"));
  const json snap = pg.export_snapshot();
  Playground copy(ClusterConfig{}, StrategyConfig{});
  copy.import_snapshot(snap);
  EXPECT_EQ(copy.export_snapshot(), snap);
  const Explanation full = copy.explain(copy.add_local_pod(p, "y"));
  EXPECT_FALSE(full.chosen);
  EXPECT_EQ(full.nodes[0].filters[1].reason, "node already runs its maximum of 1 pods");
}
