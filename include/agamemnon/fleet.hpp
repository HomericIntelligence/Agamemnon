#pragma once

#include "agamemnon/fleet_database.hpp"
#include "agamemnon/github_client.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace httplib {
class Server;
}

namespace agamemnon {
class Store;
class NatsPublisher;
class Orchestrator;
class ProjectProjection;

class FleetError : public std::runtime_error {
 public:
  FleetError(int code, const std::string& message) : std::runtime_error(message), status(code) {}
  int status;
};

/// Single-controller Fleet control records persisted in the fleet database.
/// No task scheduler. Commands and their state transitions share an atomic
/// record write. A conditional database fence gates uncertain creation.
class FleetService {
 public:
  FleetService(Store& store, NatsPublisher& publisher, Orchestrator* orchestrator = nullptr,
               std::string resolution_key = "",
               std::shared_ptr<ProjectProjection> projects = nullptr,
               json build_catalog = json::object(), json build_authorities = json::object(),
               json build_artifacts = json::object(),
               std::shared_ptr<FleetDatabase> database = nullptr);
  json projects_health() const;
  json reconcile_projects();
  json create(const std::string& kind, const json& body);
  /// Subordinate builds require separately configured tool admission policy.
  json submit_build(const json& body);
  json claim_build_run(const std::string& id, const json& claim, const std::string& key);
  json build_fact(const std::string& id, const json& fact, const std::string& key);
  json deliver_build(const std::string& id, const json& request);
  json build_logs(const std::string& id, const std::string& stream, std::uint64_t after,
                  std::uint64_t limit);
  json list(const std::string& kind);
  json get(const std::string& kind, const std::string& id);
  json get_command(const std::string& command_id);
  json events(std::uint64_t after);
  json command(const std::string& kind, const std::string& id, const std::string& operation,
               const json& body);
  json acknowledge(const std::string& kind, const std::string& id, const json& fact);
  json resolve(const std::string& kind, const std::string& id, const json& decision,
               const std::string& resolution_key);
  /// Subject identity is checked before accepting a worker lifecycle fact.
  json on_worker_event(const std::string& subject, const json& fact);

 private:
  Store& store_;
  NatsPublisher& publisher_;
  Orchestrator* orchestrator_;
  std::string resolution_key_;
  std::shared_ptr<IGitHubClient> github_;
  std::shared_ptr<ProjectProjection> projects_;
  const json build_catalog_;
  const json build_authorities_;
  const json build_artifacts_;
  std::shared_ptr<FleetDatabase> database_;
  std::mutex mutex_;
  bool loaded_ = false;
  std::uint64_t sequence_ = 0;
  struct Entry {
    std::string ref;
    json document;
  };
  std::map<std::string, Entry> entries_;
  void load_(bool allow_creation_recovery = false);
  Entry& find_(const std::string& kind, const std::string& id);
  std::optional<FleetFence> read_creation_fence_() const;
  FleetFence write_creation_fence_(const json& document,
                                   const std::optional<std::string>& expected_token);
  void validate_creation_fence_(const FleetFence& fence, bool allow_recovery);
  json prepare_create_(const std::string& kind, const json& body);
  void check_provider_isolation_(const json& worker) const;
  void check_tool_isolation_(const json& allocation) const;
  void persist_(Entry& entry, json document, const std::string& event);
  std::optional<FleetFence> read_build_fence_() const;
  FleetFence write_build_fence_(const json& document,
                                const std::optional<std::string>& expected_token);
  std::optional<FleetFence> reconcile_build_fence_();
  json build_parent_(const json& requested_parent, const json& workspace);
  json cancel_build_(Entry& entry, const json& request);
  json run_stage_(Entry& entry, json document, const std::string& kind, const std::string& id,
                  const json& body);
  json stage_result_(const std::string& subject, const json& fact);
  static std::string body_(const json& document);
};

void register_fleet_routes(httplib::Server& server, std::shared_ptr<FleetService> fleet);
}  // namespace agamemnon
