#pragma once

#include <highcube.pb.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace highcube::agent {

class DockerRuntime {
public:
  using StatusCallback = std::function<void(const ::highcube::ContainerStatus&)>;
  using LogCallback = std::function<void(const std::string& phase, const std::string& chunk)>;

  explicit DockerRuntime(std::string dataDir);

  // Creates the highcube bridge when it is missing. subnet is a CIDR such as
  // 10.0.2.0/24 and is applied only at creation; an existing network is left as it is.
  void ensureNetwork(const std::string& subnet = "");
  // Remember each container's current address so Docker asks for it again after a reboot.
  void pinHighcubeIps(bool enabled, const std::string& subnet);
  void handleDeploy(const ::highcube::DeployReplica& order, StatusCallback cb, LogCallback logCb = {});
  void handleStop(const ::highcube::StopReplica& order, StatusCallback cb);
  void handleRestart(const ::highcube::RestartReplica& order, StatusCallback cb);
  // Removes the container by id and by the stable name hc-<application_id>-<replica_id>.
  void removeReplicaContainer(int64_t applicationId, int64_t replicaId,
                              const std::string& containerId) const;
  // Drops managed containers whose replica id is not in keepReplicaIds.
  void removeUnkeptReplicas(const std::vector<int64_t>& keepReplicaIds) const;
  // hostPath is VolumeSpec.host_path: relative to /var/lib/data, empty for Docker-managed data.
  void deleteVolume(const std::string& volumeName, const std::string& hostPath);
  void renameVolume(const std::string& fromName, const std::string& toName,
                    const std::string& hostPath);
  std::string inspectStatus(const std::string& containerId);
  std::string containerStatsJson(const std::string& containerId);
  // Metrics payloads keyed by container name, gathered with one docker stats and one
  // docker inspect call. Containers Docker no longer knows are absent from the result.
  std::unordered_map<std::string, std::string> containerStatsByName(
      const std::vector<std::string>& containers);
  bool containerHasShell(const std::string& containerId);
  nlohmann::json inspectVolumes(int64_t applicationId, const std::vector<::highcube::VolumeSpec>& volumes);
  // Returns true when the given TCP port is free to bind on this host.
  bool isHostPortAvailable(int port) const { return isHostPortFree(port); }

private:
  bool isHostPortFree(int port) const;
  // Stops containers of this application that still publish one of the fixed host ports.
  void releaseApplicationHostPorts(int64_t applicationId, const std::vector<int>& hostPorts,
                                   const LogCallback& logCb) const;
  // Address on the highcube network, empty when the container is not attached.
  std::string highcubeIp(const std::string& containerId) const;
  // First free address on the live highcube subnet. preferred is used when it is free.
  // Caller holds networkMutex_.
  std::string allocateHighcubeIp(const std::string& preferred) const;
  // Disconnect and reconnect one container with --ip so the address is part of its config.
  // Caller holds networkMutex_.
  void pinContainer(const std::string& containerId) const;
  // inspectStatus once Docker stops reporting "starting": the first health result only comes
  // after --health-interval, and "unhealthy" after --health-retries more probes.
  std::string waitWhileStarting(const std::string& containerId,
                                const std::function<bool()>& cancelled = {});
  bool mountsVolume(const std::string& container) const;
  // Bind device of a Docker volume: nullopt when it does not exist, empty when Docker manages it.
  std::optional<std::string> volumeDevice(const std::string& volumeName) const;
  // Creates the host directory and a Docker volume bound to it, or checks an existing one.
  void ensureBoundVolume(const std::string& volumeName, const std::string& hostPath) const;
  // Runs a command in a throwaway container that sees /var/lib/data as /hc-data.
  int runVolumesHelper(const std::vector<std::string>& command) const;
  // Removes a container; one holding a volume is stopped cleanly first.
  void removeContainer(const std::string& container) const;
  std::string docker(const std::vector<std::string>& args) const;
  int dockerCode(const std::vector<std::string>& args) const;
  bool isCancelled(int64_t replicaId) const;
  bool consumeCancelled(int64_t replicaId) const;
  // Remember a live git/docker pid so a stop can kill it, including its process group.
  void attachProcess(int64_t replicaId, int pid) const;
  void detachProcess(int64_t replicaId, int pid) const;
  void abortReplica(int64_t replicaId) const;
  int dockerStreaming(const std::vector<std::string>& args, const LogCallback& logCb,
                      const std::string& phase, int64_t replicaId) const;
  void removePreviousApplicationImages(int64_t applicationId, int64_t deploymentId,
                                       const std::string& currentImage,
                                       const std::string& currentContainerId) const;

  std::string dataDir_;
  // Serializes address allocation with docker run and with pinning.
  mutable std::mutex networkMutex_;
  mutable std::mutex cancelMutex_;
  mutable std::unordered_set<int64_t> cancelledReplicas_;
  mutable std::unordered_map<int64_t, int> activePids_;
};

}  // namespace highcube::agent
