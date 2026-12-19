#pragma once

#include "ksim/model.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ksim {

// Kubernetes quantity -> millicores, rounded up. Throws InputError.
std::int64_t parse_cpu_millis(std::string_view q);
// Kubernetes quantity -> MiB; round_up for requests, down for allocatable. Throws InputError.
std::int64_t parse_mem_mib(std::string_view q, bool round_up);

struct KubeNode {
  std::string uid;
  NodeSpec spec;
};

struct KubePod {
  std::string uid;
  std::string name;
  std::string ns;
  std::string phase;
  std::optional<std::string> node_name;
  Pod pod;
  std::vector<std::string> ignored;  // scheduling constraints the engine does not model
};

KubeNode map_node(const nlohmann::json& obj);  // allocatable rounds down
KubePod map_pod(const nlohmann::json& obj);    // requests round up

struct KubeList {
  std::vector<KubeNode> nodes;
  std::vector<KubePod> pods;
};
KubeList map_list(const nlohmann::json& doc);  // a `kubectl get nodes,pods -o json` List

}  // namespace ksim
