#include "runtime/docker_runtime.hpp"

#include "runtime/git_checkout.hpp"

#include <boost/process.hpp>
#include <spdlog/spdlog.h>

#include <boost/process/extend.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <unistd.h>

namespace bp = boost::process;

namespace highcube::agent {
namespace {

// Docker publish spec without the protocol suffix: "8080:80" or "10000-30000:10000-30000".
std::string portPublishSpec(const ::highcube::PortMapping& mapping) {
  std::string spec = std::to_string(mapping.host_port());
  if (mapping.host_port_end() > mapping.host_port()) {
    spec += "-" + std::to_string(mapping.host_port_end());
  }
  spec += ":" + std::to_string(mapping.container_port());
  if (mapping.container_port_end() > mapping.container_port()) {
    spec += "-" + std::to_string(mapping.container_port_end());
  }
  return spec;
}

void appendPortPublish(std::vector<std::string>& args, const ::highcube::PortMapping& mapping) {
  if (mapping.host_port() <= 0) {
    return;
  }
  const auto spec = portPublishSpec(mapping);
  const auto& protocol = mapping.protocol();
  if (protocol == "udp") {
    args.push_back("-p");
    args.push_back(spec + "/udp");
    return;
  }
  if (protocol == "both") {
    args.push_back("-p");
    args.push_back(spec + "/tcp");
    args.push_back("-p");
    args.push_back(spec + "/udp");
    return;
  }
  args.push_back("-p");
  args.push_back(spec + "/tcp");
}

// Children stay in this group so one signal kills docker build and the helpers it spawns.
struct ProcessGroup : bp::extend::handler {
  template <typename Executor>
  void on_exec_setup(Executor&) const {
    ::setpgid(0, 0);
  }
};

void killProcessGroup(int pid) {
  if (pid <= 0) {
    return;
  }
  ::kill(-pid, SIGKILL);
  ::kill(pid, SIGKILL);
}

struct VolumeCacheEntry {
  nlohmann::json payload;
  std::chrono::steady_clock::time_point expiresAt;
};

std::mutex volumeCacheMutex;
std::unordered_map<std::string, VolumeCacheEntry> volumeCache;

// Databases need time to flush and close their files; SIGKILL can leave MyISAM tables crashed.
constexpr int kVolumeStopTimeoutSeconds = 120;

// Volume host directories are only ever created, bound or deleted under this root.
constexpr const char* kVolumesRoot = "/var/lib/data";
// The agent is not root, so host directories are created and removed from this image.
constexpr const char* kVolumesHelperImage = "alpine";

std::string applicationVolumeName(int64_t applicationId, const std::string& name) {
  return "highcube-" + std::to_string(applicationId) + "-" + name;
}

// Segments are [A-Za-z0-9][A-Za-z0-9._-]*, which refuses "..", absolute and empty paths.
bool isSafeVolumeHostPath(const std::string& hostPath) {
  if (hostPath.empty() || hostPath.size() > 255) {
    return false;
  }
  std::size_t start = 0;
  while (true) {
    const auto end = hostPath.find('/', start);
    const std::string segment =
        hostPath.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (segment.empty() || segment.size() > 64 ||
        !std::isalnum(static_cast<unsigned char>(segment.front()))) {
      return false;
    }
    for (unsigned char c : segment) {
      if (!std::isalnum(c) && c != '.' && c != '_' && c != '-') {
        return false;
      }
    }
    if (end == std::string::npos) {
      return true;
    }
    start = end + 1;
  }
}

std::string volumeHostDirectory(const std::string& hostPath) {
  return std::string(kVolumesRoot) + "/" + hostPath;
}

double parsePercent(const std::string& value) {
  try {
    return std::stod(value);
  } catch (const std::exception&) {
    return 0.0;
  }
}

// Docker MemUsage looks like "12.3MiB / 1.5GiB"
int64_t parseByteSize(std::string value) {
  while (!value.empty() && value.front() == ' ') {
    value.erase(value.begin());
  }
  while (!value.empty() && value.back() == ' ') {
    value.pop_back();
  }
  if (value.empty()) {
    return 0;
  }
  std::size_t idx = 0;
  while (idx < value.size() &&
         (std::isdigit(static_cast<unsigned char>(value[idx])) || value[idx] == '.')) {
    ++idx;
  }
  double number = 0;
  try {
    number = std::stod(value.substr(0, idx));
  } catch (const std::exception&) {
    return 0;
  }
  std::string unit = value.substr(idx);
  for (char& c : unit) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  double multiplier = 1;
  if (unit == "KB" || unit == "KIB") {
    multiplier = 1024.0;
  } else if (unit == "MB" || unit == "MIB") {
    multiplier = 1024.0 * 1024.0;
  } else if (unit == "GB" || unit == "GIB") {
    multiplier = 1024.0 * 1024.0 * 1024.0;
  } else if (unit == "TB" || unit == "TIB") {
    multiplier = 1024.0 * 1024.0 * 1024.0 * 1024.0;
  }
  return static_cast<int64_t>(number * multiplier);
}

std::string trimRight(std::string value) {
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' ')) {
    value.pop_back();
  }
  return value;
}

// Container names are hc-<application_id>-<replica_id>. Docker may prefix Name with '/'.
bool replicaIdFromContainerName(const std::string& name, int64_t& replicaId) {
  std::string bare = name;
  if (!bare.empty() && bare.front() == '/') {
    bare.erase(bare.begin());
  }
  if (bare.rfind("hc-", 0) != 0) {
    return false;
  }
  const auto lastDash = bare.rfind('-');
  if (lastDash == std::string::npos || lastDash <= 2) {
    return false;
  }
  try {
    std::size_t idx = 0;
    replicaId = std::stoll(bare.substr(lastDash + 1), &idx);
    return idx == bare.size() - lastDash - 1 && replicaId > 0;
  } catch (const std::exception&) {
    return false;
  }
}

struct Ipv4Subnet {
  std::uint32_t network = 0;
  std::uint32_t broadcast = 0;
  std::uint32_t gateway = 0;
  int prefix = 0;
  bool ok = false;
};

std::string trimCopy(std::string value) {
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' ' ||
                            value.back() == '\t')) {
    value.pop_back();
  }
  std::size_t begin = 0;
  while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) {
    ++begin;
  }
  return value.substr(begin);
}

std::optional<std::uint32_t> parseIpv4(const std::string& text) {
  unsigned parts[4] = {};
  char dots[3] = {};
  std::istringstream in(text);
  if (!(in >> parts[0] >> dots[0] >> parts[1] >> dots[1] >> parts[2] >> dots[2] >> parts[3])) {
    return std::nullopt;
  }
  if (dots[0] != '.' || dots[1] != '.' || dots[2] != '.') {
    return std::nullopt;
  }
  char extra = 0;
  if (in >> extra) {
    return std::nullopt;
  }
  for (const unsigned part : parts) {
    if (part > 255) {
      return std::nullopt;
    }
  }
  return (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
}

std::string formatIpv4(std::uint32_t ip) {
  std::ostringstream out;
  out << ((ip >> 24) & 255) << '.' << ((ip >> 16) & 255) << '.' << ((ip >> 8) & 255) << '.'
      << (ip & 255);
  return out.str();
}

// Accepts a.b.c.d/nn with a prefix from 16 to 28. Host bits are masked off.
std::optional<Ipv4Subnet> parseSubnet(const std::string& cidr) {
  const auto slash = cidr.find('/');
  if (slash == std::string::npos) {
    return std::nullopt;
  }
  const auto address = parseIpv4(cidr.substr(0, slash));
  int prefix = 0;
  try {
    prefix = std::stoi(cidr.substr(slash + 1));
  } catch (const std::exception&) {
    return std::nullopt;
  }
  if (!address || prefix < 16 || prefix > 28) {
    return std::nullopt;
  }
  const std::uint32_t mask = 0xFFFFFFFFu << (32 - prefix);
  Ipv4Subnet subnet;
  subnet.network = *address & mask;
  subnet.broadcast = subnet.network | ~mask;
  subnet.gateway = subnet.network + 1;
  subnet.prefix = prefix;
  subnet.ok = subnet.gateway < subnet.broadcast;
  return subnet.ok ? std::optional<Ipv4Subnet>(subnet) : std::nullopt;
}

std::string addressOnly(std::string value) {
  value = trimCopy(std::move(value));
  const auto slash = value.find('/');
  if (slash != std::string::npos) {
    value.resize(slash);
  }
  return value;
}

std::vector<std::string> splitKeep(const std::string& text, char separator) {
  std::vector<std::string> parts;
  std::string current;
  for (const char ch : text) {
    if (ch == separator) {
      parts.push_back(current);
      current.clear();
    } else {
      current.push_back(ch);
    }
  }
  parts.push_back(current);
  return parts;
}

std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::istringstream input(text);
  std::string line;
  while (std::getline(input, line)) {
    line = trimRight(std::move(line));
    if (!line.empty()) {
      lines.push_back(std::move(line));
    }
  }
  return lines;
}

// Docker repository component: [a-z0-9]+(?:(?:[._]|__|-+)[a-z0-9]+)*
std::string sanitizeImageRepository(const std::string& repoUrl, int64_t applicationId) {
  std::string url = repoUrl;
  const auto query = url.find('?');
  if (query != std::string::npos) {
    url.resize(query);
  }
  if (url.size() >= 4 && url.compare(url.size() - 4, 4, ".git") == 0) {
    url.resize(url.size() - 4);
  }
  while (!url.empty() && (url.back() == '/' || url.back() == ':')) {
    url.pop_back();
  }
  const auto slash = url.find_last_of("/:");
  const std::string raw = slash == std::string::npos ? url : url.substr(slash + 1);

  std::string name;
  bool pendingSeparator = false;
  for (unsigned char c : raw) {
    if (std::isupper(c)) {
      c = static_cast<unsigned char>(std::tolower(c));
    }
    if (std::isalnum(c)) {
      if (pendingSeparator && !name.empty()) {
        name.push_back('-');
      }
      pendingSeparator = false;
      name.push_back(static_cast<char>(c));
    } else if (!name.empty()) {
      pendingSeparator = true;
    }
  }
  if (name.size() > 200) {
    name.resize(200);
    while (!name.empty() && name.back() == '-') {
      name.pop_back();
    }
  }
  if (name.empty()) {
    name = "app-" + std::to_string(applicationId);
  }
  return name;
}

int64_t directorySizeBytes(const std::string& path) {
  bp::ipstream out;
  const int code =
      bp::system(bp::search_path("du"), "-sb", path, bp::std_out > out, bp::std_err > bp::null);
  if (code != 0) {
    return 0;
  }
  std::string line;
  std::getline(out, line);
  try {
    return std::stoll(line);
  } catch (const std::exception&) {
    return 0;
  }
}

// cpuPart is docker stats CPUPerc ("1.23%"), memPart its MemUsage ("12MiB / 1GiB").
std::string containerStatsPayload(std::string cpuPart, const std::string& memPart,
                                  int64_t diskBytes, int restartCount,
                                  const std::string& mountsRaw) {
  while (!cpuPart.empty() && cpuPart.back() == '%') {
    cpuPart.pop_back();
  }
  const auto slash = memPart.find('/');
  const std::string usedPart = slash == std::string::npos ? memPart : memPart.substr(0, slash);
  const std::string totalPart = slash == std::string::npos ? "" : memPart.substr(slash + 1);

  nlohmann::json volumes = nlohmann::json::array();
  const auto mounts = nlohmann::json::parse(mountsRaw, nullptr, false);
  if (mounts.is_array()) {
    const auto now = std::chrono::steady_clock::now();
    for (const auto& mount : mounts) {
      if (!mount.is_object() || mount.value("Type", "") != "volume") {
        continue;
      }
      const std::string volName = mount.value("Name", "");
      const std::string hostPath = mount.value("Source", "");
      nlohmann::json item = {{"name", volName},
                             {"mountPath", mount.value("Destination", "")},
                             {"dockerName", volName},
                             {"hostPath", hostPath},
                             {"sizeBytes", nullptr}};
      if (!hostPath.empty()) {
        std::lock_guard lock(volumeCacheMutex);
        auto it = volumeCache.find(volName);
        if (it != volumeCache.end() && it->second.expiresAt > now) {
          item = it->second.payload;
          item["mountPath"] = mount.value("Destination", "");
        } else {
          item["sizeBytes"] = directorySizeBytes(hostPath);
          volumeCache[volName] = VolumeCacheEntry{item, now + std::chrono::minutes(5)};
        }
      }
      volumes.push_back(item);
    }
  }

  nlohmann::json payload = {
      {"cpuPercent", parsePercent(cpuPart)},
      {"memoryUsedBytes", parseByteSize(usedPart)},
      {"memoryLimitBytes", parseByteSize(totalPart)},
      {"diskUsedBytes", diskBytes},
      {"restartCount", restartCount},
      {"volumes", volumes},
  };
  return payload.dump();
}

}  // namespace

DockerRuntime::DockerRuntime(std::string dataDir) : dataDir_(std::move(dataDir)) {}

void DockerRuntime::ensureNetwork(const std::string& subnet) {
  if (dockerCode({"network", "inspect", "highcube"}) == 0) {
    return;
  }
  std::vector<std::string> args = {"network", "create", "--attachable"};
  if (const auto parsed = parseSubnet(trimCopy(subnet))) {
    args.push_back("--subnet");
    args.push_back(formatIpv4(parsed->network) + "/" + std::to_string(parsed->prefix));
  }
  args.push_back("highcube");
  if (dockerCode(args) != 0) {
    spdlog::error("failed to create the highcube network");
  }
}

std::string DockerRuntime::allocateHighcubeIp(const std::string& preferred) const {
  std::string cidr;
  std::string gatewayText;
  {
    const auto lines = splitLines(docker(
        {"network", "inspect", "--format",
         "{{range .IPAM.Config}}{{.Subnet}} {{.Gateway}}{{println}}{{end}}", "highcube"}));
    if (!lines.empty()) {
      std::istringstream row(lines.front());
      row >> cidr >> gatewayText;
    }
  }
  const auto subnet = parseSubnet(cidr);
  if (!subnet) {
    spdlog::error("highcube network has no usable IPv4 subnet ({})", cidr);
    return "";
  }
  std::unordered_set<std::string> used;
  const auto assigned = docker(
      {"network", "inspect", "--format", "{{range .Containers}}{{.IPv4Address}} {{end}}", "highcube"});
  std::istringstream assignedStream(assigned);
  std::string token;
  while (assignedStream >> token) {
    const auto ip = addressOnly(token);
    if (parseIpv4(ip)) {
      used.insert(ip);
    }
  }
  const auto gatewayIp = parseIpv4(addressOnly(gatewayText));
  const std::uint32_t gateway = gatewayIp ? *gatewayIp : subnet->gateway;
  const auto wanted = addressOnly(preferred);
  if (const auto preferredIp = parseIpv4(wanted)) {
    const bool inside = *preferredIp > subnet->network && *preferredIp < subnet->broadcast &&
                        *preferredIp != gateway;
    if (inside && used.count(wanted) == 0) {
      return wanted;
    }
  }
  for (std::uint32_t ip = subnet->network + 1; ip < subnet->broadcast; ++ip) {
    if (ip == gateway) {
      continue;
    }
    const auto text = formatIpv4(ip);
    if (used.count(text) == 0) {
      return text;
    }
  }
  spdlog::error("highcube network {} has no free address", cidr);
  return "";
}

void DockerRuntime::pinContainer(const std::string& containerId) const {
  if (containerId.empty()) {
    return;
  }
  const auto raw = trimCopy(docker(
      {"inspect", "--format",
       "{{.Name}}|{{with index .NetworkSettings.Networks \"highcube\"}}{{.IPAddress}}|{{if .IPAMConfig}}{{.IPAMConfig.IPv4Address}}{{end}}|{{range .Aliases}}{{.}} {{end}}{{end}}",
       containerId}));
  const auto parts = splitKeep(raw, '|');
  if (parts.size() < 4) {
    return;
  }
  const auto name = parts[0].empty() || parts[0][0] != '/' ? parts[0] : parts[0].substr(1);
  const auto current = addressOnly(parts[1]);
  const auto requested = addressOnly(parts[2]);
  if (!parseIpv4(current) || !requested.empty()) {
    return;
  }
  std::vector<std::string> connectArgs = {"network", "connect", "--ip", current};
  std::istringstream aliases(parts[3]);
  std::string alias;
  while (aliases >> alias) {
    if (alias == name || alias == containerId || alias == containerId.substr(0, 12)) {
      continue;
    }
    connectArgs.push_back("--alias");
    connectArgs.push_back(alias);
  }
  connectArgs.push_back("highcube");
  connectArgs.push_back(containerId);
  if (dockerCode({"network", "disconnect", "highcube", containerId}) != 0) {
    spdlog::warn("could not detach {} from highcube to pin {}", name, current);
    return;
  }
  if (dockerCode(connectArgs) != 0) {
    spdlog::error("could not pin {} to {}; attaching it again without a fixed address", name, current);
    dockerCode({"network", "connect", "highcube", containerId});
    return;
  }
  spdlog::info("pinned {} to {}", name, current);
}

void DockerRuntime::pinHighcubeIps(bool enabled, const std::string& subnet) {
  if (!enabled) {
    return;
  }
  std::lock_guard lock(networkMutex_);
  ensureNetwork(subnet);
  const auto ids = splitLines(docker({"ps", "-aq", "--filter", "network=highcube"}));
  for (const auto& id : ids) {
    pinContainer(id);
  }
}

bool DockerRuntime::isHostPortFree(int port) const {
  if (port <= 0 || port > 65535) {
    return false;
  }
  bp::ipstream out;
  bp::system(bp::search_path("ss"), "-ltn", bp::std_out > out, bp::std_err > bp::null);
  std::string line;
  const std::string needle = ":" + std::to_string(port);
  while (std::getline(out, line)) {
    // Match :8080 as a listen address token (avoid matching :80800).
    const auto pos = line.find(needle);
    if (pos == std::string::npos) {
      continue;
    }
    const auto end = pos + needle.size();
    if (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end]))) {
      continue;
    }
    return false;
  }
  return true;
}

void DockerRuntime::releaseApplicationHostPorts(int64_t applicationId,
                                                const std::vector<int>& hostPorts,
                                                const LogCallback& logCb) const {
  if (hostPorts.empty()) {
    return;
  }
  const std::string listing =
      docker({"ps", "--filter", "label=highcube.application=" + std::to_string(applicationId),
              "--format", "{{.ID}}\t{{.Names}}\t{{.Ports}}"});
  for (const auto& line : splitLines(listing)) {
    const auto first = line.find('\t');
    if (first == std::string::npos) {
      continue;
    }
    const auto second = line.find('\t', first + 1);
    const std::string id = line.substr(0, first);
    const std::string name = second == std::string::npos
                                 ? line.substr(first + 1)
                                 : line.substr(first + 1, second - first - 1);
    const std::string ports = second == std::string::npos ? std::string() : line.substr(second + 1);
    bool holds = false;
    for (const int port : hostPorts) {
      const std::string needle = ":" + std::to_string(port) + "->";
      if (ports.find(needle) != std::string::npos) {
        holds = true;
        break;
      }
    }
    if (!holds || id.empty()) {
      continue;
    }
    if (logCb) {
      logCb("deploy", "Stopping previous container " + name +
                          " so the configured host port can be published\n");
    }
    removeContainer(id);
  }
}

bool DockerRuntime::mountsVolume(const std::string& container) const {
  const auto mounts = nlohmann::json::parse(
      trimRight(docker({"container", "inspect", "--format", "{{json .Mounts}}", container})), nullptr,
      false);
  if (!mounts.is_array()) {
    return false;
  }
  for (const auto& mount : mounts) {
    if (mount.is_object() && mount.value("Type", "") == "volume") {
      return true;
    }
  }
  return false;
}

void DockerRuntime::removeContainer(const std::string& container) const {
  if (mountsVolume(container)) {
    dockerCode({"stop", "--time", std::to_string(kVolumeStopTimeoutSeconds), container});
  }
  dockerCode({"rm", "-f", container});
}

std::optional<std::string> DockerRuntime::volumeDevice(const std::string& volumeName) const {
  if (dockerCode({"volume", "inspect", volumeName}) != 0) {
    return std::nullopt;
  }
  std::string device = trimRight(
      docker({"volume", "inspect", "--format", "{{index .Options \"device\"}}", volumeName}));
  if (device == "<no value>") {
    device.clear();
  }
  return device;
}

int DockerRuntime::runVolumesHelper(const std::vector<std::string>& command) const {
  std::vector<std::string> args = {"run",  "--rm", "--network", "none", "-v",
                                   std::string(kVolumesRoot) + ":/hc-data", kVolumesHelperImage};
  args.insert(args.end(), command.begin(), command.end());
  return dockerCode(args);
}

void DockerRuntime::ensureBoundVolume(const std::string& volumeName,
                                      const std::string& hostPath) const {
  if (!isSafeVolumeHostPath(hostPath)) {
    throw std::runtime_error("refusing volume host directory outside " +
                             std::string(kVolumesRoot) + ": " + hostPath);
  }
  const std::string directory = volumeHostDirectory(hostPath);
  if (const auto device = volumeDevice(volumeName)) {
    if (*device == directory) {
      return;
    }
    throw std::runtime_error("Docker volume " + volumeName + " already exists on this server " +
                             (device->empty() ? "with Docker-managed data"
                                              : "bound to " + *device) +
                             ", not to " + directory);
  }
  // A named volume (not a plain bind mount) keeps Docker copying the image's files and
  // ownership into the empty directory on first start.
  if (runVolumesHelper({"mkdir", "-p", "/hc-data/" + hostPath}) != 0) {
    throw std::runtime_error("cannot create host directory " + directory);
  }
  if (dockerCode({"volume", "create", "--driver", "local", "--opt", "type=none", "--opt", "o=bind",
                  "--opt", "device=" + directory, volumeName}) != 0) {
    throw std::runtime_error("cannot create Docker volume " + volumeName + " bound to " +
                             directory);
  }
}

std::string DockerRuntime::docker(const std::vector<std::string>& args) const {
  bp::ipstream out;
  bp::child c(bp::search_path("docker"), bp::args(args), bp::std_out > out,
              bp::std_err > bp::null);
  // Drain before waiting: output larger than the pipe buffer would block docker forever.
  std::stringstream ss;
  ss << out.rdbuf();
  c.wait();
  return ss.str();
}

int DockerRuntime::dockerCode(const std::vector<std::string>& args) const {
  return bp::system(bp::search_path("docker"), bp::args(args), bp::std_out > bp::null,
                    bp::std_err > bp::null);
}

bool DockerRuntime::isCancelled(int64_t replicaId) const {
  std::lock_guard lock(cancelMutex_);
  return cancelledReplicas_.count(replicaId) > 0;
}

bool DockerRuntime::consumeCancelled(int64_t replicaId) const {
  std::lock_guard lock(cancelMutex_);
  return cancelledReplicas_.erase(replicaId) > 0;
}

void DockerRuntime::attachProcess(int64_t replicaId, int pid) const {
  bool killNow = false;
  {
    std::lock_guard lock(cancelMutex_);
    activePids_[replicaId] = pid;
    killNow = cancelledReplicas_.count(replicaId) > 0;
  }
  if (killNow) {
    killProcessGroup(pid);
  }
}

void DockerRuntime::detachProcess(int64_t replicaId, int pid) const {
  std::lock_guard lock(cancelMutex_);
  const auto it = activePids_.find(replicaId);
  if (it == activePids_.end()) {
    return;
  }
  if (pid == 0 || it->second == pid) {
    activePids_.erase(it);
  }
}

void DockerRuntime::abortReplica(int64_t replicaId) const {
  int pid = 0;
  {
    std::lock_guard lock(cancelMutex_);
    cancelledReplicas_.insert(replicaId);
    const auto it = activePids_.find(replicaId);
    if (it != activePids_.end()) {
      pid = it->second;
    }
  }
  killProcessGroup(pid);
}

int DockerRuntime::dockerStreaming(const std::vector<std::string>& args, const LogCallback& logCb,
                                   const std::string& phase, int64_t replicaId) const {
  if (replicaId > 0 && isCancelled(replicaId)) {
    return 130;
  }
  bp::ipstream out;
  // Merge stderr into stdout so docker build progress is captured without pipe deadlocks.
  // A new process group lets stop kill the client and every helper it spawned.
  bp::child child(bp::search_path("docker"), bp::args(args), ProcessGroup(),
                  (bp::std_out & bp::std_err) > out);
  const int pid = static_cast<int>(child.id());
  if (replicaId > 0) {
    attachProcess(replicaId, pid);
  }
  int code = 1;
  try {
    std::string line;
    while (std::getline(out, line)) {
      if (logCb) {
        logCb(phase, line + "\n");
      }
      if (replicaId > 0 && isCancelled(replicaId)) {
        killProcessGroup(pid);
        break;
      }
    }
    if (child.running()) {
      child.wait();
    }
    code = child.exit_code();
  } catch (...) {
    killProcessGroup(pid);
    if (child.running()) {
      child.wait();
    }
    if (replicaId > 0) {
      detachProcess(replicaId, pid);
    }
    throw;
  }
  if (replicaId > 0) {
    detachProcess(replicaId, pid);
  }
  return code;
}

void DockerRuntime::handleDeploy(const ::highcube::DeployReplica& order, StatusCallback cb,
                                 LogCallback logCb) {
  ::highcube::ContainerStatus status;
  status.set_replica_id(order.replica_id());
  status.set_desired_state("running");
  const std::string imagePrefix = "docker://";
  const bool pullImage = order.repo_url().rfind(imagePrefix, 0) == 0;
  status.set_status("building");
  status.set_message(pullImage ? "pulling image" : "cloning repository");
  cb(status);
  if (logCb && !pullImage) {
    logCb("deploy", "Cloning repository...\n");
  }

  const auto cancelled = [&]() {
    if (!consumeCancelled(order.replica_id())) {
      return false;
    }
    removeReplicaContainer(order.application_id(), order.replica_id(), status.container_id());
    status.set_status("stopped");
    status.set_desired_state("stopped");
    status.set_message("deploy cancelled");
    if (logCb) {
      logCb("build", "Deploy cancelled\n");
      logCb("deploy", "Deploy cancelled\n");
    }
    cb(status);
    return true;
  };

  try {
    std::string image;
    if (pullImage) {
      // Prebuilt app image: pull the registry reference and run it.
      image = order.repo_url().substr(imagePrefix.size());
      if (image.empty() || image.find(' ') != std::string::npos ||
          image.find('\n') != std::string::npos || image.find("..") != std::string::npos) {
        throw std::runtime_error("invalid image reference");
      }
      if (logCb) {
        logCb("deploy", "Pulling image " + image + "\n");
      }
      const int pullCode = dockerStreaming({"pull", image}, logCb, "deploy", order.replica_id());
      if (cancelled()) {
        return;
      }
      if (pullCode != 0) {
        status.set_status("failed");
        status.set_message("docker pull failed");
        if (logCb) {
          logCb("deploy", "docker pull failed\n");
        }
        cb(status);
        return;
      }
    } else {
      auto checkout = checkoutRepository(
          dataDir_, order.application_id(), order.deployment_id(), order.repo_url(), order.branch(),
          order.commit_sha(), order.deploy_key_private(), order.git_access_token(),
          [this, replicaId = order.replica_id()](int pid) {
            if (pid > 0) {
              attachProcess(replicaId, pid);
            } else {
              detachProcess(replicaId, 0);
            }
          },
          [this, replicaId = order.replica_id()]() { return isCancelled(replicaId); });
      if (cancelled()) {
        return;
      }
      status.set_git_sha(checkout.commitSha);
      status.set_git_message(checkout.commitMessage);
      status.set_message("building image");
      cb(status);
      image = sanitizeImageRepository(order.repo_url(), order.application_id()) + ":" +
              std::to_string(order.deployment_id());
      if (logCb) {
        logCb("deploy", "Checked out " + checkout.commitSha.substr(0, 12) + " " +
                            checkout.commitMessage + "\n");
        logCb("build", "Building image " + image + "\n");
      }
      std::filesystem::path context = checkout.path;
      if (order.base_directory() != "/" && !order.base_directory().empty()) {
        context /= order.base_directory().front() == '/' ? order.base_directory().substr(1)
                                                         : order.base_directory();
      }
      const auto dockerfile = context / order.dockerfile_path();
      std::vector<std::string> buildArgs = {
          "build",
          "--label",
          "highcube.application=" + std::to_string(order.application_id()),
          "-t",
          image,
          "-f",
          dockerfile.string()};
      if (order.no_cache()) {
        buildArgs.push_back("--no-cache");
      }
      buildArgs.push_back(context.string());
      const int buildCode = dockerStreaming(buildArgs, logCb, "build", order.replica_id());
      if (cancelled()) {
        return;
      }
      if (buildCode != 0) {
        status.set_status("failed");
        status.set_message("docker build failed");
        if (logCb) {
          logCb("build", "docker build failed\n");
          logCb("deploy", "Build failed\n");
        }
        cb(status);
        return;
      }
    }

    const bool hasVolumes = order.volumes_size() > 0;
    const std::string name =
        "hc-" + std::to_string(order.application_id()) + "-" + std::to_string(order.replica_id());
    // Checked before the previous container goes away, so a wrong binding keeps it running.
    for (const auto& volume : order.volumes()) {
      if (volume.host_path().empty()) {
        continue;
      }
      ensureBoundVolume(applicationVolumeName(order.application_id(), volume.name()),
                        volume.host_path());
      if (logCb) {
        logCb("deploy", "Volume " + volume.name() + ": host " +
                            volumeHostDirectory(volume.host_path()) + " -> container " +
                            volume.mount_path() + "\n");
      }
    }
    if (hasVolumes) {
      // A volume app runs a single replica: anything else of this application on this host
      // is the previous generation and must release the volume before the new one starts.
      const auto previous =
          splitLines(docker({"ps", "-aq", "--no-trunc", "--filter",
                             "label=highcube.application=" + std::to_string(order.application_id())}));
      for (const auto& container : previous) {
        if (logCb) {
          logCb("deploy", "Stopping previous container " + container.substr(0, 12) +
                              " before reusing its volumes\n");
        }
        removeContainer(container);
      }
      removeContainer(name);
    }

    std::vector<std::string> runArgs = {
        "run",
        "-d",
        "--name",
        name,
        "--label",
        "highcube.application=" + std::to_string(order.application_id()),
        "--label",
        "highcube.deployment=" + std::to_string(order.deployment_id()),
        "--restart",
        "unless-stopped",
        "--network",
        "highcube",
        "--network-alias",
        order.network_alias()};
    // Pass the host NVIDIA GPU into the container when the application opts in.
    // Requires the nvidia-container-toolkit on this server; without it docker
    // run fails and the deploy is reported as failed (surfaced in the logs).
    if (order.use_gpu()) {
      runArgs.push_back("--gpus");
      runArgs.push_back("all");
    }
    for (const auto& [key, value] : order.env()) {
      runArgs.push_back("-e");
      runArgs.push_back(key + "=" + value);
    }
    for (const auto& volume : order.volumes()) {
      runArgs.push_back("-v");
      runArgs.push_back(applicationVolumeName(order.application_id(), volume.name()) + ":" +
                        volume.mount_path());
    }
    if (hasVolumes) {
      // Also honoured when dockerd stops containers on shutdown.
      runArgs.push_back("--stop-timeout");
      runArgs.push_back(std::to_string(kVolumeStopTimeoutSeconds));
    }

    int hostPort = 0;
    bool fixedHostPorts = false;
    {
      // Ports are only published to the host when explicitly configured. A mapping with
      // host_port == 0 is ignored (the container stays reachable only on the internal
      // highcube network via its alias). Nothing is auto-published and no random port is
      // picked. A fixed port still held by a previous container of this application is freed
      // first, which causes a brief downtime.
      std::vector<int> requestedFixed;
      for (const auto& mapping : order.port_mappings()) {
        // A range is published as one docker -p argument. Probing every port in a span
        // such as 10000-30000 is not practical; docker reports the bind failure.
        if (mapping.host_port() > 0 && mapping.host_port_end() <= mapping.host_port()) {
          requestedFixed.push_back(mapping.host_port());
        }
      }
      std::vector<int> busyFixed;
      for (const int port : requestedFixed) {
        if (!isHostPortFree(port)) {
          busyFixed.push_back(port);
        }
      }
      if (!busyFixed.empty()) {
        releaseApplicationHostPorts(order.application_id(), busyFixed, logCb);
      }
      for (const auto& mapping : order.port_mappings()) {
        if (mapping.host_port() <= 0) {
          continue;  // not published to the host
        }
        fixedHostPorts = true;
        // Nginx reaches the app through one TCP port. Ranges and UDP-only mappings
        // are published, but they are not the HTTP upstream.
        const bool singleTcp = mapping.host_port_end() <= mapping.host_port() &&
                               mapping.protocol() != "udp";
        if (hostPort == 0 && singleTcp) {
          hostPort = mapping.host_port();
        }
        appendPortPublish(runArgs, mapping);
      }
    }

    if (order.health_check_type() == "http") {
      const std::string cmd =
          "curl -f http://localhost:" + std::to_string(order.ports_exposes()) +
          order.health_check_path() + " || wget -q -O /dev/null http://localhost:" +
          std::to_string(order.ports_exposes()) + order.health_check_path();
      runArgs.push_back("--health-cmd");
      runArgs.push_back(cmd);
      runArgs.push_back("--health-interval");
      runArgs.push_back("30s");
      runArgs.push_back("--health-timeout");
      runArgs.push_back("5s");
      runArgs.push_back("--health-retries");
      runArgs.push_back("3");
      runArgs.push_back("--health-start-period");
      runArgs.push_back("20s");
    } else if (order.health_check_type() == "cmd") {
      runArgs.push_back("--health-cmd");
      runArgs.push_back(order.health_check_command());
      runArgs.push_back("--health-interval");
      runArgs.push_back("30s");
      runArgs.push_back("--health-timeout");
      runArgs.push_back("5s");
      runArgs.push_back("--health-retries");
      runArgs.push_back("3");
      runArgs.push_back("--health-start-period");
      runArgs.push_back("20s");
    }

    int runCode = 0;
    {
      // Hold the lock through docker run so two replicas cannot take the same address.
      std::unique_lock lock(networkMutex_, std::defer_lock);
      if (order.fixed_ip()) {
        lock.lock();
        ensureNetwork(order.network_subnet());
        const auto ip = allocateHighcubeIp(order.container_ip());
        if (ip.empty()) {
          status.set_status("failed");
          status.set_message("no free address on the highcube network");
          if (logCb) {
            logCb("deploy", "No free address on the highcube network\n");
          }
          cb(status);
          return;
        }
        runArgs.push_back("--ip");
        runArgs.push_back(ip);
        if (logCb) {
          logCb("deploy", "Fixed address " + ip + "\n");
        }
      } else {
        ensureNetwork();
      }
      runArgs.push_back(image);
      if (cancelled()) {
        return;
      }
      status.set_status("starting");
      status.set_message("starting container");
      cb(status);
      if (logCb) {
        logCb("deploy", "Starting container " + name + "\n");
      }
      runCode = dockerStreaming(runArgs, logCb, "deploy", order.replica_id());
    }
    if (cancelled()) {
      return;
    }
    if (runCode != 0) {
      removeContainer(name);
      status.set_status("failed");
      std::string failure = "docker run failed";
      if (fixedHostPorts) {
        std::string busy;
        for (const auto& mapping : order.port_mappings()) {
          if (mapping.host_port() <= 0) {
            continue;
          }
          if (mapping.host_port_end() > mapping.host_port()) {
            if (!busy.empty()) {
              busy += ", ";
            }
            busy += portPublishSpec(mapping);
            continue;
          }
          if (!isHostPortFree(mapping.host_port())) {
            if (!busy.empty()) {
              busy += ", ";
            }
            busy += std::to_string(mapping.host_port());
          }
        }
        if (!busy.empty()) {
          failure = "configured host port is in use: " + busy;
        }
      }
      status.set_message(failure);
      if (logCb) {
        logCb("deploy", failure + "\n");
      }
      cb(status);
      return;
    }

    const auto id = docker({"inspect", "--format", "{{.Id}}", name});
    std::string containerId = id;
    while (!containerId.empty() && (containerId.back() == '\n' || containerId.back() == '\r')) {
      containerId.pop_back();
    }
    status.set_container_id(containerId);
    if (const std::string ip = highcubeIp(containerId); !ip.empty()) {
      status.set_container_ip(ip);
    }
    if (hostPort > 0) {
      status.set_host_port(hostPort);
    }

    const std::string health = waitWhileStarting(
        containerId, [this, replicaId = order.replica_id()]() { return isCancelled(replicaId); });
    if (health == "healthy" || health == "running") {
      status.set_status(health == "healthy" ? "healthy" : "running");
      status.set_message("replica ready");
      if (logCb) {
        logCb("deploy", "Replica ready (" + status.status() + ")\n");
      }
    } else if (health == "unhealthy") {
      status.set_status("unhealthy");
      status.set_message("health check failed");
      if (logCb) {
        logCb("deploy", "Health check failed\n");
      }
    } else {
      status.set_status(health.empty() ? "running" : health);
      status.set_message("container started");
      if (logCb) {
        logCb("deploy", "Container started (" + status.status() + ")\n");
      }
    }
    if (cancelled()) {
      return;
    }
    removePreviousApplicationImages(order.application_id(), order.deployment_id(), image, containerId);
    cb(status);
  } catch (const std::exception& ex) {
    if (cancelled()) {
      return;
    }
    status.set_status("failed");
    status.set_message(ex.what());
    if (logCb) {
      logCb("deploy", std::string(ex.what()) + "\n");
    }
    cb(status);
  }
}

void DockerRuntime::removePreviousApplicationImages(int64_t applicationId, int64_t deploymentId,
                                                     const std::string& currentImage,
                                                     const std::string& currentContainerId) const {
  const auto canonical = [](std::string id) {
    id = trimRight(std::move(id));
    const std::string prefix = "sha256:";
    if (id.rfind(prefix, 0) == 0) {
      id.erase(0, prefix.size());
    }
    if (id == "<no value>") {
      return std::string();
    }
    return id;
  };

  const std::string currentImageId = canonical(docker({"inspect", "--format", "{{.Id}}", currentImage}));
  const std::string currentContainer = canonical(currentContainerId);
  const std::string appId = std::to_string(applicationId);
  const std::string deploymentIdText = std::to_string(deploymentId);
  const std::string namePrefix = "/hc-" + appId + "-";

  std::unordered_set<std::string> oldImageIds;
  auto collect = [&](const std::string& text) {
    for (const auto& line : splitLines(text)) {
      const auto id = canonical(line);
      if (!id.empty() && id != currentImageId) {
        oldImageIds.insert(id);
      }
    }
  };
  collect(docker({"images", "--no-trunc", "--filter", "label=highcube.application=" + appId,
                  "--format", "{{.ID}}"}));
  collect(docker({"images", "--no-trunc", "highcube-" + appId, "--format", "{{.ID}}"}));

  for (const auto& imageId : oldImageIds) {
    const auto users =
        splitLines(docker({"ps", "-aq", "--no-trunc", "--filter", "ancestor=" + imageId}));
    for (const auto& containerId : users) {
      if (canonical(containerId) == currentContainer) {
        continue;
      }
      const auto containerName = trimRight(docker({"inspect", "--format", "{{.Name}}", containerId}));
      const auto deploymentLabel = canonical(docker(
          {"inspect", "--format", "{{index .Config.Labels \"highcube.deployment\"}}", containerId}));
      const auto applicationLabel = canonical(docker(
          {"inspect", "--format", "{{index .Config.Labels \"highcube.application\"}}", containerId}));
      const bool sameApp =
          applicationLabel == appId || containerName.rfind(namePrefix, 0) == 0;
      const bool sameDeployment = deploymentLabel == deploymentIdText;
      if (sameApp && !sameDeployment) {
        removeContainer(containerId);
      }
    }
    dockerCode({"rmi", imageId});
  }
}

void DockerRuntime::removeReplicaContainer(int64_t applicationId, int64_t replicaId,
                                            const std::string& containerId) const {
  if (!containerId.empty()) {
    removeContainer(containerId);
  }
  if (applicationId > 0 && replicaId > 0) {
    removeContainer("hc-" + std::to_string(applicationId) + "-" + std::to_string(replicaId));
    return;
  }
  if (replicaId <= 0) {
    return;
  }
  const auto names = splitLines(docker({"ps", "-a", "--format", "{{.Names}}"}));
  for (const auto& name : names) {
    int64_t parsed = 0;
    if (replicaIdFromContainerName(name, parsed) && parsed == replicaId) {
      removeContainer(name);
    }
  }
}

void DockerRuntime::removeUnkeptReplicas(const std::vector<int64_t>& keepReplicaIds) const {
  const std::unordered_set<int64_t> keep(keepReplicaIds.begin(), keepReplicaIds.end());
  const auto names = splitLines(docker({"ps", "-a", "--format", "{{.Names}}"}));
  for (const auto& name : names) {
    int64_t replicaId = 0;
    if (!replicaIdFromContainerName(name, replicaId) || keep.count(replicaId) != 0) {
      continue;
    }
    spdlog::info("removing container {} because replica {} is not desired", name, replicaId);
    removeContainer(name);
  }
}

void DockerRuntime::handleStop(const ::highcube::StopReplica& order, StatusCallback cb) {
  // Kill git clone, docker build, docker pull and docker run immediately. The flag
  // also stops the deploy thread from starting the container after the process dies.
  if (order.replica_id() > 0) {
    abortReplica(order.replica_id());
  }
  removeReplicaContainer(order.application_id(), order.replica_id(), order.container_id());
  ::highcube::ContainerStatus status;
  status.set_replica_id(order.replica_id());
  status.set_container_id(order.container_id());
  status.set_status("stopped");
  status.set_desired_state("stopped");
  cb(status);
}

void DockerRuntime::handleRestart(const ::highcube::RestartReplica& order, StatusCallback cb) {
  if (order.fixed_ip() && !order.container_id().empty()) {
    std::lock_guard lock(networkMutex_);
    // Pin first: a dynamic address can move when the container starts again.
    pinContainer(order.container_id());
  }
  if (!order.container_id().empty()) {
    dockerCode({"restart", order.container_id()});
  }
  ::highcube::ContainerStatus status;
  status.set_replica_id(order.replica_id());
  status.set_container_id(order.container_id());
  if (const std::string ip = highcubeIp(order.container_id()); !ip.empty()) {
    status.set_container_ip(ip);
  }
  status.set_status(waitWhileStarting(order.container_id()));
  status.set_desired_state("running");
  cb(status);
}

void DockerRuntime::deleteVolume(const std::string& volumeName, const std::string& hostPath) {
  if (hostPath.empty()) {
    dockerCode({"volume", "rm", "-f", volumeName});
    return;
  }
  if (!isSafeVolumeHostPath(hostPath)) {
    spdlog::error("refusing to delete volume host directory {}", hostPath);
    return;
  }
  // Every agent receives the order; only the one where Docker bound this volume to the
  // directory owns those files.
  const std::string directory = volumeHostDirectory(hostPath);
  const auto device = volumeDevice(volumeName);
  if (!device || *device != directory) {
    return;
  }
  if (dockerCode({"volume", "rm", volumeName}) != 0) {
    spdlog::error("volume {} is still in use; {} was kept", volumeName, directory);
    return;
  }
  if (runVolumesHelper({"rm", "-rf", "/hc-data/" + hostPath}) != 0) {
    spdlog::error("failed to delete {}", directory);
  }
}

void DockerRuntime::renameVolume(const std::string& fromName, const std::string& toName,
                                 const std::string& hostPath) {
  if (fromName.empty() || toName.empty() || fromName == toName) {
    return;
  }
  if (!hostPath.empty()) {
    // The files stay in the host directory; only the Docker volume bound to it is renamed.
    if (!isSafeVolumeHostPath(hostPath)) {
      throw std::runtime_error("refusing volume host directory " + hostPath);
    }
    const auto device = volumeDevice(fromName);
    if (!device || *device != volumeHostDirectory(hostPath)) {
      return;
    }
    if (dockerCode({"volume", "rm", fromName}) != 0) {
      throw std::runtime_error("volume is still in use: " + fromName);
    }
    ensureBoundVolume(toName, hostPath);
    return;
  }
  // No-op when the source volume was never created on this host.
  if (dockerCode({"volume", "inspect", fromName}) != 0) {
    return;
  }
  if (dockerCode({"volume", "inspect", toName}) == 0) {
    throw std::runtime_error("target volume already exists: " + toName);
  }
  if (dockerCode({"volume", "create", toName}) != 0) {
    throw std::runtime_error("failed to create volume: " + toName);
  }
  const int copyCode = dockerCode({"run", "--rm", "-v", fromName + ":/from:ro", "-v",
                                   toName + ":/to", "alpine", "sh", "-c", "cp -a /from/. /to/"});
  if (copyCode != 0) {
    dockerCode({"volume", "rm", "-f", toName});
    throw std::runtime_error("failed to copy volume data from " + fromName + " to " + toName);
  }
  dockerCode({"volume", "rm", "-f", fromName});
}

std::string DockerRuntime::inspectStatus(const std::string& containerId) {
  if (containerId.empty()) {
    return "";
  }
  auto health = docker({"inspect", "--format",
                        "{{if .State.Health}}{{.State.Health.Status}}{{else}}{{.State.Status}}{{end}}",
                        containerId});
  while (!health.empty() && (health.back() == '\n' || health.back() == '\r')) {
    health.pop_back();
  }
  return health;
}

std::string DockerRuntime::highcubeIp(const std::string& containerId) const {
  // nginx (on the admin host) proxies public hostnames to this IP, so no host port
  // needs to be published.
  std::string ip = docker({"inspect", "--format",
                           "{{with index .NetworkSettings.Networks \"highcube\"}}{{.IPAddress}}{{end}}",
                           containerId});
  while (!ip.empty() && (ip.back() == '\n' || ip.back() == '\r' || ip.back() == ' ')) {
    ip.pop_back();
  }
  return ip;
}

std::string DockerRuntime::waitWhileStarting(const std::string& containerId,
                                                 const std::function<bool()>& cancelled) {
  // 30s interval + 3 retries of up to 5s each; 150s also covers a slow first start.
  std::string health = inspectStatus(containerId);
  for (int i = 0; i < 75 && health == "starting"; ++i) {
    if (cancelled && cancelled()) {
      return "stopped";
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    if (cancelled && cancelled()) {
      return "stopped";
    }
    health = inspectStatus(containerId);
  }
  return health;
}

std::string DockerRuntime::containerStatsJson(const std::string& containerId) {
  if (containerId.empty()) {
    return "{}";
  }
  const auto payloads = containerStatsByName({containerId});
  return payloads.empty() ? "{}" : payloads.begin()->second;
}

std::unordered_map<std::string, std::string> DockerRuntime::containerStatsByName(
    const std::vector<std::string>& containers) {
  std::unordered_map<std::string, std::string> payloads;
  if (containers.empty()) {
    return payloads;
  }
  // docker stats --no-stream samples for about two seconds per call. Without arguments it
  // samples every running container in that single window, and a container that exits
  // meanwhile cannot make the whole call fail.
  std::unordered_map<std::string, std::pair<std::string, std::string>> usage;
  for (const auto& line : splitLines(docker(
           {"stats", "--no-stream", "--format", "{{.Name}}|{{.CPUPerc}}|{{.MemUsage}}"}))) {
    const auto first = line.find('|');
    const auto second = first == std::string::npos ? std::string::npos : line.find('|', first + 1);
    if (second == std::string::npos) {
      continue;
    }
    usage[line.substr(0, first)] = {line.substr(first + 1, second - first - 1),
                                    line.substr(second + 1)};
  }

  std::vector<std::string> args{"inspect", "--size", "--format",
                                "{{.Name}}|{{.SizeRw}}|{{.RestartCount}}|{{json .Mounts}}"};
  args.insert(args.end(), containers.begin(), containers.end());
  for (const auto& line : splitLines(docker(args))) {
    const auto first = line.find('|');
    const auto second = first == std::string::npos ? std::string::npos : line.find('|', first + 1);
    const auto third = second == std::string::npos ? std::string::npos : line.find('|', second + 1);
    if (third == std::string::npos) {
      continue;
    }
    std::string name = line.substr(0, first);
    if (!name.empty() && name.front() == '/') {
      name.erase(name.begin());
    }
    int64_t diskBytes = 0;
    int restartCount = 0;
    try {
      diskBytes = std::stoll(line.substr(first + 1, second - first - 1));
    } catch (const std::exception&) {
      diskBytes = 0;
    }
    try {
      restartCount = std::stoi(line.substr(second + 1, third - second - 1));
    } catch (const std::exception&) {
      restartCount = 0;
    }
    const auto it = usage.find(name);
    payloads[name] = containerStatsPayload(it == usage.end() ? "" : it->second.first,
                                           it == usage.end() ? "" : it->second.second,
                                           diskBytes, restartCount, line.substr(third + 1));
  }
  return payloads;
}

bool DockerRuntime::containerHasShell(const std::string& containerId) {
  if (containerId.empty()) {
    return false;
  }
  return dockerCode({"exec", containerId, "/bin/sh", "-c", "true"}) == 0;
}

nlohmann::json DockerRuntime::inspectVolumes(int64_t applicationId,
                                             const std::vector<::highcube::VolumeSpec>& volumes) {
  nlohmann::json rows = nlohmann::json::array();
  const auto now = std::chrono::steady_clock::now();
  for (const auto& volume : volumes) {
    const std::string volName =
        "highcube-" + std::to_string(applicationId) + "-" + volume.name();
    nlohmann::json item = {{"name", volume.name()},
                           {"mountPath", volume.mount_path()},
                           {"dockerName", volName},
                           {"hostPath", ""},
                           {"sizeBytes", nullptr}};
    {
      std::lock_guard lock(volumeCacheMutex);
      auto it = volumeCache.find(volName);
      if (it != volumeCache.end() && it->second.expiresAt > now) {
        rows.push_back(it->second.payload);
        continue;
      }
    }
    auto mount = docker({"volume", "inspect", "--format", "{{.Mountpoint}}", volName});
    while (!mount.empty() && (mount.back() == '\n' || mount.back() == '\r')) {
      mount.pop_back();
    }
    if (!mount.empty()) {
      item["hostPath"] = mount;
      item["sizeBytes"] = directorySizeBytes(mount);
    }
    {
      std::lock_guard lock(volumeCacheMutex);
      volumeCache[volName] = VolumeCacheEntry{item, now + std::chrono::minutes(5)};
    }
    rows.push_back(item);
  }
  return rows;
}

}  // namespace highcube::agent
