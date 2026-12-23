#include "ksim/trace.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <istream>
#include <ostream>

namespace ksim {

namespace {

constexpr std::string_view kTraceHeader =
    "arrival_ms,duration_ms,cpu_m,mem_mib,priority,labels,node_selector,tolerations,anti_affinity";
constexpr std::string_view kExtraColumns = ",gpu,node_affinity";  // optional, always together
constexpr std::string_view kNodeEventsHeader = "time_ms,action,target";
constexpr std::int64_t kMaxPriority = 1'000'000;

// Reads lines, strips a trailing '\r', and prefixes errors with "<source>:<line>: ".
class LineReader {
 public:
  LineReader(std::istream& in, std::string_view source) : in_(in), source_(source) {}

  bool next(std::string& line) {
    if (!std::getline(in_, line)) return false;
    ++line_no_;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
  }

  [[noreturn]] void fail(const std::string& reason) const {
    throw InputError(source_ + ":" + std::to_string(line_no_) + ": " + reason);
  }

  std::string where() const { return source_ + ":" + std::to_string(line_no_) + ": "; }

 private:
  std::istream& in_;
  std::string source_;
  std::size_t line_no_ = 0;
};

std::vector<std::string_view> split(std::string_view text, char sep) {
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  while (true) {
    const auto pos = text.find(sep, start);
    parts.push_back(text.substr(start, pos - start));
    if (pos == std::string_view::npos) return parts;
    start = pos + 1;
  }
}

std::int64_t parse_int(std::string_view field, const char* name, const LineReader& reader) {
  std::int64_t value = 0;
  const auto [ptr, ec] = std::from_chars(field.data(), field.data() + field.size(), value);
  if (ec != std::errc{} || ptr != field.data() + field.size() || field.empty()) {
    reader.fail(std::string("field '") + name + "' is not an integer: '" + std::string(field) + "'");
  }
  return value;
}

std::vector<KeyValue> parse_pairs(std::string_view field, const LineReader& reader) {
  std::vector<KeyValue> pairs;
  if (field.empty()) return pairs;
  for (std::string_view part : split(field, ';')) pairs.push_back(parse_key_value(part, reader.where()));
  return pairs;
}

Labels to_labels(const std::vector<KeyValue>& pairs) {
  Labels labels;
  for (const auto& kv : pairs) labels[kv.key] = kv.value;
  return labels;
}

void write_pairs(std::ostream& out, const auto& pairs) {
  bool first = true;
  for (const auto& kv : pairs) {
    if (!first) out << ';';
    first = false;
    if constexpr (requires { kv.key; }) {
      out << kv.key << '=' << kv.value;
    } else {
      out << kv.first << '=' << kv.second;
    }
  }
}

std::ifstream open(const std::filesystem::path& path) {
  if (std::filesystem::is_directory(path)) throw InputError(path.string() + ":0: is a directory, not a file");
  std::ifstream in(path, std::ios::binary);
  if (!in) throw InputError(path.string() + ":0: cannot open file");
  return in;
}

}  // namespace

std::vector<Pod> read_trace_csv(std::istream& in, std::string_view source_name) {
  LineReader reader(in, source_name);
  std::string line;
  const std::string extended = std::string(kTraceHeader) + std::string(kExtraColumns);
  if (!reader.next(line) || (line != kTraceHeader && line != extended)) {
    reader.fail("expected header '" + std::string(kTraceHeader) + "', optionally followed by '" + std::string(kExtraColumns) + "'");
  }
  const std::size_t columns = line == extended ? 11 : 9;

  std::vector<Pod> pods;
  while (reader.next(line)) {
    if (line.empty()) continue;
    const auto f = split(line, ',');
    if (f.size() != columns) reader.fail("expected " + std::to_string(columns) + " columns, got " + std::to_string(f.size()));
    Pod pod;
    pod.arrival_ms = parse_int(f[0], "arrival_ms", reader);
    pod.duration_ms = parse_int(f[1], "duration_ms", reader);
    pod.requests = {parse_int(f[2], "cpu_m", reader), parse_int(f[3], "mem_mib", reader)};
    const std::int64_t priority = parse_int(f[4], "priority", reader);
    if (pod.arrival_ms < 0) reader.fail("arrival_ms must not be negative");
    if (!pods.empty() && pod.arrival_ms < pods.back().arrival_ms) reader.fail("arrival_ms must be non-decreasing");
    if (pod.duration_ms < 1) reader.fail("duration_ms must be at least 1");
    if (pod.requests.cpu_m < 1 || pod.requests.mem_mib < 1) reader.fail("cpu_m and mem_mib must be at least 1");
    if (pod.requests.cpu_m > kMaxResource || pod.requests.mem_mib > kMaxResource) {
      reader.fail("cpu_m and mem_mib must be at most " + std::to_string(kMaxResource));
    }
    if (pod.arrival_ms > kMaxTimeMs || pod.duration_ms > kMaxTimeMs) {
      reader.fail("arrival_ms and duration_ms must be at most " + std::to_string(kMaxTimeMs));
    }
    if (priority < 0 || priority > kMaxPriority) reader.fail("priority must be in [0, 1000000]");
    pod.priority = static_cast<std::int32_t>(priority);
    pod.labels = to_labels(parse_pairs(f[5], reader));
    pod.node_selector = to_labels(parse_pairs(f[6], reader));
    pod.tolerations = parse_pairs(f[7], reader);
    if (!f[8].empty()) {
      const auto bar = f[8].find('|');
      if (bar == std::string_view::npos) reader.fail("anti_affinity must be '<hostname|zone>|key=value'");
      const std::string_view topology = f[8].substr(0, bar);
      if (topology != "hostname" && topology != "zone") reader.fail("anti_affinity topology must be hostname or zone");
      pod.anti_affinity = AntiAffinity{std::string(topology), parse_key_value(f[8].substr(bar + 1), reader.where())};
    }
    if (columns == 11) {
      if (!f[9].empty()) pod.requests.gpu = parse_int(f[9], "gpu", reader);
      if (pod.requests.gpu < 0 || pod.requests.gpu > kMaxResource) reader.fail("gpu must be 0 to " + std::to_string(kMaxResource));
      pod.node_affinity = parse_node_affinity(f[10], reader.where());
    }
    pods.push_back(std::move(pod));
  }
  return pods;
}

void write_trace_csv(std::ostream& out, std::span<const Pod> pods) {
  const bool extra = std::any_of(pods.begin(), pods.end(), [](const Pod& p) { return p.requests.gpu != 0 || !p.node_affinity.empty(); });
  out << kTraceHeader << (extra ? kExtraColumns : "") << '\n';
  for (const Pod& p : pods) {
    out << p.arrival_ms << ',' << p.duration_ms << ',' << p.requests.cpu_m << ',' << p.requests.mem_mib << ','
        << p.priority << ',';
    write_pairs(out, p.labels);
    out << ',';
    write_pairs(out, p.node_selector);
    out << ',';
    write_pairs(out, p.tolerations);
    out << ',';
    if (p.anti_affinity) {
      out << p.anti_affinity->topology_key << '|' << p.anti_affinity->match.key << '='
          << p.anti_affinity->match.value;
    }
    if (extra) out << ',' << p.requests.gpu << ',' << format_node_affinity(p.node_affinity);
    out << '\n';
  }
}

std::vector<NodeEvent> read_node_events_csv(std::istream& in, std::string_view source_name) {
  LineReader reader(in, source_name);
  std::string line;
  if (!reader.next(line) || line != kNodeEventsHeader) {
    reader.fail("expected header '" + std::string(kNodeEventsHeader) + "'");
  }
  std::vector<NodeEvent> events;
  while (reader.next(line)) {
    if (line.empty()) continue;
    const auto f = split(line, ',');
    if (f.size() != 3) reader.fail("expected 3 columns, got " + std::to_string(f.size()));
    NodeEvent e;
    e.time_ms = parse_int(f[0], "time_ms", reader);
    if (e.time_ms < 0) reader.fail("time_ms must not be negative");
    if (e.time_ms > kMaxTimeMs) reader.fail("time_ms must be at most " + std::to_string(kMaxTimeMs));
    if (!events.empty() && e.time_ms < events.back().time_ms) reader.fail("time_ms must be non-decreasing");
    if (f[1] == "fail") {
      e.action = NodeEvent::Action::Fail;
    } else if (f[1] == "add") {
      e.action = NodeEvent::Action::Add;
    } else {
      reader.fail("action must be 'fail' or 'add'");
    }
    if (f[2].empty()) reader.fail("target must not be empty");
    e.target = std::string(f[2]);
    events.push_back(std::move(e));
  }
  return events;
}

std::vector<Pod> load_trace(const std::filesystem::path& path) {
  std::ifstream in = open(path);
  return read_trace_csv(in, path.string());
}

std::vector<NodeEvent> load_node_events(const std::filesystem::path& path) {
  std::ifstream in = open(path);
  return read_node_events_csv(in, path.string());
}

}  // namespace ksim
