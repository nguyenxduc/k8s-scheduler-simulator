#pragma once

#include "ksim/config.hpp"
#include "ksim/model.hpp"

#include <filesystem>
#include <iosfwd>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ksim {

struct NodeEvent {
  enum class Action { Fail, Add };
  SimTime time_ms = 0;
  Action action = Action::Fail;
  std::string target;  // Fail: node name; Add: node type name
};

// Trace CSV, header:
//   arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity
// Maps and lists use "k=v;k=v"; anti_affinity is "<hostname|zone>|k=v"; empty means none.
// Two more columns may follow, always together: gpu,node_affinity (see parse_node_affinity). The
// writer adds them only when some pod uses one.
// Throws InputError("<source>:<line>: <reason>") on any malformed row.
std::vector<Pod> read_trace_csv(std::istream& in, std::string_view source_name);
void write_trace_csv(std::ostream& out, std::span<const Pod> pods);

// Node events CSV, header: time_ms,action,target  (action: fail | add)
std::vector<NodeEvent> read_node_events_csv(std::istream& in, std::string_view source_name);

std::vector<Pod> load_trace(const std::filesystem::path& path);
std::vector<NodeEvent> load_node_events(const std::filesystem::path& path);

}  // namespace ksim
