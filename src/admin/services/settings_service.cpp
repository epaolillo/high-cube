#include "services/services.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace highcube::admin {
namespace {

nlohmann::json baseDomainToJson(Repositories& repos, const BaseDomain& domain) {
  nlohmann::json json = {
      {"id", domain.id},
      {"hostname", domain.hostname},
      {"createdBy", domain.createdBy},
      {"accessServerId", nullptr},
      {"accessServerName", nullptr},
      {"accessServerIp", nullptr},
  };
  if (!domain.accessServerId) {
    return json;
  }
  json["accessServerId"] = *domain.accessServerId;
  if (const auto server = repos.findServerById(*domain.accessServerId)) {
    json["accessServerName"] = server->name;
    json["accessServerIp"] = server->ip;
  }
  return json;
}

std::optional<int64_t> parseAccessServerId(Repositories& repos, const nlohmann::json& body) {
  if (!body.contains("accessServerId") || body.at("accessServerId").is_null()) {
    return std::nullopt;
  }
  const auto serverId = body.at("accessServerId").get<int64_t>();
  if (serverId <= 0 || !repos.findServerById(serverId)) {
    throw std::invalid_argument("Unknown server id");
  }
  return serverId;
}

// Process history only feeds Quick Commands, so it expires on its own clock
// instead of the metrics TTL (seven days by default).
constexpr int kProcessSnapshotTtlHours = 48;
constexpr const char* kFixedIpsKey = "highcube_fixed_ips";
constexpr const char* kSubnetKey = "highcube_subnet";
constexpr const char* kDefaultSubnet = "10.0.2.0/24";

// a.b.c.d/nn with prefix 16..28. Host bits are cleared so 10.0.2.15/24 becomes 10.0.2.0/24.
std::optional<std::string> canonicalSubnet(const std::string& cidr) {
  const auto slash = cidr.find('/');
  if (slash == std::string::npos) {
    return std::nullopt;
  }
  unsigned parts[4] = {};
  char dots[3] = {};
  std::istringstream in(cidr.substr(0, slash));
  if (!(in >> parts[0] >> dots[0] >> parts[1] >> dots[1] >> parts[2] >> dots[2] >> parts[3])) {
    return std::nullopt;
  }
  char extra = 0;
  if (dots[0] != '.' || dots[1] != '.' || dots[2] != '.' || (in >> extra)) {
    return std::nullopt;
  }
  for (const unsigned part : parts) {
    if (part > 255) {
      return std::nullopt;
    }
  }
  int prefix = 0;
  try {
    size_t used = 0;
    prefix = std::stoi(cidr.substr(slash + 1), &used);
    if (used != cidr.size() - slash - 1) {
      return std::nullopt;
    }
  } catch (const std::exception&) {
    return std::nullopt;
  }
  if (prefix < 16 || prefix > 28) {
    return std::nullopt;
  }
  const auto address = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
  const std::uint32_t mask = 0xFFFFFFFFu << (32 - prefix);
  const auto network = address & mask;
  std::ostringstream out;
  out << ((network >> 24) & 255) << '.' << ((network >> 16) & 255) << '.' << ((network >> 8) & 255)
      << '.' << (network & 255) << '/' << prefix;
  return out.str();
}

std::string isoUtc(std::chrono::system_clock::time_point tp) {
  const std::time_t t = std::chrono::system_clock::to_time_t(tp);
  std::tm tm{};
  gmtime_r(&t, &tm);
  std::ostringstream oss;
  oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
  return oss.str();
}

}  // namespace

SettingsService::SettingsService(AppContext& ctx) : ctx_(ctx) {}

nlohmann::json SettingsService::listBaseDomains(const ListQuery& query) {
  const auto page = ctx_.repos->listBaseDomains(query);
  nlohmann::json rows = nlohmann::json::array();
  for (const auto& d : page.rows) {
    rows.push_back(baseDomainToJson(*ctx_.repos, d));
  }
  return {{"rows", rows}, {"total", page.total}};
}

nlohmann::json SettingsService::listBaseDomainsUsedByUserApplications(int64_t userId) {
  std::vector<BaseDomain> domains = ctx_.repos->listBaseDomainsForUser(userId);
  std::unordered_set<int64_t> seen;
  for (const auto& domain : domains) {
    seen.insert(domain.id);
  }
  for (const auto& domain : ctx_.repos->listBaseDomainsUsedByUserApplications(userId)) {
    if (seen.insert(domain.id).second) {
      domains.push_back(domain);
    }
  }
  std::sort(domains.begin(), domains.end(),
            [](const BaseDomain& a, const BaseDomain& b) { return a.hostname < b.hostname; });
  nlohmann::json rows = nlohmann::json::array();
  for (const auto& domain : domains) {
    rows.push_back(baseDomainToJson(*ctx_.repos, domain));
  }
  return {{"rows", rows}, {"total", rows.size()}};
}

nlohmann::json SettingsService::createBaseDomain(const nlohmann::json& body, const User& actor) {
  BaseDomain domain;
  domain.hostname = body.at("hostname").get<std::string>();
  domain.createdBy = actor.id;
  domain.accessServerId = parseAccessServerId(*ctx_.repos, body);
  domain.id = ctx_.repos->createBaseDomain(domain);
  return baseDomainToJson(*ctx_.repos, *ctx_.repos->findBaseDomainById(domain.id));
}

nlohmann::json SettingsService::updateBaseDomain(int64_t id, const nlohmann::json& body) {
  if (!ctx_.repos->findBaseDomainById(id)) {
    throw std::runtime_error("Base domain not found");
  }
  if (!body.contains("accessServerId")) {
    throw std::invalid_argument("accessServerId is required");
  }
  ctx_.repos->setBaseDomainAccessServer(id, parseAccessServerId(*ctx_.repos, body));
  // Replicas already publishing a host port can be reached on the next nginx reload,
  // without waiting for another deploy.
  if (ctx_.proxy) {
    for (const auto appId : ctx_.repos->applicationIdsUsingBaseDomain(id)) {
      if (const auto app = ctx_.repos->findApplicationById(appId)) {
        ctx_.proxy->renderApplicationSite(*app);
      }
    }
  }
  return baseDomainToJson(*ctx_.repos, *ctx_.repos->findBaseDomainById(id));
}

void SettingsService::deleteBaseDomain(int64_t id) {
  if (ctx_.repos->applicationsUsingBaseDomain(id) > 0) {
    throw std::runtime_error("Base domain still used by applications");
  }
  ctx_.repos->deleteBaseDomain(id);
}

nlohmann::json SettingsService::autocompleteBaseDomains(const std::string& q) {
  nlohmann::json rows = nlohmann::json::array();
  for (const auto& d : ctx_.repos->autocompleteBaseDomains(q)) {
    rows.push_back({{"id", d.id}, {"label", d.hostname}});
  }
  return {{"rows", rows}};
}

nlohmann::json SettingsService::getMetricsSettings() {
  return {{"metricsTtlDays", std::stoi(ctx_.repos->getSetting("metrics_ttl_days", "7"))}};
}

nlohmann::json SettingsService::updateMetricsSettings(const nlohmann::json& body) {
  const int days = body.at("metricsTtlDays").get<int>();
  if (days <= 0) {
    throw std::invalid_argument("metricsTtlDays must be a positive integer");
  }
  ctx_.repos->setSetting("metrics_ttl_days", std::to_string(days));
  MetricsRetentionService retention(ctx_);
  retention.runOnce();
  return getMetricsSettings();
}

nlohmann::json SettingsService::getNetworkSettings() {
  const bool enabled = ctx_.repos->getSetting(kFixedIpsKey, "1") != "0";
  auto subnet = ctx_.repos->getSetting(kSubnetKey, kDefaultSubnet);
  if (const auto canonical = canonicalSubnet(subnet)) {
    subnet = *canonical;
  } else {
    subnet = kDefaultSubnet;
  }
  return {{"fixedContainerIps", enabled}, {"highcubeSubnet", subnet}};
}

nlohmann::json SettingsService::updateNetworkSettings(const nlohmann::json& body) {
  if (!body.contains("fixedContainerIps") || !body.at("fixedContainerIps").is_boolean()) {
    throw std::invalid_argument("fixedContainerIps is required");
  }
  const auto subnet = canonicalSubnet(body.value("highcubeSubnet", std::string{kDefaultSubnet}));
  if (!subnet) {
    throw std::invalid_argument("highcube subnet must look like 10.0.2.0/24");
  }
  ctx_.repos->setSetting(kFixedIpsKey, body.at("fixedContainerIps").get<bool>() ? "1" : "0");
  ctx_.repos->setSetting(kSubnetKey, *subnet);
  if (ctx_.agentHub) {
    ctx_.agentHub->applyFixedContainerIps();
  }
  return getNetworkSettings();
}

MetricsRetentionService::MetricsRetentionService(AppContext& ctx) : ctx_(ctx) {}

void MetricsRetentionService::runOnce() {
  const auto now = std::chrono::system_clock::now();
  const int days = std::stoi(ctx_.repos->getSetting("metrics_ttl_days", "7"));
  const auto cutoff = isoUtc(now - std::chrono::hours{24 * days});
  ctx_.repos->deleteMetricsOlderThan(cutoff);
  ctx_.repos->deleteProcessSnapshotsOlderThan(isoUtc(now - std::chrono::hours{kProcessSnapshotTtlHours}));
  // Container CPU attribution charts share the metrics retention window.
  ctx_.repos->deleteCpuAttributionOlderThan(cutoff);
  // Keep crash traceability under the same retention window as metrics.
  ctx_.repos->deleteIncidentsOlderThan(cutoff);
  // The audit trail and presence history share the same retention window.
  ctx_.repos->deleteActivityOlderThan(cutoff);
  ctx_.repos->deletePresenceOlderThan(cutoff);
}

}  // namespace highcube::admin
