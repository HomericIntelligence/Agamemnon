#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace httplib {
class Server;
}

namespace agamemnon {

class Store;
class AuthMiddleware;
class NatsPublisher;

/// Intake gate for GitHub-triggered factory work (Odysseus ADR-027).
struct FactoryConfig {
  std::string factory_assignee;
  std::vector<std::string> allowed_repositories;
  int remediation_budget = 3;
  std::string merge_identity;
};

struct FactoryResponse {
  int status;
  nlohmann::json body;
};

/// Durable GitHub-backed software factory task admission and transitions
/// (Odysseus ADR-027). Records persist as agamemnon-factory-task issues.
class FactoryService {
 public:
  /// Requires GitHub persistence and an active auth middleware. The optional
  /// publisher dispatches label-confirmed admission outbox entries to the
  /// role-addressed mesh subjects.
  FactoryService(Store& store, const AuthMiddleware& auth, FactoryConfig config = {},
                 NatsPublisher* publisher = nullptr);

  FactoryResponse create_task(const nlohmann::json& request);
  FactoryResponse get_task(const std::string& id);
  FactoryResponse list_tasks(std::size_t limit, std::size_t offset);
  FactoryResponse record_artifact(const std::string& id, const nlohmann::json& request);
  FactoryResponse record_verdict(const std::string& id, const nlohmann::json& request);
  FactoryResponse record_merge_receipt(const std::string& id, const nlohmann::json& request);
  FactoryResponse admit(const std::string& id, const nlohmann::json& request);
  FactoryResponse submit_work_request(const std::string& id, const nlohmann::json& request);
  FactoryResponse ask_clarification(const std::string& id, const nlohmann::json& request);
  FactoryResponse answer_clarification(const std::string& id, const std::string& question_id,
                                       const nlohmann::json& request);
  /// Worker lease acquisition, renewal, and release for an admitted generation.
  FactoryResponse claim_task(const std::string& id, const nlohmann::json& request);
  FactoryResponse heartbeat_task(const std::string& id, const nlohmann::json& request);
  FactoryResponse release_task(const std::string& id, const nlohmann::json& request);

  /// Operator controls. Pause releases the claim and stops admission until
  /// resume re-admits the same stage. Retry resets the exhausted stage budget
  /// and reopens that stage. Cancel terminates the task in state:skip.
  FactoryResponse pause_task(const std::string& id, const nlohmann::json& request);
  FactoryResponse resume_task(const std::string& id, const nlohmann::json& request);
  FactoryResponse retry_task(const std::string& id, const nlohmann::json& request);
  FactoryResponse cancel_task(const std::string& id, const nlohmann::json& request);

  /// Applies an issues webhook payload to factory intake. Only an allowlisted
  /// repository assigned to the configured factory identity with an eligible
  /// state label admits work; duplicate events are idempotent.
  FactoryResponse handle_github_issue_event(const nlohmann::json& payload);
  /// Applies a pull_request webhook payload. A new head or base invalidates
  /// the recorded implementation approval and re-admits implementation review.
  FactoryResponse handle_github_pull_request_event(const nlohmann::json& payload);
  /// Applies an issue_comment webhook payload. Only an explicitly formatted
  /// answer comment authored by an authorized repository collaborator can
  /// answer a pending clarification; unrelated comments are ignored.
  FactoryResponse handle_github_issue_comment_event(const nlohmann::json& payload);
  /// Scans open issues in allowlisted repositories to recover lost or
  /// out-of-order intake webhooks. Idempotent against durable task state.
  FactoryResponse reconcile_intake();
  /// Polls pull request heads and bases for tasks bound to a PR so external
  /// pushes, rebases, retargets, or base advances invalidate stale approvals.
  FactoryResponse reconcile_pull_requests();
  /// Retries GitHub label projections from durable task state.
  FactoryResponse reconcile_labels();
  /// Retries publishing pending clarification questions to their source issue.
  FactoryResponse reconcile_clarifications();
  /// Admits tasks whose verdict/clarification transition is durably pending
  /// and whose label projection is confirmed. Returns counts of examined,
  /// admitted, and still-pending tasks.
  FactoryResponse reconcile_admissions();
  /// Retries dispatching pending admission outbox entries whose labels are
  /// already confirmed. Stale entries are superseded instead of dispatched.
  FactoryResponse reconcile_outbox();

 private:
  FactoryResponse admit_locked_(const std::string& id, nlohmann::json& task);
  FactoryResponse finalize_label_projection_(const std::string& id, nlohmann::json& task,
                                             FactoryResponse response);
  FactoryResponse publish_clarification_question_(const std::string& id, nlohmann::json& task,
                                                  FactoryResponse response);
  FactoryResponse dispatch_outbox_(const std::string& id, nlohmann::json& task,
                                   FactoryResponse response);
  FactoryResponse apply_pr_change_locked_(const std::string& id, nlohmann::json& task,
                                          const std::string& new_head,
                                          const std::string& new_base_ref,
                                          const std::string& new_base_sha,
                                          const std::string& source);

  Store& store_;
  FactoryConfig config_;
  NatsPublisher* publisher_ = nullptr;
  std::mutex mutex_;
};

/// Register the /v1/factory/* routes after API middleware.
void register_factory_routes(httplib::Server& server,
                             std::shared_ptr<FactoryService> service = nullptr);

}  // namespace agamemnon
