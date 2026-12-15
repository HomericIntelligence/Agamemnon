#pragma once

#include "agamemnon/github_client.hpp"

#include <memory>
#include <mutex>

namespace agamemnon {
class FleetDatabase;

/// Rebuildable projection. It never mutates canonical issue/task state.
class ProjectProjection {
 public:
  /// `database` durably holds the HMAS task packets this projection reads;
  /// `github` supplies GraphQL access to the canonical work issues the packets
  /// reference. Both must be present for reconciliation to run.
  explicit ProjectProjection(std::shared_ptr<IGitHubClient> github, json config = nullptr,
                             std::shared_ptr<FleetDatabase> database = nullptr);
  json health() const;
  json reconcile();

 private:
  std::shared_ptr<IGitHubClient> github_;
  std::shared_ptr<FleetDatabase> database_;
  json config_;
  mutable std::mutex status_mutex_;
  std::mutex run_mutex_;
  json status_;
};
}  // namespace agamemnon
