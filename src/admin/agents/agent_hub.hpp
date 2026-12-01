#pragma once

#include "agents/session.hpp"
#include "db/repositories.hpp"

#include <boost/asio.hpp>
#include <boost/beast/http.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace http = boost::beast::http;

namespace highcube::admin {

class DeploymentService;
class NginxProxy;
class AuthMiddleware;
class GithubAppService;

bool isHostTerminalPath(const std::string& path, int64_t* serverId = nullptr);
bool isReplicaTerminalPath(const std::string& path, int64_t* replicaId = nullptr);
bool isReplicaLogsPath(const std::string& path, int64_t* replicaId = nullptr);

class AgentHub : public std::enable_shared_from_this<AgentHub> {
public:
  AgentHub(net::io_context& ioc, Repositories& repos);

  void setDeploymentService(DeploymentService* deployments);
  void setProxy(NginxProxy* proxy);
  void setAuth(AuthMiddleware* auth);
  void setGithubApps(GithubAppService* githubApps);

  void onUpgrade(tcp::socket socket, http::request<http::string_body> req);
  bool isConnected(int64_t serverId);
  void registerHostTerminal(const std::string& streamId, int64_t serverId,
                            std::function<void(const std::string&)> onData,
                            std::function<void()> onClose);
  void openHostTerminal(int64_t serverId, const std::string& streamId, std::uint32_t cols,
                        std::uint32_t rows);
  void openContainerTerminal(int64_t replicaId, const std::string& streamId, std::uint32_t cols,
                             std::uint32_t rows);
  // Read-only stream of the container output; shares the terminal plumbing and CLOSE_STREAM.
  void openReplicaLogs(int64_t replicaId, const std::string& streamId);
  void closeHostTerminal(int64_t serverId, const std::string& streamId);
  void writeHostTerminal(int64_t serverId, const std::string& streamId, const std::string& data);
  void resizeHostTerminal(int64_t serverId, const std::string& streamId, std::uint32_t cols,
                          std::uint32_t rows);
  void deployReplica(int64_t replicaId);
  void stopReplica(int64_t replicaId);
  // Stops a container without reading the replica row. Used after the row was deleted.
  void stopContainer(int64_t serverId, int64_t replicaId, int64_t applicationId,
                     const std::string& containerId);
  void reconcileServer(int64_t serverId);
  // Sends the fixed-address setting to every connected agent.
  void applyFixedContainerIps();
  void restartReplica(int64_t replicaId);
  // hostPath is relative to /var/lib/data, empty for a Docker-managed volume.
  void deleteVolumeOnServers(const std::string& volumeName, const std::string& hostPath);
  void renameVolumeOnServers(const std::string& fromName, const std::string& toName,
                             const std::string& hostPath);
  void disconnectServer(int64_t serverId);
  // hc-agent binary shipped next to hc-admin. The update button serves this file.
  void setAgentBinaryPath(std::string path);
  // Tells the connected agent to replace its binary with this build and restart.
  void updateAgent(int64_t serverId);
  // GET /api/agents/binary?token=... — one-time download started by updateAgent.
  std::optional<http::response<http::string_body>> serveAgentBinary(
      const http::request<http::string_body>& request);
  void checkOfflineServers();
  // Complete container-metrics rounds the server's current session finished after `since`.
  // A replica is only proven gone when such rounds keep arriving without it.
  int containerRoundsSince(int64_t serverId, std::chrono::system_clock::time_point since);

  // Host port availability check via an async admin<->agent round-trip.
  enum class PortCheckState { Pending, Available, Unavailable, Unknown };
  // Starts a check across the given online servers (all online when empty).
  // Returns a batch id used to poll the outcome.
  std::string startHostPortCheck(int port, const std::vector<int64_t>& serverIds);
  PortCheckState pollHostPortCheck(const std::string& batchId);

  // Side effects applied on the admin once the agent reports success.
  // newPassword is kept only until the stored environment is updated.
  struct DbManageEffect {
    int64_t applicationId = 0;
    std::string passwordEnvKey;
    std::string newPassword;
    std::string healthCommand;
    // Username whose plaintext password should be remembered after a successful change.
    std::string storedPasswordUser;
    std::string storedPassword;
    // Previous username to drop or rename when the account is deleted or renamed.
    std::string forgetPasswordUser;
  };
  struct DbManagePoll {
    std::string status;  // pending | ok | error | timeout | unknown
    std::string error;
    std::string resultJson;
  };
  std::string startDbManage(int64_t serverId, int64_t applicationId, const std::string& containerId,
                            const std::string& payloadJson, const DbManageEffect& effect);
  DbManagePoll pollDbManage(const std::string& requestId, int64_t applicationId);
  // Holds one GET /db-manage/:requestId until the agent answers, or for a short
  // slice of that wait. Avoids the client polling several times a second.
  bool tryWaitDbManage(const http::request<http::string_body>& request,
                       const std::function<void(http::response<http::string_body>)>& reply);

  // Quick Commands: an allowlisted audit or action that streams progress items.
  struct QuickCommandPoll {
    std::string status;  // pending | ok | error | timeout | unknown
    std::string error;
    std::vector<std::string> progress;  // items after `since`
    std::size_t progressTotal = 0;
    std::string resultJson;
  };
  std::string startQuickCommand(int64_t serverId, const std::string& kind, const std::string& name,
                                const std::string& payloadJson);
  QuickCommandPoll pollQuickCommand(const std::string& requestId, int64_t serverId, std::size_t since);

  // VPN: the hub only relays. VpnService decides what each server should run.
  using VpnRegisteredHandler = std::function<void(int64_t serverId, const std::string& remoteIp)>;
  using VpnStatusHandler = std::function<void(int64_t serverId, const std::string& payloadJson,
                                              const std::string& remoteIp)>;
  void setVpnHandlers(VpnRegisteredHandler onRegistered, VpnStatusHandler onStatus);
  // False when the agent is not connected; it receives the config again when it registers.
  bool sendVpnApply(int64_t serverId, const std::string& configJson);

  // Host rename after the server is renamed in the panel. Empty id when the agent is offline.
  struct HostnamePoll {
    std::string status;  // pending | ok | error | timeout | unknown
    std::string hostname;
    std::string error;
  };
  std::string startHostnameChange(int64_t serverId, const std::string& hostname);
  HostnamePoll pollHostnameChange(const std::string& requestId, int64_t serverId);

  net::io_context& ioContext() { return ioc_; }

private:
  void onMessage(AgentSession::Pointer session, const ::highcube::Envelope& envelope);
  void handleRegister(AgentSession::Pointer session, const ::highcube::Register& msg);
  void handleHeartbeat(AgentSession::Pointer session);
  void handleHostMetrics(AgentSession::Pointer session, const ::highcube::HostMetrics& msg);
  void handleContainerStatus(AgentSession::Pointer session, const ::highcube::ContainerStatus& msg);
  void handleContainerMetrics(AgentSession::Pointer session, const ::highcube::ContainerMetrics& msg);
  void handleHostPortResult(const ::highcube::HostPortResult& msg);
  void handleDbManageResult(const ::highcube::DbManageResult& msg);
  void handleQuickCommandProgress(AgentSession::Pointer session, const ::highcube::QuickCommandProgress& msg);
  void handleQuickCommandResult(AgentSession::Pointer session, const ::highcube::QuickCommandResult& msg);
  void handleProcessSnapshot(AgentSession::Pointer session, const ::highcube::ProcessSnapshot& msg);
  void handleCpuAttribution(AgentSession::Pointer session, const ::highcube::CpuAttribution& msg);
  void handleHostnameResult(AgentSession::Pointer session, const ::highcube::HostnameResult& msg);
  void applyDbManageEffect(const DbManageEffect& effect, const std::string& resultJson);
  void finishDbWaiter(const std::string& requestId, std::uint64_t waiterId);
  void handleDeploymentLog(const ::highcube::DeploymentLog& msg);
  void onAgentUpgrade(tcp::socket socket, http::request<http::string_body> req);
  void onHostTerminal(tcp::socket socket, http::request<http::string_body> req, int64_t serverId);
  void onReplicaTerminal(tcp::socket socket, http::request<http::string_body> req, int64_t replicaId,
                         bool logs);
  void forwardStreamOutput(const std::string& streamId, const std::string& data);
  void onSessionClosed(AgentSession::Pointer session);
  AgentSession::Pointer sessionForServer(int64_t serverId);

  struct TerminalLink {
    int64_t serverId = 0;
    std::function<void(const std::string&)> onData;
    std::function<void()> onClose;
  };

  net::io_context& ioc_;
  Repositories& repos_;
  DeploymentService* deployments_ = nullptr;
  NginxProxy* proxy_ = nullptr;
  AuthMiddleware* auth_ = nullptr;
  GithubAppService* githubApps_ = nullptr;
  VpnRegisteredHandler vpnRegistered_;
  VpnStatusHandler vpnStatus_;
  std::mutex mutex_;
  std::unordered_map<int64_t, AgentSession::Pointer> sessionsByServer_;
  std::unordered_map<std::string, TerminalLink> terminals_;
  // serverId -> when the latest complete container-metrics rounds arrived.
  std::unordered_map<int64_t, std::deque<std::chrono::system_clock::time_point>> containerRounds_;

  struct PortCheckEntry {
    bool done = false;
    bool available = false;
    std::chrono::steady_clock::time_point createdAt;
  };
  // correlationId -> single-server result; batchId -> its correlation ids.
  std::unordered_map<std::string, PortCheckEntry> portChecks_;
  std::unordered_map<std::string, std::vector<std::string>> portCheckBatches_;
  std::atomic<std::uint64_t> portCheckSeq_{0};

  struct DbManageEntry {
    int64_t applicationId = 0;
    bool done = false;
    bool ok = false;
    std::string error;
    std::string resultJson;
    DbManageEffect effect;
    bool effectApplied = false;
    std::chrono::steady_clock::time_point createdAt;
  };
  std::unordered_map<std::string, DbManageEntry> dbManage_;
  std::atomic<std::uint64_t> dbManageSeq_{0};

  struct DbWaiter {
    std::uint64_t id = 0;
    int64_t applicationId = 0;
    std::function<void(http::response<http::string_body>)> reply;
    std::shared_ptr<net::steady_timer> timer;
  };
  std::unordered_map<std::string, DbWaiter> dbWaiters_;
  std::atomic<std::uint64_t> dbWaiterSeq_{0};

  struct QuickCommandEntry {
    int64_t serverId = 0;
    bool done = false;
    bool ok = false;
    std::string error;
    std::vector<std::string> progress;
    std::string resultJson;
    std::chrono::steady_clock::time_point createdAt;
  };
  std::unordered_map<std::string, QuickCommandEntry> quickCommands_;
  std::atomic<std::uint64_t> quickCommandSeq_{0};

  struct HostnameEntry {
    int64_t serverId = 0;
    std::string hostname;
    bool done = false;
    bool ok = false;
    std::string error;
    std::chrono::steady_clock::time_point createdAt;
  };
  std::unordered_map<std::string, HostnameEntry> hostnameChanges_;
  std::atomic<std::uint64_t> hostnameSeq_{0};

  std::string agentBinaryPath_;
  struct AgentBinaryTicket {
    std::string sha256;
    std::shared_ptr<std::string> bytes;
    std::chrono::steady_clock::time_point expires;
  };
  std::unordered_map<std::string, AgentBinaryTicket> agentBinaryTickets_;
};

}  // namespace highcube::admin
