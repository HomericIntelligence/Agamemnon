#include "agamemnon/auth.hpp"
#include "agamemnon/factory.hpp"
#include "agamemnon/fake_nats_publisher.hpp"
#include "agamemnon/github_client.hpp"
#include "agamemnon/github_webhook.hpp"
#include "agamemnon/metrics.hpp"
#include "agamemnon/orchestrator.hpp"
#include "agamemnon/rate_limiter.hpp"
#include "agamemnon/routes.hpp"
#include "agamemnon/store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <memory>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "httplib.h"
#include "nlohmann/json.hpp"
#include <gtest/gtest.h>

namespace agamemnon::test {
namespace {

using json = nlohmann::json;

json task_request(std::string repository = "HomericIntelligence/Odysseus", int issue = 27,
                  std::vector<std::string> labels = {"state:needs-research"}) {
  return {{"repository", std::move(repository)}, {"issue", issue}, {"labels", labels}};
}

void rehydrate(MockGitHubClient& gh, const std::string& label) {
  for (const auto& [number, issue] : gh.created_issues) {
    if (issue.value("label", "") != label) continue;
    gh.seed_issues[label].push_back(
        {{"number", std::stoi(number)}, {"body", issue.value("body", "")}});
  }
}

FactoryConfig factory_config() {
  return FactoryConfig{"factory-bot", {"HomericIntelligence/Odysseus", "homeric/repo"}};
}

void seed_issue_readback(MockGitHubClient& gh, int issue, const std::string& state_label,
                         const std::string& repository = "HomericIntelligence/Odysseus",
                         const std::string& state = "open",
                         const std::string& assignee = "factory-bot") {
  FactoryIssueReadback readback;
  readback.state = state;
  if (!assignee.empty()) readback.assignees.push_back(assignee);
  if (!state_label.empty()) readback.labels.push_back(state_label);
  gh.factory_issue_readbacks[repository + "#" + std::to_string(issue)] = readback;
}

struct FactoryEnv {
  std::shared_ptr<MockGitHubClient> gh = std::make_shared<MockGitHubClient>();
  std::unique_ptr<Store> store;
  AuthMiddleware auth{"factory-test-key"};
  std::unique_ptr<FactoryService> service;

  FactoryEnv() {
    store = std::make_unique<Store>(gh);
    service = std::make_unique<FactoryService>(*store, auth, factory_config());
  }
};

template <typename Env>
std::string create_id(Env& env, const json& request = task_request()) {
  const auto created = env.service->create_task(request);
  EXPECT_EQ(created.status, 201) << created.body.dump();
  return created.body.value("id", "");
}

template <typename Env>
json admitted_with_artifact(Env& env, const std::string& artifact_kind, const std::string& artifact,
                            const json& request = task_request()) {
  const auto id = create_id(env, request);
  const auto admitted = env.service->admit(id, json::object());
  EXPECT_EQ(admitted.status, 200) << admitted.body.dump();
  const int generation = admitted.body.value("generation", 0);
  const auto recorded = env.service->record_artifact(
      id, {{"artifactKind", artifact_kind}, {"artifact", artifact}, {"generation", generation}});
  EXPECT_EQ(recorded.status, 200) << recorded.body.dump();
  return {{"id", id}, {"generation", generation}};
}

template <typename Env>
json drive_to_pr_head(Env& env, const json& request = task_request()) {
  const auto research =
      admitted_with_artifact(env, "research-digest", "sha256:research-1", request);
  const auto id = research["id"].template get<std::string>();

  const auto research_go = env.service->record_verdict(id, {{"kind", "research-go"},
                                                            {"artifact", "sha256:research-1"},
                                                            {"reviewer", "reviewer-1"},
                                                            {"author", "research-worker"}});
  EXPECT_EQ(research_go.status, 200) << research_go.body.dump();

  auto admitted = env.service->admit(id, json::object());
  EXPECT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["generation"], 3);
  auto artifact = env.service->record_artifact(
      id, {{"artifactKind", "plan-digest"}, {"artifact", "sha256:plan-1"}, {"generation", 3}});
  EXPECT_EQ(artifact.status, 200) << artifact.body.dump();

  const auto plan_go = env.service->record_verdict(id, {{"kind", "plan-go"},
                                                        {"artifact", "sha256:plan-1"},
                                                        {"reviewer", "reviewer-2"},
                                                        {"author", "plan-worker"}});
  EXPECT_EQ(plan_go.status, 200) << plan_go.body.dump();

  admitted = env.service->admit(id, json::object());
  EXPECT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["generation"], 4);
  artifact = env.service->record_artifact(id, {{"artifactKind", "pr-head"},
                                               {"artifact", "abc123def456"},
                                               {"generation", 4},
                                               {"prNumber", 42}});
  EXPECT_EQ(artifact.status, 200) << artifact.body.dump();

  return {{"id", id}, {"generation", 4}, {"head", "abc123def456"}};
}

json pull_request_payload(const std::string& action, int number, const std::string& head,
                          const std::string& base_ref = "main",
                          const std::string& base_sha = "111111111111") {
  return {{"action", action},
          {"repository", {{"full_name", "HomericIntelligence/Odysseus"}}},
          {"pull_request",
           {{"number", number},
            {"head", {{"sha", head}}},
            {"base", {{"ref", base_ref}, {"sha", base_sha}}}}}};
}

json issue_payload(const std::vector<std::string>& labels,
                   const std::vector<std::string>& assignees, const std::string& action = "opened",
                   int issue = 27) {
  json label_objects = json::array();
  for (const auto& label : labels) label_objects.push_back({{"name", label}});
  json assignee_objects = json::array();
  for (const auto& assignee : assignees) assignee_objects.push_back({{"login", assignee}});
  return {{"action", action},
          {"repository", {{"full_name", "HomericIntelligence/Odysseus"}}},
          {"issue",
           {{"number", issue},
            {"labels", label_objects},
            {"assignees", assignee_objects},
            {"updated_at", "2026-12-29T00:00:00Z"}}}};
}

json issue_comment_payload(const std::string& body, const std::string& login = "operator-1",
                           const std::string& association = "MEMBER",
                           const std::string& action = "created", int issue = 27,
                           const std::string& repository = "HomericIntelligence/Odysseus") {
  return {{"action", action},
          {"repository", {{"full_name", repository}}},
          {"issue", {{"number", issue}}},
          {"comment",
           {{"body", body}, {"author_association", association}, {"user", {{"login", login}}}}}};
}

std::string signed_body_hmac(std::string_view secret, std::string_view body) {
  unsigned int length = 0;
  unsigned char digest[EVP_MAX_MD_SIZE];
  HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
       reinterpret_cast<const unsigned char*>(body.data()), body.size(), digest, &length);
  std::ostringstream out;
  for (unsigned int i = 0; i < length; ++i)
    out << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest[i]);
  return "sha256=" + out.str();
}

std::string requested_stage_for_scope(const std::string& scope) {
  if (scope == "implementation") return "state:implementation-no-go";
  if (scope == "plan") return "state:plan-no-go";
  return "state:research-no-go";
}

std::string requested_role_for_scope(const std::string& scope) {
  if (scope == "implementation") return "implementation";
  if (scope == "plan") return "plan";
  return "research";
}

json escalation_request(const std::string& id, const std::string& request_id,
                        const std::string& generation, const std::string& artifact,
                        const std::string& reason = "blocked on missing design decision") {
  return {{"id", request_id},
          {"type", "escalation"},
          {"repository", "HomericIntelligence/Odysseus"},
          {"issue", 27},
          {"parentTask", id},
          {"attemptGeneration", generation},
          {"requester", "research-worker"},
          {"requesterRole", "research"},
          {"requesterSession", "research-session"},
          {"requesterWorker", "research-worker"},
          {"requestedStage", "state:needs-research"},
          {"requestedRole", "research"},
          {"requestedBudget", 1},
          {"artifact", artifact},
          {"reason", reason},
          {"causationId", "dispatch-" + generation},
          {"correlationId", id}};
}

json child_request(const std::string& id, const std::string& request_id,
                   const std::string& generation, const std::string& artifact, const json& children,
                   const std::string& type = "child",
                   const std::string& requester_role = "research") {
  return {{"id", request_id},
          {"type", type},
          {"repository", "HomericIntelligence/Odysseus"},
          {"issue", 27},
          {"parentTask", id},
          {"attemptGeneration", generation},
          {"requester", "research-worker"},
          {"requesterRole", requester_role},
          {"requesterSession", "research-session"},
          {"requesterWorker", "research-worker"},
          {"requestedStage", "state:needs-plan"},
          {"requestedRole", "plan"},
          {"requestedBudget", 1},
          {"artifact", artifact},
          {"children", children},
          {"causationId", "dispatch-" + generation},
          {"correlationId", id}};
}

json rework_request(const std::string& id, const std::string& request_id, const std::string& scope,
                    const std::string& generation, const std::string& head,
                    const std::string& requester_role = "implementation") {
  return {{"id", request_id},
          {"type", "rework"},
          {"repository", "HomericIntelligence/Odysseus"},
          {"issue", 27},
          {"parentTask", id},
          {"attemptGeneration", generation},
          {"requester", "review-worker"},
          {"requesterRole", requester_role},
          {"requesterSession", "review-session"},
          {"requesterWorker", "review-worker"},
          {"requestedStage", requested_stage_for_scope(scope)},
          {"requestedRole", requested_role_for_scope(scope)},
          {"scope", scope},
          {"requestedBudget", 1},
          {"artifact", head},
          {"findingsRef", "reviews/" + request_id},
          {"causationId", "dispatch-" + generation},
          {"correlationId", id}};
}

struct ControlledPublisher : FakeNatsPublisher {
  struct DurableCall {
    std::string subject;
    std::string payload;
    std::string messageId;
    bool delivered;
  };
  bool fail_durable = false;
  std::vector<DurableCall> durable_calls;

  bool publish_durable(const std::string& subject, const std::string& payload,
                       const std::string& message_id) override {
    const bool delivered = !fail_durable;
    durable_calls.push_back({subject, payload, message_id, delivered});
    if (delivered) calls.push_back({subject, payload});
    return delivered;
  }
};

struct FactoryOutboxEnv {
  std::shared_ptr<MockGitHubClient> gh = std::make_shared<MockGitHubClient>();
  std::unique_ptr<Store> store;
  AuthMiddleware auth{"factory-outbox-key"};
  ControlledPublisher publisher;
  std::unique_ptr<FactoryService> service;

  FactoryOutboxEnv() {
    store = std::make_unique<Store>(gh);
    service = std::make_unique<FactoryService>(*store, auth, factory_config(), &publisher);
  }
};

}  // namespace

TEST(FactoryServiceOutbox, DispatchesAdmissionOnlyAfterLabelProjectionIsConfirmed) {
  FactoryOutboxEnv env;
  const std::string issue_key = "HomericIntelligence/Odysseus#27";
  env.gh->issue_labels[issue_key] = {"state:needs-research", "bug"};
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["labelProjection"]["status"], "applied");
  EXPECT_EQ(admitted.body["outbox"].size(), 1u);
  EXPECT_EQ(admitted.body["outbox"][0]["kind"], "admission");
  EXPECT_EQ(admitted.body["outbox"][0]["status"], "dispatched");
  EXPECT_EQ(admitted.body["outbox"][0]["attempts"], 1);
  EXPECT_EQ(admitted.body["admission"]["id"], admitted.body["outbox"][0]["id"]);

  ASSERT_EQ(env.publisher.durable_calls.size(), 1u);
  const auto& call = env.publisher.durable_calls[0];
  EXPECT_EQ(call.subject, "hi.myrmidon.pipeline.research.task." + id);
  EXPECT_TRUE(call.delivered);
  EXPECT_EQ(call.messageId,
            "factory-outbox-" + admitted.body["outbox"][0]["id"].get<std::string>());
  const auto payload = json::parse(call.payload);
  EXPECT_EQ(payload["schema"], "hi/agamemnon/factory-dispatch/v1");
  EXPECT_EQ(payload["taskId"], id);
  EXPECT_EQ(payload["repository"], "HomericIntelligence/Odysseus");
  EXPECT_EQ(payload["issue"], 27);
  EXPECT_EQ(payload["state"], "state:needs-research");
  EXPECT_EQ(payload["generation"], 2);
  EXPECT_EQ(payload["attempt"], 1);
  EXPECT_EQ(payload["role"], "research");
  EXPECT_EQ(payload["rework"], false);
  EXPECT_EQ(payload["outboxId"], admitted.body["outbox"][0]["id"]);
  EXPECT_FALSE(call.payload.find("factory-outbox-key") != std::string::npos);

  const auto persisted = env.service->get_task(id);
  ASSERT_EQ(persisted.status, 200);
  EXPECT_EQ(persisted.body["outbox"][0]["status"], "dispatched");
  EXPECT_EQ(persisted.body["outbox"][0]["subject"], call.subject);

  env.publisher.durable_calls.clear();
  const auto reconciled = env.service->reconcile_outbox();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["checked"], 1);
  EXPECT_EQ(reconciled.body["dispatched"], 0);
  EXPECT_EQ(reconciled.body["pending"], 0);
  EXPECT_TRUE(env.publisher.durable_calls.empty());
}

TEST(FactoryServiceOutbox, PendingProjectionBlocksDispatchUntilReconcileAppliesLabels) {
  FactoryOutboxEnv env;
  env.gh->fail_label_projection = true;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["labelProjection"]["status"], "pending");
  EXPECT_EQ(admitted.body["outbox"][0]["status"], "pending");
  EXPECT_TRUE(env.publisher.durable_calls.empty());

  env.gh->fail_label_projection = false;
  const auto reconciled = env.service->reconcile_labels();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["applied"], 1);
  EXPECT_EQ(env.publisher.durable_calls.size(), 1u);
  EXPECT_EQ(env.publisher.durable_calls[0].subject, "hi.myrmidon.pipeline.research.task." + id);
  const auto task = env.service->get_task(id);
  ASSERT_EQ(task.status, 200);
  EXPECT_EQ(task.body["outbox"][0]["status"], "dispatched");

  const auto repeated = env.service->reconcile_labels();
  ASSERT_EQ(repeated.status, 200);
  const auto outbox = env.service->reconcile_outbox();
  ASSERT_EQ(outbox.status, 200);
  EXPECT_EQ(outbox.body["dispatched"], 0);
  EXPECT_EQ(outbox.body["pending"], 0);
  EXPECT_EQ(env.publisher.durable_calls.size(), 1u);
}

TEST(FactoryServiceOutbox, PublishFailureRemainsPendingAndRetriesIdenticalMessage) {
  FactoryOutboxEnv env;
  env.publisher.fail_durable = true;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["outbox"][0]["status"], "pending");
  EXPECT_EQ(admitted.body["outbox"][0]["attempts"], 1);
  EXPECT_EQ(admitted.body["outbox"][0]["lastError"], "publish_failed");
  ASSERT_EQ(env.publisher.durable_calls.size(), 1u);
  EXPECT_FALSE(env.publisher.durable_calls[0].delivered);

  const auto failed_reconcile = env.service->reconcile_outbox();
  ASSERT_EQ(failed_reconcile.status, 200) << failed_reconcile.body.dump();
  EXPECT_EQ(failed_reconcile.body["dispatched"], 0);
  EXPECT_EQ(failed_reconcile.body["pending"], 1);
  EXPECT_EQ(env.publisher.durable_calls.size(), 2u);
  EXPECT_EQ(env.publisher.durable_calls[1].payload, env.publisher.durable_calls[0].payload);
  EXPECT_EQ(env.publisher.durable_calls[1].messageId, env.publisher.durable_calls[0].messageId);

  env.publisher.fail_durable = false;
  const auto reconciled = env.service->reconcile_outbox();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["dispatched"], 1);
  EXPECT_EQ(reconciled.body["pending"], 0);
  ASSERT_EQ(env.publisher.durable_calls.size(), 3u);
  EXPECT_TRUE(env.publisher.durable_calls[2].delivered);
  EXPECT_EQ(env.publisher.durable_calls[2].payload, env.publisher.durable_calls[0].payload);
  EXPECT_EQ(env.publisher.durable_calls[2].messageId, env.publisher.durable_calls[0].messageId);
  const auto task = env.service->get_task(id);
  ASSERT_EQ(task.status, 200);
  EXPECT_EQ(task.body["outbox"][0]["status"], "dispatched");
  EXPECT_EQ(task.body["outbox"][0]["attempts"], 3);
  EXPECT_FALSE(task.body["outbox"][0].contains("lastError"));
}

TEST(FactoryServiceOutbox, PauseAndVerdictSupersedeStalePendingAdmissions) {
  FactoryOutboxEnv env;
  env.gh->fail_label_projection = true;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  const std::string stale_id = admitted.body["outbox"][0]["id"].get<std::string>();
  EXPECT_EQ(admitted.body["outbox"][0]["status"], "pending");

  const auto asked = env.service->ask_clarification(
      id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Scope?"}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  EXPECT_EQ(asked.body["outbox"][0]["status"], "superseded");
  EXPECT_EQ(asked.body["outbox"][0]["supersededReason"], "clarification_asked");

  env.gh->fail_label_projection = false;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  const auto reconciled = env.service->reconcile_labels();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_TRUE(env.publisher.durable_calls.empty());

  const auto readmitted = env.service->admit(id, json::object());
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();
  EXPECT_EQ(readmitted.body["generation"], 3);
  ASSERT_EQ(env.publisher.durable_calls.size(), 1u);
  const auto payload = json::parse(env.publisher.durable_calls[0].payload);
  EXPECT_EQ(payload["generation"], 3);
  EXPECT_NE(payload["outboxId"], stale_id);
  EXPECT_EQ(readmitted.body["outbox"].size(), 2u);
  EXPECT_EQ(readmitted.body["outbox"][0]["status"], "superseded");
  EXPECT_EQ(readmitted.body["outbox"][1]["status"], "dispatched");

  const auto artifact = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", 3}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();
  const auto verdict = env.service->record_verdict(id, {{"kind", "research-go"},
                                                        {"artifact", "sha256:r"},
                                                        {"reviewer", "reviewer-1"},
                                                        {"author", "research-worker"}});
  ASSERT_EQ(verdict.status, 200) << verdict.body.dump();
  EXPECT_TRUE(verdict.body["pendingAdmission"].get<bool>());
  EXPECT_TRUE(verdict.body["claim"].is_null());
}

TEST(FactoryServiceOutbox, VerdictSupersedesPendingAdmissionBeforeNextStage) {
  FactoryOutboxEnv env;
  env.gh->fail_label_projection = true;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  ASSERT_EQ(admitted.body["outbox"][0]["status"], "pending");
  const auto artifact = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", 2}});
  ASSERT_EQ(artifact.status, 200);
  const auto verdict = env.service->record_verdict(id, {{"kind", "research-go"},
                                                        {"artifact", "sha256:r"},
                                                        {"reviewer", "reviewer-1"},
                                                        {"author", "research-worker"}});
  ASSERT_EQ(verdict.status, 200) << verdict.body.dump();
  EXPECT_EQ(verdict.body["outbox"][0]["status"], "superseded");
  EXPECT_EQ(verdict.body["outbox"][0]["supersededReason"], "verdict");
  env.gh->fail_label_projection = false;
  env.service->reconcile_labels();
  env.service->reconcile_outbox();
  EXPECT_TRUE(env.publisher.durable_calls.empty());
  const auto next = env.service->admit(id, json::object());
  ASSERT_EQ(next.status, 200) << next.body.dump();
  EXPECT_EQ(next.body["state"], "state:needs-plan");
  ASSERT_EQ(env.publisher.durable_calls.size(), 1u);
  EXPECT_EQ(env.publisher.durable_calls[0].subject, "hi.myrmidon.pipeline.plan.task." + id);
  EXPECT_EQ(json::parse(env.publisher.durable_calls[0].payload)["role"], "plan");
}

TEST(FactoryServiceWorkerLease, ClaimRequiresDispatchedAdmissionAndFencesOwners) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  const auto claim_body = [](int generation, const std::string& role, const std::string& suffix) {
    return json{{"generation", generation},         {"role", role},
                {"agentId", "agent-" + suffix},     {"workerId", "worker-" + suffix},
                {"sessionId", "session-" + suffix}, {"leaseSeconds", 60}};
  };

  const auto inactive = env.service->claim_task(id, claim_body(1, "research", "1"));
  ASSERT_EQ(inactive.status, 409);
  EXPECT_EQ(inactive.body["error"], "claim_inactive");

  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const int generation = admitted.body.value("generation", 0);
  ASSERT_EQ(generation, 2);

  const auto wrong_role = env.service->claim_task(id, claim_body(generation, "plan", "1"));
  ASSERT_EQ(wrong_role.status, 409);
  EXPECT_EQ(wrong_role.body["error"], "role_mismatch");
  const auto stale = env.service->claim_task(id, claim_body(generation - 1, "research", "1"));
  ASSERT_EQ(stale.status, 409);
  EXPECT_EQ(stale.body["error"], "stale_generation");
  const auto bad_lease = env.service->claim_task(id, {{"generation", generation},
                                                      {"role", "research"},
                                                      {"agentId", "agent-1"},
                                                      {"workerId", "worker-1"},
                                                      {"sessionId", "session-1"},
                                                      {"leaseSeconds", 0}});
  ASSERT_EQ(bad_lease.status, 400);
  EXPECT_EQ(bad_lease.body["error"], "invalid_lease_seconds");
  const auto missing_identity = env.service->claim_task(
      id, {{"generation", generation}, {"role", "research"}, {"agentId", "agent-1"}});
  ASSERT_EQ(missing_identity.status, 400);
  EXPECT_EQ(missing_identity.body["error"], "missing_claim_identity");

  const auto claimed = env.service->claim_task(id, claim_body(generation, "research", "1"));
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  ASSERT_FALSE(lease_id.empty());
  EXPECT_EQ(claimed.body["claim"]["agentId"], "agent-1");
  EXPECT_EQ(claimed.body["claim"]["workerId"], "worker-1");
  EXPECT_EQ(claimed.body["claim"]["sessionId"], "session-1");
  EXPECT_EQ(claimed.body["claim"]["leaseSeconds"], 60);
  EXPECT_EQ(claimed.body["claim"]["generation"], generation);
  EXPECT_EQ(claimed.body["claim"]["role"], "research");
  EXPECT_TRUE(claimed.body["claim"].contains("leaseExpiresAt"));
  EXPECT_TRUE(claimed.body["claim"].contains("heartbeatAt"));

  const auto other = env.service->claim_task(id, claim_body(generation, "research", "2"));
  ASSERT_EQ(other.status, 409);
  EXPECT_EQ(other.body["error"], "claim_leased");
  const auto repeated = env.service->claim_task(id, claim_body(generation, "research", "1"));
  ASSERT_EQ(repeated.status, 200) << repeated.body.dump();
  EXPECT_EQ(repeated.body["claim"]["leaseId"], lease_id);

  const auto stale_artifact = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                                {"artifact", "sha256:r"},
                                                                {"generation", generation},
                                                                {"leaseId", "lease-wrong"}});
  ASSERT_EQ(stale_artifact.status, 409);
  EXPECT_EQ(stale_artifact.body["error"], "claim_lease_mismatch");
  const auto artifact = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                          {"artifact", "sha256:r"},
                                                          {"generation", generation},
                                                          {"leaseId", lease_id}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();

  const auto stale_question = env.service->ask_clarification(id, {{"questionId", "Q-lease"},
                                                                  {"scopeRevision", "rev-lease"},
                                                                  {"question", "Scope?"},
                                                                  {"leaseId", "lease-wrong"}});
  ASSERT_EQ(stale_question.status, 409);
  EXPECT_EQ(stale_question.body["error"], "claim_lease_mismatch");
  const auto question = env.service->ask_clarification(id, {{"questionId", "Q-lease"},
                                                            {"scopeRevision", "rev-lease"},
                                                            {"question", "Scope?"},
                                                            {"leaseId", lease_id}});
  ASSERT_EQ(question.status, 201) << question.body.dump();
}

TEST(FactoryServiceWorkerLease, ClaimRequiresConfirmedLabelsAndDispatchedAdmission) {
  FactoryOutboxEnv env;
  env.gh->fail_label_projection = true;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  const int generation = admitted.body.value("generation", 0);
  const auto pending = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "research"},
                                                    {"agentId", "agent"},
                                                    {"workerId", "worker"},
                                                    {"sessionId", "session"}});
  ASSERT_EQ(pending.status, 409);
  EXPECT_EQ(pending.body["error"], "label_projection_pending");

  env.gh->fail_label_projection = true;
  env.publisher.fail_durable = true;
  env.gh->fail_label_projection = false;
  env.service->reconcile_labels();
  const auto undispatched = env.service->get_task(id);
  ASSERT_EQ(undispatched.status, 200);
  EXPECT_EQ(undispatched.body["outbox"][0]["status"], "pending");
  const auto not_dispatched = env.service->claim_task(id, {{"generation", generation},
                                                           {"role", "research"},
                                                           {"agentId", "agent"},
                                                           {"workerId", "worker"},
                                                           {"sessionId", "session"}});
  ASSERT_EQ(not_dispatched.status, 409);
  EXPECT_EQ(not_dispatched.body["error"], "admission_not_dispatched");
}

TEST(FactoryServiceWorkerLease, HeartbeatAndExpiryFenceStaleWorkerTakeover) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  const int generation = admitted.body.value("generation", 0);
  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "research"},
                                                    {"agentId", "agent-1"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "session-1"},
                                                    {"leaseSeconds", 1}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  ASSERT_FALSE(lease_id.empty());

  const auto missing = env.service->heartbeat_task(id, {{"generation", generation}});
  ASSERT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "missing_lease_id");
  const auto wrong_lease = env.service->heartbeat_task(
      id, {{"generation", generation}, {"leaseId", "lease-wrong"}, {"workerId", "worker-1"}});
  ASSERT_EQ(wrong_lease.status, 409);
  EXPECT_EQ(wrong_lease.body["error"], "claim_lease_mismatch");
  const auto wrong_worker = env.service->heartbeat_task(
      id, {{"generation", generation}, {"leaseId", lease_id}, {"workerId", "worker-9"}});
  ASSERT_EQ(wrong_worker.status, 409);
  EXPECT_EQ(wrong_worker.body["error"], "claim_owner_mismatch");
  const auto beat = env.service->heartbeat_task(
      id, {{"generation", generation}, {"leaseId", lease_id}, {"workerId", "worker-1"}});
  ASSERT_EQ(beat.status, 200) << beat.body.dump();
  EXPECT_TRUE(beat.body["claim"].contains("heartbeatAt"));
  EXPECT_TRUE(beat.body["claim"].contains("leaseExpiresAt"));

  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  const auto expired_beat = env.service->heartbeat_task(
      id, {{"generation", generation}, {"leaseId", lease_id}, {"workerId", "worker-1"}});
  ASSERT_EQ(expired_beat.status, 409);
  EXPECT_EQ(expired_beat.body["error"], "claim_expired");
  const auto expired_artifact =
      env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                        {"artifact", "sha256:r"},
                                        {"generation", generation},
                                        {"leaseId", lease_id}});
  ASSERT_EQ(expired_artifact.status, 409);
  EXPECT_EQ(expired_artifact.body["error"], "claim_expired");
  const auto expired_question =
      env.service->ask_clarification(id, {{"questionId", "Q-expired"},
                                          {"scopeRevision", "rev-expired"},
                                          {"question", "Scope?"},
                                          {"leaseId", lease_id}});
  ASSERT_EQ(expired_question.status, 409);
  EXPECT_EQ(expired_question.body["error"], "claim_expired");
  const auto expired_release = env.service->release_task(
      id, {{"generation", generation}, {"leaseId", lease_id}, {"workerId", "worker-1"}});
  ASSERT_EQ(expired_release.status, 409);
  EXPECT_EQ(expired_release.body["error"], "claim_expired");
  const auto expired_request = env.service->submit_work_request(
      id, {{"id", "wr-expired"},
           {"type", "rework"},
           {"repository", "HomericIntelligence/Odysseus"},
           {"issue", 27},
           {"parentTask", id},
           {"attemptGeneration", std::to_string(generation)},
           {"requester", "worker-1:review"},
           {"requesterRole", "research"},
           {"requesterSession", "review-session"},
           {"requesterWorker", "worker-1"},
           {"requestedStage", "state:research-no-go"},
           {"requestedRole", "research"},
           {"scope", "requirements"},
           {"requestedBudget", 1},
           {"artifact", ""},
           {"findingsRef", "findings/expired"},
           {"causationId", "dispatch-" + std::to_string(generation)},
           {"correlationId", id}});
  ASSERT_EQ(expired_request.status, 409);
  EXPECT_EQ(expired_request.body["error"], "claim_expired");

  const auto reclaimed = env.service->claim_task(id, {{"generation", generation},
                                                      {"role", "research"},
                                                      {"agentId", "agent-2"},
                                                      {"workerId", "worker-2"},
                                                      {"sessionId", "session-2"},
                                                      {"leaseSeconds", 60}});
  ASSERT_EQ(reclaimed.status, 200) << reclaimed.body.dump();
  const auto new_lease_id = reclaimed.body["claim"].value("leaseId", "");
  ASSERT_FALSE(new_lease_id.empty());
  EXPECT_NE(new_lease_id, lease_id);
  EXPECT_EQ(reclaimed.body["claim"]["generation"], generation);

  const auto old_beat = env.service->heartbeat_task(
      id, {{"generation", generation}, {"leaseId", lease_id}, {"workerId", "worker-1"}});
  ASSERT_EQ(old_beat.status, 409);
  EXPECT_EQ(old_beat.body["error"], "claim_lease_mismatch");
  const auto old_artifact = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                              {"artifact", "sha256:old"},
                                                              {"generation", generation},
                                                              {"leaseId", lease_id}});
  ASSERT_EQ(old_artifact.status, 409);
  EXPECT_EQ(old_artifact.body["error"], "claim_lease_mismatch");
  const auto new_artifact = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                              {"artifact", "sha256:new"},
                                                              {"generation", generation},
                                                              {"leaseId", new_lease_id}});
  ASSERT_EQ(new_artifact.status, 200) << new_artifact.body.dump();
}

TEST(FactoryServiceWorkerLease, ReleaseClearsLeaseForAnotherWorker) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  const int generation = admitted.body.value("generation", 0);
  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "research"},
                                                    {"agentId", "agent-1"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "session-1"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");

  const auto wrong =
      env.service->release_task(id, {{"generation", generation}, {"leaseId", "lease-wrong"}});
  ASSERT_EQ(wrong.status, 409);
  EXPECT_EQ(wrong.body["error"], "claim_lease_mismatch");
  const auto released = env.service->release_task(id, {{"generation", generation},
                                                       {"leaseId", lease_id},
                                                       {"workerId", "worker-1"},
                                                       {"reason", "handoff"}});
  ASSERT_EQ(released.status, 200) << released.body.dump();
  EXPECT_FALSE(released.body["claim"].contains("leaseId"));
  EXPECT_FALSE(released.body["claim"].contains("workerId"));
  EXPECT_EQ(released.body["claim"]["releasedAt"].is_string(), true);
  EXPECT_EQ(released.body["claim"]["releasedReason"], "handoff");
  EXPECT_EQ(released.body["claim"]["generation"], generation);
  EXPECT_EQ(released.body["claim"]["role"], "research");

  const auto old_artifact = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                              {"artifact", "sha256:r"},
                                                              {"generation", generation},
                                                              {"leaseId", lease_id}});
  ASSERT_EQ(old_artifact.status, 200) << old_artifact.body.dump();
  const auto next = env.service->claim_task(id, {{"generation", generation},
                                                 {"role", "research"},
                                                 {"agentId", "agent-2"},
                                                 {"workerId", "worker-2"},
                                                 {"sessionId", "session-2"},
                                                 {"leaseSeconds", 60}});
  ASSERT_EQ(next.status, 200) << next.body.dump();
  EXPECT_NE(next.body["claim"]["leaseId"], lease_id);
}

TEST(FactoryServiceOutbox, ReconcileAdmissionsAdvancesConfirmedVerdictAndDispatchesNextRole) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const auto artifact = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:r1"}, {"generation", 2}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();
  const auto verdict = env.service->record_verdict(id, {{"kind", "research-go"},
                                                        {"artifact", "sha256:r1"},
                                                        {"reviewer", "reviewer-1"},
                                                        {"author", "research-worker"},
                                                        {"findingsRef", "reviews/r1"},
                                                        {"findings", {{"summary", "approved"}}}});
  ASSERT_EQ(verdict.status, 200) << verdict.body.dump();
  EXPECT_EQ(verdict.body["state"], "state:research-go");
  EXPECT_TRUE(verdict.body["pendingAdmission"].get<bool>());
  ASSERT_EQ(verdict.body["verdicts"].size(), 1u);
  EXPECT_EQ(verdict.body["verdicts"][0]["findingsRef"], "reviews/r1");
  EXPECT_EQ(verdict.body["verdicts"][0]["findings"]["summary"], "approved");
  ASSERT_EQ(env.publisher.durable_calls.size(), 1u);

  const auto advanced = env.service->reconcile_admissions();
  ASSERT_EQ(advanced.status, 200) << advanced.body.dump();
  EXPECT_EQ(advanced.body["checked"], 1);
  EXPECT_EQ(advanced.body["admitted"], 1);
  EXPECT_EQ(advanced.body["pending"], 0);
  const auto task = env.service->get_task(id);
  ASSERT_EQ(task.status, 200);
  EXPECT_EQ(task.body["state"], "state:needs-plan");
  EXPECT_EQ(task.body["generation"], 3);
  EXPECT_EQ(task.body["claim"]["role"], "plan");
  EXPECT_EQ(task.body["labelProjection"]["state"], "state:needs-plan");
  EXPECT_EQ(task.body["labelProjection"]["status"], "applied");
  EXPECT_FALSE(task.body["pendingAdmission"].get<bool>());
  ASSERT_EQ(env.publisher.durable_calls.size(), 2u);
  EXPECT_EQ(env.publisher.durable_calls[1].subject, "hi.myrmidon.pipeline.plan.task." + id);
  const auto payload = json::parse(env.publisher.durable_calls[1].payload);
  EXPECT_EQ(payload["generation"], 3);
  EXPECT_EQ(payload["role"], "plan");
  EXPECT_EQ(payload["lastVerdict"]["kind"], "research-go");
  EXPECT_EQ(payload["lastVerdict"]["findingsRef"], "reviews/r1");

  const auto repeated = env.service->reconcile_admissions();
  ASSERT_EQ(repeated.status, 200);
  EXPECT_EQ(repeated.body["admitted"], 0);
  EXPECT_EQ(env.publisher.durable_calls.size(), 2u);
}

TEST(FactoryServiceOutbox, ReconcileAdmissionsWaitsForConfirmedLabelsAndRoutesNoGoFindings) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const auto artifact = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:r1"}, {"generation", 2}});
  ASSERT_EQ(artifact.status, 200);

  env.gh->fail_label_projection = true;
  const auto no_go =
      env.service->record_verdict(id, {{"kind", "research-no-go"},
                                       {"artifact", "sha256:r1"},
                                       {"reviewer", "reviewer-1"},
                                       {"author", "research-worker"},
                                       {"findingsRef", "reviews/r1-no-go"},
                                       {"findings", {{"summary", "missing evidence"}}}});
  ASSERT_EQ(no_go.status, 200) << no_go.body.dump();
  EXPECT_EQ(no_go.body["labelProjection"]["status"], "pending");
  const auto blocked = env.service->reconcile_admissions();
  ASSERT_EQ(blocked.status, 200) << blocked.body.dump();
  EXPECT_EQ(blocked.body["admitted"], 0);
  EXPECT_EQ(blocked.body["pending"], 1);
  ASSERT_EQ(env.publisher.durable_calls.size(), 1u);

  env.gh->fail_label_projection = false;
  const auto labels = env.service->reconcile_labels();
  ASSERT_EQ(labels.status, 200) << labels.body.dump();
  EXPECT_EQ(labels.body["applied"], 1);
  const auto advanced = env.service->reconcile_admissions();
  ASSERT_EQ(advanced.status, 200) << advanced.body.dump();
  EXPECT_EQ(advanced.body["admitted"], 1);
  EXPECT_EQ(advanced.body["pending"], 0);
  const auto task = env.service->get_task(id);
  ASSERT_EQ(task.status, 200);
  EXPECT_EQ(task.body["state"], "state:needs-research");
  EXPECT_EQ(task.body["claim"]["role"], "research");
  EXPECT_EQ(task.body["generation"], 3);
  EXPECT_EQ(task.body["attempt"], 2);
  ASSERT_EQ(env.publisher.durable_calls.size(), 2u);
  const auto payload = json::parse(env.publisher.durable_calls[1].payload);
  EXPECT_EQ(payload["rework"], true);
  EXPECT_EQ(payload["attempt"], 2);
  EXPECT_EQ(payload["lastVerdict"]["kind"], "research-no-go");
  EXPECT_EQ(payload["lastVerdict"]["findingsRef"], "reviews/r1-no-go");
}

TEST(FactoryServiceAuth, RequiresGitHubPersistenceAndConfiguredAuthentication) {
  AuthMiddleware open_auth{""};
  Store memory_only;
  EXPECT_THROW(FactoryService(memory_only, open_auth), std::invalid_argument);

  auto gh = std::make_shared<MockGitHubClient>();
  Store persisted(gh);
  EXPECT_THROW(FactoryService(persisted, open_auth), std::invalid_argument);
}

TEST(FactoryServiceIntake, PersistsTaskToGitHubAndDeduplicatesAssignment) {
  FactoryEnv env;
  const auto created = env.service->create_task(task_request());
  ASSERT_EQ(created.status, 201) << created.body.dump();
  const auto id = created.body.value("id", "");
  EXPECT_FALSE(id.empty());
  EXPECT_EQ(created.body["state"], "state:needs-research");
  EXPECT_EQ(created.body["generation"], 1);
  EXPECT_EQ(created.body["attempt"], 1);
  EXPECT_TRUE(created.body["pendingAdmission"].get<bool>());
  EXPECT_FALSE(created.body.contains("_github_issue"));

  ASSERT_EQ(env.gh->created_issues.size(), 1u);
  const auto& issue = env.gh->created_issues["1"];
  EXPECT_EQ(issue["label"], "agamemnon-factory-task");
  EXPECT_NE(issue["body"].get<std::string>().find("factory-tasks/" + id), std::string::npos);

  const auto duplicate = env.service->create_task(task_request());
  ASSERT_EQ(duplicate.status, 200) << duplicate.body.dump();
  EXPECT_EQ(duplicate.body["id"], id);
  EXPECT_EQ(env.gh->created_issues.size(), 1u);
}

TEST(FactoryServiceIntake, AcceptsNeedsPlanBypassAndRejectsInvalidLabelSets) {
  FactoryEnv env;
  const auto bypass = env.service->create_task(
      task_request("HomericIntelligence/Agamemnon", 5, {"state:needs-plan"}));
  ASSERT_EQ(bypass.status, 201) << bypass.body.dump();
  EXPECT_EQ(bypass.body["state"], "state:needs-plan");

  const auto missing = env.service->create_task(task_request("homeric/repo", 1, {}));
  EXPECT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "missing_state_label");

  const auto duplicate = env.service->create_task(
      task_request("homeric/repo", 1, {"state:needs-research", "state:needs-plan"}));
  EXPECT_EQ(duplicate.status, 400);
  EXPECT_EQ(duplicate.body["error"], "duplicate_state_label");

  const auto unknown = env.service->create_task(task_request("homeric/repo", 1, {"state:bogus"}));
  EXPECT_EQ(unknown.status, 400);
  EXPECT_EQ(unknown.body["error"], "unknown_state_label");

  for (const std::string state :
       {"state:skip", "state:research-go", "state:plan-go", "state:implementation-go"}) {
    SCOPED_TRACE(state);
    const auto ineligible = env.service->create_task(task_request("homeric/repo", 1, {state}));
    EXPECT_EQ(ineligible.status, 409);
    EXPECT_EQ(ineligible.body["error"], "ineligible_state");
  }

  EXPECT_EQ(
      env.service->create_task(task_request("not a repo", 1, {"state:needs-research"})).status,
      400);
  EXPECT_EQ(
      env.service->create_task(task_request("homeric/repo", 0, {"state:needs-research"})).status,
      400);
  EXPECT_EQ(
      env.service->create_task({{"repository", "homeric/repo"}, {"issue", 1}, {"labels", "x"}})
          .status,
      400);
  EXPECT_EQ(env.service->create_task(json::array()).status, 400);
}

TEST(FactoryServiceIntake, KeepsClarificationLabelOrthogonalToSavedState) {
  FactoryEnv env;
  const auto created = env.service->create_task(
      task_request("homeric/repo", 9, {"state:needs-research", "attention:clarification"}));
  ASSERT_EQ(created.status, 201) << created.body.dump();
  EXPECT_EQ(created.body["state"], "state:needs-research");
}

TEST(FactoryServiceStore, ListsPaginatesAndSurvivesRestartHydration) {
  FactoryEnv env;
  const auto first = create_id(env, task_request("homeric/a", 1));
  const auto second = create_id(env, task_request("homeric/a", 2));
  const auto third = create_id(env, task_request("homeric/a", 3));

  const auto page1 = env.service->list_tasks(2, 0);
  ASSERT_EQ(page1.status, 200);
  EXPECT_EQ(page1.body["total"], 3);
  EXPECT_EQ(page1.body["tasks"].size(), 2u);
  const auto page2 = env.service->list_tasks(2, 2);
  ASSERT_EQ(page2.status, 200);
  EXPECT_EQ(page2.body["tasks"].size(), 1u);
  std::vector<std::string> listed_ids;
  for (const auto& task : page1.body["tasks"]) listed_ids.push_back(task["id"].get<std::string>());
  listed_ids.push_back(page2.body["tasks"][0]["id"].get<std::string>());
  std::sort(listed_ids.begin(), listed_ids.end());
  std::vector<std::string> expected_ids{first, second, third};
  std::sort(expected_ids.begin(), expected_ids.end());
  EXPECT_EQ(listed_ids, expected_ids);

  const auto fetched = env.service->get_task(first);
  ASSERT_EQ(fetched.status, 200);
  EXPECT_EQ(fetched.body["issue"], 1);
  const auto absent = env.service->get_task("missing");
  EXPECT_EQ(absent.status, 404);

  rehydrate(*env.gh, "agamemnon-factory-task");
  Store restarted_store(env.gh);
  FactoryService restarted(restarted_store, env.auth);
  const auto hydrated = restarted.get_task(third);
  ASSERT_EQ(hydrated.status, 200) << hydrated.body.dump();
  EXPECT_EQ(hydrated.body["repository"], "homeric/a");
  EXPECT_EQ(hydrated.body["issue"], 3);
  EXPECT_EQ(restarted.list_tasks(50, 0).body["total"], 3);
}

TEST(FactoryServiceAdmission, ConsumesEligibleStateIntoOnePendingAdmission) {
  FactoryEnv env;
  const auto id = create_id(env);

  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["generation"], 2);
  EXPECT_EQ(admitted.body["state"], "state:needs-research");
  EXPECT_EQ(admitted.body["claim"]["role"], "research");
  EXPECT_EQ(admitted.body["claim"]["generation"], 2);
  EXPECT_FALSE(admitted.body["pendingAdmission"].get<bool>());
  ASSERT_EQ(admitted.body["outbox"].size(), 1u);
  EXPECT_EQ(admitted.body["outbox"][0]["status"], "pending");
  EXPECT_EQ(admitted.body["outbox"][0]["generation"], 2);
  EXPECT_EQ(admitted.body["admission"]["role"], "research");
  EXPECT_EQ(admitted.body["admission"]["state"], "state:needs-research");

  const auto again = env.service->admit(id, json::object());
  EXPECT_EQ(again.status, 409);
  EXPECT_EQ(again.body["error"], "already_admitted");
  EXPECT_EQ(env.service->get_task(id).body["outbox"].size(), 1u);
}

TEST(FactoryServiceAdmission, RejectsSkipStateAndUnknownTask) {
  FactoryEnv env;
  const auto stored = env.store->create_factory_task(json{{"id", "factory-skip"},
                                                          {"repository", "homeric/repo"},
                                                          {"issue", 4},
                                                          {"state", "state:skip"},
                                                          {"pendingAdmission", true},
                                                          {"generation", 1}});
  ASSERT_FALSE(stored.is_null());
  const auto skipped = env.service->admit("factory-skip", json::object());
  EXPECT_EQ(skipped.status, 409);
  EXPECT_EQ(skipped.body["error"], "not_admissible");
  EXPECT_EQ(env.service->admit("missing", json::object()).status, 404);
}

TEST(FactoryServiceArtifacts, RequireActiveClaimMatchingKindAndGeneration) {
  FactoryEnv env;
  const auto id = create_id(env);

  const auto inactive = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:a"}, {"generation", 1}});
  EXPECT_EQ(inactive.status, 409);
  EXPECT_EQ(inactive.body["error"], "claim_inactive");

  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  const int generation = admitted.body.value("generation", 0);

  const auto stale = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:a"}, {"generation", 1}});
  EXPECT_EQ(stale.status, 409);
  EXPECT_EQ(stale.body["error"], "stale_generation");

  const auto mismatched = env.service->record_artifact(
      id, {{"artifactKind", "pr-head"}, {"artifact", "sha256:a"}, {"generation", generation}});
  EXPECT_EQ(mismatched.status, 409);
  EXPECT_EQ(mismatched.body["error"], "artifact_kind_mismatch");

  const auto missing = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", ""}, {"generation", generation}});
  EXPECT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "missing_artifact");

  const auto recorded = env.service->record_artifact(
      id,
      {{"artifactKind", "research-digest"}, {"artifact", "sha256:a"}, {"generation", generation}});
  ASSERT_EQ(recorded.status, 200) << recorded.body.dump();
  EXPECT_EQ(recorded.body["artifact"], "sha256:a");
  EXPECT_EQ(recorded.body["artifacts"]["researchDigest"], "sha256:a");
  EXPECT_EQ(recorded.body["artifactHistory"].size(), 1u);
  EXPECT_FALSE(recorded.body["approvals"]["research"].get<bool>());

  const auto repeated = env.service->record_artifact(
      id,
      {{"artifactKind", "research-digest"}, {"artifact", "sha256:a"}, {"generation", generation}});
  ASSERT_EQ(repeated.status, 200);
  EXPECT_EQ(repeated.body["artifactHistory"].size(), 2u);
}

TEST(FactoryServiceVerdicts, BindToCurrentArtifactAndEnforceIndependentReviewer) {
  FactoryEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();

  const auto missing = env.service->record_verdict(
      id, {{"kind", "research-go"}, {"reviewer", "reviewer-1"}, {"author", "research-worker"}});
  EXPECT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "missing_binding");

  const auto wrong_kind = env.service->record_verdict(id, {{"kind", "research-go"},
                                                           {"artifactKind", "pr-head"},
                                                           {"artifact", "sha256:research-1"},
                                                           {"reviewer", "reviewer-1"},
                                                           {"author", "research-worker"}});
  EXPECT_EQ(wrong_kind.status, 409);
  EXPECT_EQ(wrong_kind.body["error"], "artifact_kind_mismatch");

  const auto self_review = env.service->record_verdict(id, {{"kind", "research-go"},
                                                            {"artifact", "sha256:research-1"},
                                                            {"reviewer", "research-worker"},
                                                            {"author", "research-worker"}});
  EXPECT_EQ(self_review.status, 409);
  EXPECT_EQ(self_review.body["error"], "self_review");

  const auto stale = env.service->record_verdict(id, {{"kind", "research-go"},
                                                      {"artifact", "sha256:old"},
                                                      {"reviewer", "reviewer-1"},
                                                      {"author", "research-worker"}});
  EXPECT_EQ(stale.status, 409);
  EXPECT_EQ(stale.body["error"], "stale_artifact");

  const auto accepted = env.service->record_verdict(id, {{"kind", "research-go"},
                                                         {"artifact", "sha256:research-1"},
                                                         {"reviewer", "reviewer-1"},
                                                         {"author", "research-worker"}});
  ASSERT_EQ(accepted.status, 200) << accepted.body.dump();
  EXPECT_EQ(accepted.body["state"], "state:research-go");
  EXPECT_TRUE(accepted.body["approvals"]["research"].get<bool>());
  EXPECT_TRUE(accepted.body["pendingAdmission"].get<bool>());
  EXPECT_TRUE(accepted.body["claim"].is_null());
  ASSERT_EQ(accepted.body["verdicts"].size(), 1u);
  EXPECT_EQ(accepted.body["verdicts"][0]["kind"], "research-go");

  const auto unknown = env.service->record_verdict(id, {{"kind", "bogus"}});
  EXPECT_EQ(unknown.status, 400);
  EXPECT_EQ(unknown.body["error"], "invalid_verdict_kind");
}

TEST(FactoryServiceVerdicts, DurableVerdictIdentityReplaysAndRejectsConflicts) {
  FactoryEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const json request = {{"verdictId", "verdict-1"},
                        {"kind", "research-go"},
                        {"artifact", "sha256:research-1"},
                        {"reviewer", "reviewer-1"},
                        {"author", "research-worker"}};
  const auto accepted = env.service->record_verdict(id, request);
  ASSERT_EQ(accepted.status, 200) << accepted.body.dump();
  ASSERT_EQ(accepted.body["verdicts"].size(), 1u);
  EXPECT_EQ(accepted.body["verdicts"][0]["verdictId"], "verdict-1");
  EXPECT_EQ(accepted.body["verdicts"][0]["stage"], "research");
  EXPECT_EQ(accepted.body["verdicts"][0]["generation"], 2);

  const auto replay = env.service->record_verdict(id, request);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["state"], "state:research-go");
  EXPECT_EQ(replay.body["verdicts"].size(), 1u);

  auto conflict = request;
  conflict["kind"] = "research-no-go";
  const auto conflict_response = env.service->record_verdict(id, conflict);
  EXPECT_EQ(conflict_response.status, 409);
  EXPECT_EQ(conflict_response.body["error"], "verdict_conflict");

  auto duplicate = request;
  duplicate["verdictId"] = "verdict-2";
  const auto duplicate_response = env.service->record_verdict(id, duplicate);
  EXPECT_EQ(duplicate_response.status, 409);
  EXPECT_EQ(duplicate_response.body["error"], "duplicate_verdict");

  auto invalid = request;
  invalid["verdictId"] = "bad id";
  const auto invalid_response = env.service->record_verdict(id, invalid);
  EXPECT_EQ(invalid_response.status, 400);
  EXPECT_EQ(invalid_response.body["error"], "invalid_verdict_id");

  auto bad_type = request;
  bad_type["verdictId"] = "verdict-2";
  bad_type["reviewer"] = 7;
  EXPECT_EQ(env.service->record_verdict(id, bad_type).status, 400);
  auto bad_identity = request;
  bad_identity["verdictId"] = "verdict-3";
  bad_identity["reviewer"] = "reviewer with space";
  const auto bad_identity_response = env.service->record_verdict(id, bad_identity);
  EXPECT_EQ(bad_identity_response.status, 400);
  EXPECT_EQ(bad_identity_response.body["error"], "invalid_verdict_identity");
}

TEST(FactoryServiceVerdicts, DriveRoleHandoffAcrossResearchPlanImplementationAndGreen) {
  FactoryEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();

  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", head["head"]},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();
  EXPECT_EQ(implementation_go.body["state"], "state:implementation-go");
  EXPECT_TRUE(implementation_go.body["approvals"]["implementation"].get<bool>());

  const auto green = env.service->admit(id, json::object());
  ASSERT_EQ(green.status, 200) << green.body.dump();
  EXPECT_EQ(green.body["generation"], 5);
  EXPECT_EQ(green.body["claim"]["role"], "drive-green");
  EXPECT_EQ(green.body["state"], "state:implementation-go");
  EXPECT_EQ(green.body["attempt"], 1);
}

TEST(FactoryServiceRework, ScopeDeterminesRouteInvalidationAndAttempt) {
  {
    FactoryEnv env;
    const auto head = drive_to_pr_head(env);
    const auto id = head["id"].get<std::string>();
    const auto response = env.service->submit_work_request(
        id, rework_request(id, "wr-impl", "implementation", "4", head["head"]));
    ASSERT_EQ(response.status, 201) << response.body.dump();
    EXPECT_EQ(response.body["state"], "state:implementation-no-go");
    EXPECT_TRUE(response.body["approvals"]["research"].get<bool>());
    EXPECT_TRUE(response.body["approvals"]["plan"].get<bool>());
    EXPECT_FALSE(response.body["approvals"]["implementation"].get<bool>());
    EXPECT_TRUE(response.body["pendingAdmission"].get<bool>());
    ASSERT_EQ(response.body["verdicts"].size(), 3u);
    EXPECT_EQ(response.body["verdicts"][2]["kind"], "implementation-no-go");
    EXPECT_EQ(response.body["verdicts"][2]["scope"], "implementation");

    const auto replay = env.service->submit_work_request(
        id, rework_request(id, "wr-impl", "implementation", "4", head["head"]));
    ASSERT_EQ(replay.status, 200) << replay.body.dump();
    EXPECT_EQ(replay.body["state"], "state:implementation-no-go");
    EXPECT_EQ(env.service->get_task(id).body["verdicts"].size(), 3u);

    const auto admitted = env.service->admit(id, json::object());
    ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
    EXPECT_EQ(admitted.body["state"], "state:plan-go");
    EXPECT_EQ(admitted.body["attempt"], 2);
    EXPECT_EQ(admitted.body["claim"]["role"], "implementation");
    EXPECT_EQ(admitted.body["generation"], 5);

    const auto stale = env.service->submit_work_request(
        id, rework_request(id, "wr-stale", "implementation", "4", head["head"]));
    EXPECT_EQ(stale.status, 409);
    EXPECT_EQ(stale.body["error"], "stale_generation");
  }
  {
    FactoryEnv env;
    const auto head = drive_to_pr_head(env);
    const auto id = head["id"].get<std::string>();
    const auto response = env.service->submit_work_request(
        id, rework_request(id, "wr-plan", "plan", "4", head["head"]));
    ASSERT_EQ(response.status, 201) << response.body.dump();
    EXPECT_EQ(response.body["state"], "state:plan-no-go");
    EXPECT_TRUE(response.body["approvals"]["research"].get<bool>());
    EXPECT_FALSE(response.body["approvals"]["plan"].get<bool>());
    EXPECT_FALSE(response.body["approvals"]["implementation"].get<bool>());

    const auto admitted = env.service->admit(id, json::object());
    ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
    EXPECT_EQ(admitted.body["state"], "state:needs-plan");
    EXPECT_EQ(admitted.body["claim"]["role"], "plan");
  }
  {
    FactoryEnv env;
    const auto head = drive_to_pr_head(env);
    const auto id = head["id"].get<std::string>();
    const auto response = env.service->submit_work_request(
        id, rework_request(id, "wr-req", "requirements", "4", head["head"]));
    ASSERT_EQ(response.status, 201) << response.body.dump();
    EXPECT_EQ(response.body["state"], "state:research-no-go");
    EXPECT_FALSE(response.body["approvals"]["research"].get<bool>());
    EXPECT_FALSE(response.body["approvals"]["plan"].get<bool>());
    EXPECT_FALSE(response.body["approvals"]["implementation"].get<bool>());

    const auto admitted = env.service->admit(id, json::object());
    ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
    EXPECT_EQ(admitted.body["state"], "state:needs-research");
    EXPECT_EQ(admitted.body["claim"]["role"], "research");
  }
}

TEST(FactoryServiceEscalation, WorkRequestRoutesTaskToNeedsHumanAndReleasesClaim) {
  FactoryOutboxEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto generation = std::to_string(task.value("generation", 2));
  const auto request = escalation_request(id, "wr-esc-1", generation, "sha256:research-1");

  auto missing_reason = request;
  missing_reason.erase("reason");
  const auto missing = env.service->submit_work_request(id, missing_reason);
  EXPECT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "missing_escalation_reason");

  auto typed_reason = request;
  typed_reason["reason"] = 5;
  const auto wrong_type = env.service->submit_work_request(id, typed_reason);
  EXPECT_EQ(wrong_type.status, 400);
  EXPECT_EQ(wrong_type.body["error"], "invalid_escalation_reason");

  auto empty_reason = request;
  empty_reason["reason"] = "";
  const auto empty = env.service->submit_work_request(id, empty_reason);
  EXPECT_EQ(empty.status, 400);
  EXPECT_EQ(empty.body["error"], "missing_escalation_reason");

  auto invalid_reason = request;
  invalid_reason["reason"] = "first line\nsecond line";
  const auto invalid = env.service->submit_work_request(id, invalid_reason);
  EXPECT_EQ(invalid.status, 400);
  EXPECT_EQ(invalid.body["error"], "invalid_escalation_reason");

  const auto before = env.service->get_task(id);
  ASSERT_EQ(before.status, 200) << before.body.dump();
  EXPECT_EQ(before.body["state"], "state:needs-research");
  EXPECT_FALSE(before.body["claim"].is_null());

  const auto escalated = env.service->submit_work_request(id, request);
  ASSERT_EQ(escalated.status, 201) << escalated.body.dump();
  EXPECT_EQ(escalated.body["state"], "state:needs-human");
  EXPECT_TRUE(escalated.body["claim"].is_null());
  EXPECT_FALSE(escalated.body["pendingAdmission"].get<bool>());
  EXPECT_EQ(escalated.body["labelProjection"]["state"], "state:needs-human");
  EXPECT_EQ(escalated.body["labelProjection"]["status"], "applied");
  EXPECT_EQ(escalated.body["transitions"].back()["reason"], "escalation_requested");
  EXPECT_EQ(escalated.body["transitions"].back()["to"], "state:needs-human");
  ASSERT_EQ(escalated.body["escalations"].size(), 1u);
  EXPECT_EQ(escalated.body["escalations"][0]["reason"], "blocked on missing design decision");
  EXPECT_EQ(escalated.body["escalations"][0]["requesterRole"], "research");
  EXPECT_EQ(escalated.body["escalations"][0]["role"], "research");
  EXPECT_EQ(escalated.body["workRequestRecords"]["wr-esc-1"]["type"], "escalation");

  const auto blocked = env.service->admit(id, json::object());
  EXPECT_EQ(blocked.status, 409);
  EXPECT_EQ(blocked.body["error"], "already_admitted");

  const auto replay = env.service->submit_work_request(id, request);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["escalations"].size(), 1u);
}

TEST(FactoryServiceChildIssues, ChildWorkRequestCreatesAssignedNeedsPlanIssue) {
  FactoryEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto generation = std::to_string(task.value("generation", 2));
  const json children = json::array({{{"title", "Follow-up child task"},
                                      {"body", "Detailed child instructions"},
                                      {"baseBranch", "feature/child"}}});
  const auto request = child_request(id, "wr-child-1", generation, "sha256:research-1", children);

  const auto created = env.service->submit_work_request(id, request);
  ASSERT_EQ(created.status, 201) << created.body.dump();
  EXPECT_EQ(created.body["state"], "state:needs-research");
  EXPECT_FALSE(created.body["claim"].is_null());
  ASSERT_EQ(created.body["outbox"].size(), 2u);
  const auto& outbox = created.body["outbox"].back();
  EXPECT_EQ(outbox["kind"], "child");
  EXPECT_EQ(outbox["requestId"], "wr-child-1");
  EXPECT_EQ(outbox["status"], "dispatched");
  EXPECT_EQ(outbox["attempts"], 1);
  ASSERT_EQ(outbox["issues"].size(), 1u);
  EXPECT_EQ(outbox["children"][0]["title"], "Follow-up child task");
  EXPECT_EQ(created.body["transitions"].back()["reason"], "child_requested");
  EXPECT_EQ(created.body["workRequestRecords"]["wr-child-1"]["children"][0]["baseBranch"],
            "feature/child");

  ASSERT_EQ(env.gh->created_child_issues.size(), 1u);
  const auto& issue = env.gh->created_child_issues.begin()->second;
  EXPECT_EQ(issue["number"], outbox["issues"][0]);
  EXPECT_EQ(issue["repository"], "HomericIntelligence/Odysseus");
  EXPECT_EQ(issue["title"], "Follow-up child task");
  EXPECT_EQ(issue["label"], "state:needs-plan");
  EXPECT_EQ(issue["assignee"], "factory-bot");
  const auto body = issue["body"].get<std::string>();
  EXPECT_NE(body.find("<!-- agamemnon-factory-child:"), std::string::npos);
  EXPECT_NE(body.find("Parent: #27"), std::string::npos);
  EXPECT_NE(body.find("Factory task: `" + id + "`"), std::string::npos);
  EXPECT_NE(body.find("Base branch: `feature/child`"), std::string::npos);
  EXPECT_NE(body.find("Detailed child instructions"), std::string::npos);

  const auto replay = env.service->submit_work_request(id, request);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(env.gh->created_child_issues.size(), 1u);
  EXPECT_EQ(env.gh->factory_child_issue_calls, 1);

  const json other_children = json::array({{{"title", "A different child task"}}});
  const auto other = env.service->submit_work_request(
      id, child_request(id, "wr-child-2", generation, "sha256:research-1", other_children));
  ASSERT_EQ(other.status, 201) << other.body.dump();
  EXPECT_EQ(env.gh->created_child_issues.size(), 2u);
  ASSERT_EQ(other.body["outbox"].size(), 3u);
  EXPECT_EQ(other.body["outbox"][2]["status"], "dispatched");

  const auto equivalent = env.service->submit_work_request(
      id, child_request(id, "wr-child-3", generation, "sha256:research-1", children));
  EXPECT_EQ(equivalent.status, 409);
  EXPECT_EQ(equivalent.body["error"], "equivalent_request_active");
}

TEST(FactoryServiceChildIssues, SplitCreatesChildrenAtNeedsPlanAndLeavesParentClaim) {
  FactoryEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto generation = std::to_string(task.value("generation", 2));
  const json children = json::array({{{"title", "Slice one"}, {"body", "First remaining slice"}},
                                     {{"title", "Slice two"}, {"body", "Second remaining slice"}}});
  const auto request =
      child_request(id, "wr-split-1", generation, "sha256:research-1", children, "split");

  const auto created = env.service->submit_work_request(id, request);
  ASSERT_EQ(created.status, 201) << created.body.dump();
  EXPECT_EQ(created.body["state"], "state:needs-research");
  EXPECT_FALSE(created.body["claim"].is_null());
  ASSERT_EQ(created.body["outbox"].size(), 2u);
  const auto& outbox = created.body["outbox"].back();
  EXPECT_EQ(outbox["kind"], "split");
  EXPECT_EQ(outbox["status"], "dispatched");
  ASSERT_EQ(outbox["issues"].size(), 2u);
  EXPECT_EQ(created.body["transitions"].back()["reason"], "split_requested");

  ASSERT_EQ(env.gh->created_child_issues.size(), 2u);
  for (const auto& [marker, issue] : env.gh->created_child_issues) {
    EXPECT_NE(marker.find("<!-- agamemnon-factory-child:"), std::string::npos);
    EXPECT_EQ(issue["label"], "state:needs-plan");
    EXPECT_EQ(issue["assignee"], "factory-bot");
    EXPECT_NE(issue["body"].get<std::string>().find("Parent: #27"), std::string::npos);
  }
}

TEST(FactoryServiceChildIssues, ValidatesPayloadIdentityStageConfigurationAndAllowlist) {
  FactoryEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto generation = std::to_string(task.value("generation", 2));
  const json good_children = json::array({{{"title", "Valid child"}}});
  const auto base = child_request(id, "wr-child", generation, "sha256:research-1", good_children);

  auto request = base;
  request.erase("children");
  auto response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body["error"], "missing_children");

  request = base;
  request["children"] = json::array();
  response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body["error"], "invalid_child_spec");

  request = base;
  request["children"] = json::array();
  for (int i = 0; i < 21; ++i)
    request["children"].push_back({{"title", "Child " + std::to_string(i)}});
  response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body["error"], "invalid_child_spec");

  for (const auto& bad_child : json::array(
           {{{"title", ""}},
            {{"title", "bad\ntitle"}},
            {{"title", "Valid title"}, {"body", "<!-- agamemnon-factory-child:deadbeef -->"}},
            {{"title", "Valid title"}, {"baseBranch", "../escape"}},
            {{"title", "Valid title"}, {"baseBranch", "bad branch"}}})) {
    request = base;
    request["children"] = json::array({bad_child});
    response = env.service->submit_work_request(id, request);
    EXPECT_EQ(response.status, 400) << bad_child.dump();
    EXPECT_EQ(response.body["error"], "invalid_child_spec");
  }

  request = base;
  request["requestedStage"] = "state:needs-research";
  request["requestedRole"] = "research";
  response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body["error"], "invalid_child_stage");

  request = base;
  request["repository"] = "homeric/repo";
  response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 409);
  EXPECT_EQ(response.body["error"], "request_identity_mismatch");

  request = base;
  request["issue"] = 28;
  response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 409);
  EXPECT_EQ(response.body["error"], "request_identity_mismatch");

  request = base;
  request["parentTask"] = "factory-other";
  response = env.service->submit_work_request(id, request);
  EXPECT_EQ(response.status, 409);
  EXPECT_EQ(response.body["error"], "request_identity_mismatch");

  FactoryConfig no_assignee{"", {"HomericIntelligence/Odysseus"}};
  FactoryService unassigned(*env.store, env.auth, no_assignee);
  response = unassigned.submit_work_request(id, base);
  EXPECT_EQ(response.status, 503);
  EXPECT_EQ(response.body["error"], "factory_child_unavailable");

  const auto unlisted = env.service->create_task(
      {{"repository", "unlisted/repo"}, {"issue", 99}, {"labels", {"state:needs-plan"}}});
  ASSERT_EQ(unlisted.status, 201) << unlisted.body.dump();
  const auto unlisted_id = unlisted.body["id"].get<std::string>();
  const auto admitted = env.service->admit(unlisted_id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const int unlisted_generation = admitted.body.value("generation", 0);
  const auto recorded =
      env.service->record_artifact(unlisted_id, {{"artifactKind", "plan-digest"},
                                                 {"artifact", "sha256:other"},
                                                 {"generation", unlisted_generation}});
  ASSERT_EQ(recorded.status, 200) << recorded.body.dump();
  auto unlisted_request = base;
  unlisted_request["repository"] = "unlisted/repo";
  unlisted_request["issue"] = 99;
  unlisted_request["parentTask"] = unlisted_id;
  unlisted_request["attemptGeneration"] = std::to_string(unlisted_generation);
  unlisted_request["artifact"] = "sha256:other";
  unlisted_request["requesterRole"] = "plan";
  response = env.service->submit_work_request(unlisted_id, unlisted_request);
  EXPECT_EQ(response.status, 409);
  EXPECT_EQ(response.body["error"], "repository_not_allowed");
}

TEST(FactoryServiceChildIssues, FailedChildCreationStaysPendingAndRetriesIdempotently) {
  FactoryOutboxEnv env;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto generation = std::to_string(task.value("generation", 2));
  const json children = json::array({{{"title", "First slice"}}, {{"title", "Second slice"}}});
  const auto request =
      child_request(id, "wr-split-retry", generation, "sha256:research-1", children, "split");

  env.gh->fail_factory_child_issue_at_call = 2;
  const auto created = env.service->submit_work_request(id, request);
  ASSERT_EQ(created.status, 201) << created.body.dump();
  ASSERT_EQ(created.body["outbox"].size(), 2u);
  EXPECT_EQ(created.body["outbox"].back()["status"], "pending");
  EXPECT_EQ(created.body["outbox"].back()["attempts"], 1);
  EXPECT_EQ(created.body["outbox"].back()["lastError"], "child_issue_create_failed");
  ASSERT_EQ(env.gh->created_child_issues.size(), 1u);
  const int first_number = env.gh->created_child_issues.begin()->second["number"].get<int>();

  env.gh->fail_factory_child_issue_at_call = 0;
  const auto reconciled = env.service->reconcile_outbox();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["dispatched"], 1);
  EXPECT_EQ(reconciled.body["pending"], 0);
  ASSERT_EQ(env.gh->created_child_issues.size(), 2u);
  const auto current = env.service->get_task(id);
  ASSERT_EQ(current.status, 200);
  const auto& outbox = current.body["outbox"].back();
  EXPECT_EQ(outbox["status"], "dispatched");
  EXPECT_EQ(outbox["attempts"], 2);
  EXPECT_FALSE(outbox.contains("lastError"));
  ASSERT_EQ(outbox["issues"].size(), 2u);
  EXPECT_EQ(outbox["issues"][0], first_number);
  EXPECT_EQ(env.gh->factory_child_issue_calls, 4);

  env.gh->fail_factory_child_issue = true;
  const json replay_children = json::array({{{"title", "Replay child"}}});
  const auto replay_request =
      child_request(id, "wr-child-replay", generation, "sha256:research-1", replay_children);
  const auto pending = env.service->submit_work_request(id, replay_request);
  ASSERT_EQ(pending.status, 201) << pending.body.dump();
  EXPECT_EQ(pending.body["outbox"].back()["status"], "pending");
  env.gh->fail_factory_child_issue = false;
  const auto retried = env.service->submit_work_request(id, replay_request);
  ASSERT_EQ(retried.status, 200) << retried.body.dump();
  EXPECT_EQ(retried.body["outbox"].back()["status"], "dispatched");
  EXPECT_EQ(env.gh->created_child_issues.size(), 3u);
}

TEST(FactoryServiceRework, RejectsMissingIdentityFindingsScopeClaimAndArtifactDrift) {
  {
    FactoryOutboxEnv inactive_env;
    const auto id = create_id(inactive_env);
    const auto inactive = inactive_env.service->submit_work_request(
        id, rework_request(id, "wr-inactive", "implementation", "1", ""));
    EXPECT_EQ(inactive.status, 409);
    EXPECT_EQ(inactive.body["error"], "claim_inactive");
  }

  FactoryEnv env;
  const auto head = drive_to_pr_head(env);
  const auto active_id = head["id"].get<std::string>();
  const auto missing_id = rework_request(active_id, "", "implementation", "4", head["head"]);
  EXPECT_EQ(env.service->submit_work_request(active_id, missing_id).status, 400);

  auto wrong_repository = rework_request(active_id, "wr-repo", "implementation", "4", head["head"]);
  wrong_repository["repository"] = "homeric/repo";
  const auto repository_mismatch = env.service->submit_work_request(active_id, wrong_repository);
  EXPECT_EQ(repository_mismatch.status, 409);
  EXPECT_EQ(repository_mismatch.body["error"], "request_identity_mismatch");

  auto wrong_issue = rework_request(active_id, "wr-issue", "implementation", "4", head["head"]);
  wrong_issue["issue"] = 28;
  const auto issue_mismatch = env.service->submit_work_request(active_id, wrong_issue);
  EXPECT_EQ(issue_mismatch.status, 409);
  EXPECT_EQ(issue_mismatch.body["error"], "request_identity_mismatch");

  auto wrong_parent = rework_request(active_id, "wr-parent", "implementation", "4", head["head"]);
  wrong_parent["parentTask"] = "factory-other";
  const auto parent_mismatch = env.service->submit_work_request(active_id, wrong_parent);
  EXPECT_EQ(parent_mismatch.status, 409);
  EXPECT_EQ(parent_mismatch.body["error"], "request_identity_mismatch");

  auto no_findings = rework_request(active_id, "wr-nf", "implementation", "4", head["head"]);
  no_findings.erase("findingsRef");
  const auto missing_findings = env.service->submit_work_request(active_id, no_findings);
  EXPECT_EQ(missing_findings.status, 400);
  EXPECT_EQ(missing_findings.body["error"], "missing_findings");

  auto unknown_stage = rework_request(active_id, "wr-us", "implementation", "4", head["head"]);
  unknown_stage["requestedStage"] = "state:bogus";
  const auto bad_stage = env.service->submit_work_request(active_id, unknown_stage);
  EXPECT_EQ(bad_stage.status, 400);
  EXPECT_EQ(bad_stage.body["error"], "unknown_stage");

  auto missing_scope = rework_request(active_id, "wr-ms", "implementation", "4", head["head"]);
  missing_scope.erase("scope");
  const auto bad_scope = env.service->submit_work_request(active_id, missing_scope);
  EXPECT_EQ(bad_scope.status, 400);
  EXPECT_EQ(bad_scope.body["error"], "missing_scope");

  const auto drift = env.service->submit_work_request(
      active_id, rework_request(active_id, "wr-drift", "implementation", "4", "different-head"));
  EXPECT_EQ(drift.status, 409);
  EXPECT_EQ(drift.body["error"], "artifact_mismatch");

  const auto unknown_type =
      env.service->submit_work_request(active_id, {{"id", "wr-t"}, {"type", "bogus"}});
  EXPECT_EQ(unknown_type.status, 400);
  EXPECT_EQ(unknown_type.body["error"], "invalid_request_type");

  auto missing_requester = rework_request(active_id, "wr-mr", "implementation", "4", head["head"]);
  missing_requester.erase("requesterSession");
  const auto missing_requester_response =
      env.service->submit_work_request(active_id, missing_requester);
  EXPECT_EQ(missing_requester_response.status, 400);
  EXPECT_EQ(missing_requester_response.body["error"], "missing_requester_identity");

  auto wrong_requester_role =
      rework_request(active_id, "wr-rr", "implementation", "4", head["head"], "plan");
  const auto wrong_requester_role_response =
      env.service->submit_work_request(active_id, wrong_requester_role);
  EXPECT_EQ(wrong_requester_role_response.status, 409);
  EXPECT_EQ(wrong_requester_role_response.body["error"], "role_mismatch");

  auto wrong_requested_role =
      rework_request(active_id, "wr-rq", "implementation", "4", head["head"]);
  wrong_requested_role["requestedRole"] = "plan";
  const auto wrong_requested_role_response =
      env.service->submit_work_request(active_id, wrong_requested_role);
  EXPECT_EQ(wrong_requested_role_response.status, 409);
  EXPECT_EQ(wrong_requested_role_response.body["error"], "role_mismatch");

  auto missing_tracing = rework_request(active_id, "wr-mt", "implementation", "4", head["head"]);
  missing_tracing.erase("causationId");
  const auto missing_tracing_response =
      env.service->submit_work_request(active_id, missing_tracing);
  EXPECT_EQ(missing_tracing_response.status, 400);
  EXPECT_EQ(missing_tracing_response.body["error"], "missing_tracing");

  auto missing_budget = rework_request(active_id, "wr-mb", "implementation", "4", head["head"]);
  missing_budget["requestedBudget"] = 0;
  const auto missing_budget_response = env.service->submit_work_request(active_id, missing_budget);
  EXPECT_EQ(missing_budget_response.status, 400);
  EXPECT_EQ(missing_budget_response.body["error"], "invalid_requested_budget");

  auto over_budget = rework_request(active_id, "wr-ob", "implementation", "4", head["head"]);
  over_budget["requestedBudget"] = 4;
  const auto over_budget_response = env.service->submit_work_request(active_id, over_budget);
  EXPECT_EQ(over_budget_response.status, 409);
  EXPECT_EQ(over_budget_response.body["error"], "request_budget_exceeded");

  auto first = rework_request(active_id, "wr-eq-1", "implementation", "4", head["head"]);
  const auto accepted = env.service->submit_work_request(active_id, first);
  ASSERT_EQ(accepted.status, 201) << accepted.body.dump();
  ASSERT_TRUE(accepted.body.contains("workRequestRecords"));
  EXPECT_EQ(accepted.body["workRequestRecords"]["wr-eq-1"]["requestedBudget"], 1);
  auto equivalent = first;
  equivalent["id"] = "wr-eq-2";
  const auto equivalent_response = env.service->submit_work_request(active_id, equivalent);
  EXPECT_EQ(equivalent_response.status, 409);
  EXPECT_EQ(equivalent_response.body["error"], "equivalent_request_active");
}

TEST(FactoryServiceRework, FreshReviewSessionUnderClaimWorkerIsAccepted) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto claimed = env.service->claim_task(id, {{"generation", 4},
                                                    {"role", "implementation"},
                                                    {"agentId", "worker-1-implementation"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "worker-1-stage-session"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  ASSERT_FALSE(lease_id.empty());

  auto request = rework_request(id, "wr-fresh", "implementation", "4", head["head"]);
  request["requester"] = "worker-1:worker-1-review-session";
  request["requesterSession"] = "worker-1-review-session";
  request["requesterWorker"] = "worker-1";
  request["leaseId"] = lease_id;
  const auto accepted = env.service->submit_work_request(id, request);
  ASSERT_EQ(accepted.status, 201) << accepted.body.dump();
  EXPECT_EQ(accepted.body["state"], "state:implementation-no-go");
  ASSERT_EQ(accepted.body["verdicts"].size(), 3u);
  const auto& verdict = accepted.body["verdicts"][2];
  EXPECT_EQ(verdict["verdictId"], "rework-wr-fresh");
  EXPECT_EQ(verdict["stage"], "implementation");
  EXPECT_EQ(verdict["generation"], 4);
  EXPECT_EQ(verdict["attempt"], 1);
  EXPECT_EQ(verdict["role"], "implementation");
  EXPECT_EQ(verdict["artifactKind"], "pr-head");

  FactoryOutboxEnv other_env;
  const auto other_head = drive_to_pr_head(other_env);
  const auto other_id = other_head["id"].get<std::string>();
  const auto other_claim =
      other_env.service->claim_task(other_id, {{"generation", 4},
                                               {"role", "implementation"},
                                               {"agentId", "worker-1-implementation"},
                                               {"workerId", "worker-1"},
                                               {"sessionId", "worker-1-stage-session"},
                                               {"leaseSeconds", 60}});
  ASSERT_EQ(other_claim.status, 200) << other_claim.body.dump();
  const auto other_lease_id = other_claim.body["claim"].value("leaseId", "");
  ASSERT_FALSE(other_lease_id.empty());
  auto wrong_worker =
      rework_request(other_id, "wr-other", "implementation", "4", other_head["head"]);
  wrong_worker["requester"] = "worker-2:review";
  wrong_worker["requesterSession"] = "review";
  wrong_worker["requesterWorker"] = "worker-2";
  wrong_worker["leaseId"] = other_lease_id;
  const auto rejected = other_env.service->submit_work_request(other_id, wrong_worker);
  EXPECT_EQ(rejected.status, 409);
  EXPECT_EQ(rejected.body["error"], "requester_mismatch");
}

TEST(FactoryServiceRework, RejectsStaleWorkRequestLease) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto claimed = env.service->claim_task(id, {{"generation", 4},
                                                    {"role", "implementation"},
                                                    {"agentId", "worker-1-implementation"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "worker-1-stage-session"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  ASSERT_FALSE(lease_id.empty());

  const auto make_request = [&](const std::string& request_id) {
    auto request = rework_request(id, request_id, "implementation", "4", head["head"]);
    request["requester"] = "worker-1:worker-1-review-session";
    request["requesterSession"] = "worker-1-review-session";
    request["requesterWorker"] = "worker-1";
    return request;
  };
  const auto missing_lease = make_request("wr-missing-lease");
  const auto missing_response = env.service->submit_work_request(id, missing_lease);
  EXPECT_EQ(missing_response.status, 409);
  EXPECT_EQ(missing_response.body["error"], "claim_lease_mismatch");

  auto stale_lease = make_request("wr-stale-lease");
  stale_lease["leaseId"] = "lease-old";
  const auto stale_response = env.service->submit_work_request(id, stale_lease);
  EXPECT_EQ(stale_response.status, 409);
  EXPECT_EQ(stale_response.body["error"], "claim_lease_mismatch");

  auto current_lease = make_request("wr-current-lease");
  current_lease["leaseId"] = lease_id;
  const auto accepted = env.service->submit_work_request(id, current_lease);
  ASSERT_EQ(accepted.status, 201) << accepted.body.dump();
  EXPECT_EQ(accepted.body["state"], "state:implementation-no-go");
}

TEST(FactoryServiceClarificationPublication, PublishesQuestionCommentIdempotently) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto request = json{{"questionId", "Q-1"},
                            {"scopeRevision", "rev-1"},
                            {"question", "Which repository?"},
                            {"options", {"Odysseus", "Agamemnon"}}};

  const auto asked = env.service->ask_clarification(id, request);
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  ASSERT_TRUE(asked.body["pendingQuestion"]["publication"].is_object());
  EXPECT_EQ(asked.body["pendingQuestion"]["publication"]["status"], "published");
  EXPECT_EQ(asked.body["pendingQuestion"]["publication"]["attempts"], 1);
  const auto comment_id = asked.body["pendingQuestion"]["publication"].value("commentId", "");
  EXPECT_FALSE(comment_id.empty());

  const std::string key = "HomericIntelligence/Odysseus#27";
  ASSERT_EQ(env.gh->issue_comments[key].size(), 1u);
  EXPECT_EQ(env.gh->issue_comments[key][0].first, comment_id);
  const auto& body = env.gh->issue_comments[key][0].second;
  EXPECT_NE(body.find("<!-- agamemnon-factory-question:"), std::string::npos);
  EXPECT_NE(body.find("Which repository?"), std::string::npos);
  EXPECT_NE(body.find("- Odysseus"), std::string::npos);
  EXPECT_NE(body.find("- Agamemnon"), std::string::npos);
  EXPECT_NE(body.find("Question ID: `Q-1`"), std::string::npos);
  EXPECT_NE(body.find("Scope revision: `rev-1`"), std::string::npos);
  EXPECT_NE(body.find("Stage: `state:needs-research`"), std::string::npos);
  EXPECT_NE(body.find("Task: `" + id + "`"), std::string::npos);

  const auto replay = env.service->ask_clarification(id, request);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["pendingQuestion"]["publication"]["attempts"], 1);
  EXPECT_EQ(env.gh->issue_comments[key].size(), 1u);

  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  ASSERT_EQ(answered.body["questions"].size(), 1u);
  EXPECT_EQ(answered.body["questions"][0]["publication"]["status"], "published");
  EXPECT_EQ(answered.body["questions"][0]["publication"]["commentId"], comment_id);
}

TEST(FactoryServiceClarificationPublication, RetriesFailedPublicationThroughReconcile) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  env.gh->fail_factory_issue_comment = true;
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto asked = env.service->ask_clarification(
      id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Which scope?"}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  EXPECT_TRUE(asked.body["paused"].get<bool>());
  EXPECT_EQ(asked.body["labelProjection"]["status"], "applied");
  EXPECT_EQ(asked.body["pendingQuestion"]["publication"]["status"], "pending");
  EXPECT_EQ(asked.body["pendingQuestion"]["publication"]["attempts"], 1);
  EXPECT_EQ(asked.body["pendingQuestion"]["publication"]["lastError"], "publish_failed");
  const std::string key = "HomericIntelligence/Odysseus#27";
  EXPECT_TRUE(env.gh->issue_comments.find(key) == env.gh->issue_comments.end());

  env.gh->fail_factory_issue_comment = false;
  const auto reconciled = env.service->reconcile_clarifications();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["checked"], 1);
  EXPECT_EQ(reconciled.body["published"], 1);
  EXPECT_EQ(reconciled.body["pending"], 0);
  ASSERT_EQ(env.gh->issue_comments[key].size(), 1u);

  const auto persisted = env.service->get_task(id);
  ASSERT_EQ(persisted.status, 200);
  EXPECT_EQ(persisted.body["pendingQuestion"]["publication"]["status"], "published");
  EXPECT_EQ(persisted.body["pendingQuestion"]["publication"]["attempts"], 2);
  EXPECT_FALSE(persisted.body["pendingQuestion"]["publication"].value("commentId", "").empty());

  const auto repeated = env.service->reconcile_clarifications();
  ASSERT_EQ(repeated.status, 200) << repeated.body.dump();
  EXPECT_EQ(repeated.body["published"], 1);
  EXPECT_EQ(repeated.body["pending"], 0);
  EXPECT_EQ(env.gh->issue_comments[key].size(), 1u);
  const auto after_repeat = env.service->get_task(id);
  ASSERT_EQ(after_repeat.status, 200);
  EXPECT_EQ(after_repeat.body["pendingQuestion"]["publication"]["attempts"], 2);

  auto legacy = env.store->get_factory_task(id);
  legacy["pendingQuestion"].erase("publication");
  env.store->update_factory_task(id, legacy);
  const auto legacy_reconcile = env.service->reconcile_clarifications();
  ASSERT_EQ(legacy_reconcile.status, 200) << legacy_reconcile.body.dump();
  EXPECT_EQ(legacy_reconcile.body["published"], 1);
  EXPECT_EQ(legacy_reconcile.body["pending"], 0);
  EXPECT_EQ(env.gh->issue_comments[key].size(), 1u);
}

TEST(FactoryServiceClarification, PausesClaimAndResumesOnlyScopedAnswer) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();

  const auto asked = env.service->ask_clarification(id, {{"questionId", "Q-1"},
                                                         {"scopeRevision", "rev-1"},
                                                         {"question", "Which repository?"},
                                                         {"options", {"Odysseus", "Agamemnon"}}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  EXPECT_TRUE(asked.body["paused"].get<bool>());
  EXPECT_TRUE(asked.body["claim"].is_null());
  EXPECT_EQ(asked.body["state"], "state:needs-research");
  EXPECT_EQ(asked.body["pendingQuestion"]["questionId"], "Q-1");
  EXPECT_EQ(asked.body["pendingQuestion"]["savedState"], "state:needs-research");

  const auto replay = env.service->ask_clarification(id, {{"questionId", "Q-1"},
                                                          {"scopeRevision", "rev-1"},
                                                          {"question", "Which repository?"},
                                                          {"options", {"Odysseus", "Agamemnon"}}});
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["pendingQuestion"]["questionId"], "Q-1");

  const auto conflicting = env.service->ask_clarification(
      id, {{"scopeRevision", "rev-2"}, {"question", "Another question?"}});
  EXPECT_EQ(conflicting.status, 409);
  EXPECT_EQ(conflicting.body["error"], "clarification_pending");

  const auto paused_artifact = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:b"}, {"generation", 2}});
  EXPECT_EQ(paused_artifact.status, 409);
  EXPECT_EQ(paused_artifact.body["error"], "clarification_pending");

  const auto wrong_request = env.service->submit_work_request(
      id, {{"id", "wr-q-bad"}, {"type", "clarification"}, {"clarificationId", "Q-other"}});
  EXPECT_EQ(wrong_request.status, 409);
  EXPECT_EQ(wrong_request.body["error"], "clarification_not_pending");

  const auto recorded_request = env.service->submit_work_request(
      id, {{"id", "wr-q-good"}, {"type", "clarification"}, {"clarificationId", "Q-1"}});
  ASSERT_EQ(recorded_request.status, 201) << recorded_request.body.dump();
  EXPECT_EQ(recorded_request.body["state"], "state:needs-research");

  const auto wrong_question = env.service->answer_clarification(
      id, "Q-other", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  EXPECT_EQ(wrong_question.status, 404);
  EXPECT_EQ(wrong_question.body["error"], "unknown_question");

  const auto wrong_scope = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-2"}, {"responder", "operator-1"}});
  EXPECT_EQ(wrong_scope.status, 409);
  EXPECT_EQ(wrong_scope.body["error"], "scope_mismatch");

  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_FALSE(answered.body["paused"].get<bool>());
  EXPECT_TRUE(answered.body["pendingQuestion"].is_null());
  EXPECT_EQ(answered.body["state"], "state:needs-research");
  EXPECT_TRUE(answered.body["pendingAdmission"].get<bool>());
  ASSERT_EQ(answered.body["questions"].size(), 1u);
  EXPECT_EQ(answered.body["questions"][0]["outcome"], "resumed");
  EXPECT_EQ(answered.body["questions"][0]["answer"]["responder"], "operator-1");

  const auto late = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  EXPECT_EQ(late.status, 200);
  EXPECT_EQ(late.body["state"], "state:needs-research");
  EXPECT_EQ(late.body["questions"].size(), 1u);
  const auto conflicting_replay = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"changesRequirements", true}, {"responder", "operator-1"}});
  EXPECT_EQ(conflicting_replay.status, 409);
  EXPECT_EQ(conflicting_replay.body["error"], "question_not_pending");
}

TEST(FactoryServiceClarification, AnswerRequiresEligibleIssueReadbackAndStaysPaused) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(
      env.service
          ->ask_clarification(
              id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Which scope?"}})
          .status,
      201);
  const std::string key = "HomericIntelligence/Odysseus#27";
  auto readback = env.gh->factory_issue_readbacks.at(key);

  auto expect_rejected = [&](const std::vector<std::string>& reasons) {
    const auto rejected = env.service->answer_clarification(
        id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
    EXPECT_EQ(rejected.status, 409);
    EXPECT_EQ(rejected.body["error"], "clarification_issue_ineligible");
    EXPECT_EQ(rejected.body["reasons"], json(reasons));
    const auto current = env.service->get_task(id);
    ASSERT_EQ(current.status, 200);
    EXPECT_TRUE(current.body["paused"].get<bool>());
    EXPECT_EQ(current.body["pendingQuestion"]["questionId"], "Q-1");
    EXPECT_TRUE(current.body["questions"].empty());
  };

  readback.state = "closed";
  env.gh->factory_issue_readbacks[key] = readback;
  expect_rejected({"issue_not_open"});

  readback.state = "open";
  readback.assignees = {"someone-else"};
  env.gh->factory_issue_readbacks[key] = readback;
  expect_rejected({"not_assigned_to_factory"});

  readback.assignees = {"factory-bot"};
  readback.labels = {"state:needs-human"};
  env.gh->factory_issue_readbacks[key] = readback;
  expect_rejected({"state_label_mismatch"});

  readback.labels = {"state:needs-research", "attention:clarification"};
  env.gh->factory_issue_readbacks[key] = readback;
  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_FALSE(answered.body["paused"].get<bool>());

  // Replaying an answered question stays idempotent after the issue moves on.
  readback.state = "closed";
  env.gh->factory_issue_readbacks[key] = readback;
  const auto replay = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  EXPECT_EQ(replay.status, 200);
  EXPECT_EQ(replay.body["questions"].size(), 1u);
}

TEST(FactoryServiceClarification, AnswerFailsClosedWhenIssueReadbackUnavailable) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(
      env.service
          ->ask_clarification(
              id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Which scope?"}})
          .status,
      201);

  env.gh->fail_factory_issue_readback = true;
  const auto failed = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  EXPECT_EQ(failed.status, 503);
  EXPECT_EQ(failed.body["error"], "factory_issue_unavailable");
  const auto paused = env.service->get_task(id);
  ASSERT_EQ(paused.status, 200);
  EXPECT_TRUE(paused.body["paused"].get<bool>());
  EXPECT_EQ(paused.body["pendingQuestion"]["questionId"], "Q-1");

  env.gh->fail_factory_issue_readback = false;
  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_FALSE(answered.body["paused"].get<bool>());
}

TEST(FactoryServiceClarification, RequirementsChangeReroutesAndInvalidatesAllApprovals) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:plan-go");
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();

  const auto asked = env.service->ask_clarification(id, {{"questionId", "Q-req"},
                                                         {"scopeRevision", "rev-req"},
                                                         {"question", "Should the scope expand?"}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  EXPECT_EQ(asked.body["pendingQuestion"]["savedState"], "state:plan-go");

  const auto answered = env.service->answer_clarification(
      id, "Q-req",
      {{"scopeRevision", "rev-req"}, {"changesRequirements", true}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_EQ(answered.body["state"], "state:needs-research");
  EXPECT_FALSE(answered.body["paused"].get<bool>());
  EXPECT_FALSE(answered.body["approvals"]["research"].get<bool>());
  EXPECT_FALSE(answered.body["approvals"]["plan"].get<bool>());
  EXPECT_FALSE(answered.body["approvals"]["implementation"].get<bool>());
  EXPECT_TRUE(answered.body["pendingAdmission"].get<bool>());
  EXPECT_EQ(answered.body["transitions"].back()["reason"], "clarification_requirements_changed");
}

TEST(FactoryServiceClarification, RequirementsChangeSupersedesEarlierQuestionRecords) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();

  const auto first = env.service->ask_clarification(
      id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "First?"}});
  ASSERT_EQ(first.status, 201) << first.body.dump();
  const auto first_answer = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(first_answer.status, 200) << first_answer.body.dump();
  const auto readmitted = env.service->admit(id, json::object());
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();

  const auto second = env.service->ask_clarification(
      id, {{"questionId", "Q-2"}, {"scopeRevision", "rev-2"}, {"question", "Change scope?"}});
  ASSERT_EQ(second.status, 201) << second.body.dump();
  const auto changed = env.service->answer_clarification(
      id, "Q-2",
      {{"scopeRevision", "rev-2"}, {"changesRequirements", true}, {"responder", "operator-1"}});
  ASSERT_EQ(changed.status, 200) << changed.body.dump();
  ASSERT_EQ(changed.body["questions"].size(), 2u);
  EXPECT_TRUE(changed.body["questions"][0]["superseded"].get<bool>());
  EXPECT_EQ(changed.body["questions"][0]["supersededBy"], "Q-2");
  EXPECT_FALSE(changed.body["questions"][1].value("superseded", false));

  const auto late = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  EXPECT_EQ(late.status, 409);
  EXPECT_EQ(late.body["error"], "question_not_pending");

  const auto replay = env.service->answer_clarification(
      id, "Q-2",
      {{"scopeRevision", "rev-2"}, {"changesRequirements", true}, {"responder", "operator-1"}});
  EXPECT_EQ(replay.status, 200);
  EXPECT_EQ(replay.body["questions"].size(), 2u);
}

TEST(FactoryServiceClarification, RequiresActiveClaimAndWellFormedQuestion) {
  FactoryEnv env;
  const auto id = create_id(env);
  const auto inactive =
      env.service->ask_clarification(id, {{"scopeRevision", "rev-1"}, {"question", "Anything?"}});
  EXPECT_EQ(inactive.status, 409);
  EXPECT_EQ(inactive.body["error"], "claim_inactive");

  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200);
  const auto missing_revision = env.service->ask_clarification(id, {{"question", "Anything?"}});
  EXPECT_EQ(missing_revision.status, 400);
  EXPECT_EQ(missing_revision.body["error"], "missing_scope_revision");
  const auto missing_question = env.service->ask_clarification(id, {{"scopeRevision", "rev-1"}});
  EXPECT_EQ(missing_question.status, 400);
  EXPECT_EQ(missing_question.body["error"], "missing_question");
}

TEST(FactoryServiceClarification, AnswerReplayRequiresMatchingResponderAndText) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-1"},
                                         {"scopeRevision", "rev-1"},
                                         {"question", "Which repository?"}})
                .status,
            201);

  const auto wrong_changes = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"changesRequirements", "yes"}});
  EXPECT_EQ(wrong_changes.status, 400);
  EXPECT_EQ(wrong_changes.body["error"], "invalid_changes_requirements");

  for (const auto& invalid_answer :
       json::array({json(7), json(""), json("  \n\t"), json(std::string(8001, 'x')),
                    json(std::string("bad\0text", 8))})) {
    const auto response = env.service->answer_clarification(
        id, "Q-1",
        {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"answer", invalid_answer}});
    EXPECT_EQ(response.status, 400) << invalid_answer.dump();
    EXPECT_EQ(response.body["error"], "invalid_answer");
  }
  const auto still_paused = env.service->get_task(id);
  ASSERT_EQ(still_paused.status, 200);
  EXPECT_TRUE(still_paused.body["paused"].get<bool>());
  EXPECT_EQ(still_paused.body["pendingQuestion"]["questionId"], "Q-1");

  const auto answered = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"answer", "Use Odysseus"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_EQ(answered.body["questions"][0]["answer"]["text"], "Use Odysseus");
  EXPECT_EQ(answered.body["questions"][0]["answer"]["responder"], "operator-1");

  const auto replay = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"answer", "Use Odysseus"}});
  EXPECT_EQ(replay.status, 200);
  EXPECT_EQ(replay.body["questions"].size(), 1u);

  const auto changed_responder = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-2"}, {"answer", "Use Odysseus"}});
  EXPECT_EQ(changed_responder.status, 409);
  EXPECT_EQ(changed_responder.body["error"], "question_not_pending");

  const auto changed_text = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"answer", "Use Agamemnon"}});
  EXPECT_EQ(changed_text.status, 409);
  EXPECT_EQ(changed_text.body["error"], "question_not_pending");

  const auto omitted_text = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  EXPECT_EQ(omitted_text.status, 409);
  EXPECT_EQ(omitted_text.body["error"], "question_not_pending");

  const auto unchanged = env.service->get_task(id);
  ASSERT_EQ(unchanged.status, 200);
  EXPECT_EQ(unchanged.body["questions"].size(), 1u);
  EXPECT_EQ(unchanged.body["questions"][0]["answer"]["responder"], "operator-1");
  EXPECT_EQ(unchanged.body["questions"][0]["answer"]["text"], "Use Odysseus");
}

TEST(FactoryServiceClarification, AskReplayRejectsConflictingQuestionPayload) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto request = json{{"questionId", "Q-1"},
                            {"scopeRevision", "rev-1"},
                            {"question", "Which repository?"},
                            {"options", {"Odysseus", "Agamemnon"}}};
  const auto asked = env.service->ask_clarification(id, request);
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  const std::string key = "HomericIntelligence/Odysseus#27";
  ASSERT_EQ(env.gh->issue_comments[key].size(), 1u);

  const auto replay = env.service->ask_clarification(id, request);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["pendingQuestion"]["questionId"], "Q-1");
  EXPECT_EQ(env.gh->issue_comments[key].size(), 1u);

  auto wrong_id = request;
  wrong_id["questionId"] = "Q-2";
  const auto conflicted_id = env.service->ask_clarification(id, wrong_id);
  EXPECT_EQ(conflicted_id.status, 409);
  EXPECT_EQ(conflicted_id.body["error"], "clarification_conflict");

  auto wrong_question = request;
  wrong_question["question"] = "Which service?";
  const auto conflicted_question = env.service->ask_clarification(id, wrong_question);
  EXPECT_EQ(conflicted_question.status, 409);
  EXPECT_EQ(conflicted_question.body["error"], "clarification_conflict");

  auto wrong_options = request;
  wrong_options["options"] = json::array({"Agamemnon"});
  const auto conflicted_options = env.service->ask_clarification(id, wrong_options);
  EXPECT_EQ(conflicted_options.status, 409);
  EXPECT_EQ(conflicted_options.body["error"], "clarification_conflict");

  auto wrong_scope = request;
  wrong_scope["scopeRevision"] = "rev-2";
  const auto conflicted_scope = env.service->ask_clarification(id, wrong_scope);
  EXPECT_EQ(conflicted_scope.status, 409);
  EXPECT_EQ(conflicted_scope.body["error"], "clarification_pending");

  const auto current = env.service->get_task(id);
  ASSERT_EQ(current.status, 200);
  EXPECT_TRUE(current.body["paused"].get<bool>());
  EXPECT_EQ(current.body["pendingQuestion"]["questionId"], "Q-1");
  EXPECT_EQ(current.body["pendingQuestion"]["question"], "Which repository?");
  EXPECT_EQ(env.gh->issue_comments[key].size(), 1u);
}

TEST(FactoryServiceClarification, RejectsReusedQuestionIdAfterAnswer) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-1"},
                                         {"scopeRevision", "rev-1"},
                                         {"question", "Which repository?"}})
                .status,
            201);
  ASSERT_EQ(env.service
                ->answer_clarification(id, "Q-1",
                                       {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}})
                .status,
            200);
  const auto readmitted = env.service->admit(id, json::object());
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();

  const auto reused = env.service->ask_clarification(
      id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-2"}, {"question", "Again?"}});
  EXPECT_EQ(reused.status, 409);
  EXPECT_EQ(reused.body["error"], "clarification_conflict");
  const auto current = env.service->get_task(id);
  ASSERT_EQ(current.status, 200);
  EXPECT_FALSE(current.body["paused"].get<bool>());
  EXPECT_TRUE(current.body["pendingQuestion"].is_null());
}

TEST(FactoryServiceClarification, ReplaysRecordedAnswerWhileNewerQuestionPending) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-1"},
                                         {"scopeRevision", "rev-1"},
                                         {"question", "Which repository?"}})
                .status,
            201);
  ASSERT_EQ(
      env.service
          ->answer_clarification(
              id, "Q-1",
              {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"answer", "Use Odysseus"}})
          .status,
      200);
  const auto readmitted = env.service->admit(id, json::object());
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-2"},
                                         {"scopeRevision", "rev-2"},
                                         {"question", "Confirm scope?"}})
                .status,
            201);

  const auto replay = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}, {"answer", "Use Odysseus"}});
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_TRUE(replay.body["paused"].get<bool>());
  EXPECT_EQ(replay.body["pendingQuestion"]["questionId"], "Q-2");
  EXPECT_EQ(replay.body["questions"].size(), 1u);

  const auto changed_responder = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-1"}, {"responder", "operator-2"}, {"answer", "Use Odysseus"}});
  EXPECT_EQ(changed_responder.status, 409);
  EXPECT_EQ(changed_responder.body["error"], "question_not_pending");

  const auto changed_scope = env.service->answer_clarification(
      id, "Q-1",
      {{"scopeRevision", "rev-2"}, {"responder", "operator-1"}, {"answer", "Use Odysseus"}});
  EXPECT_EQ(changed_scope.status, 409);
  EXPECT_EQ(changed_scope.body["error"], "question_not_pending");

  const auto still_pending = env.service->get_task(id);
  ASSERT_EQ(still_pending.status, 200);
  EXPECT_TRUE(still_pending.body["paused"].get<bool>());
  EXPECT_EQ(still_pending.body["pendingQuestion"]["questionId"], "Q-2");
  EXPECT_EQ(still_pending.body["questions"].size(), 1u);

  const auto answered = env.service->answer_clarification(
      id, "Q-2", {{"scopeRevision", "rev-2"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_FALSE(answered.body["paused"].get<bool>());
  EXPECT_EQ(answered.body["questions"].size(), 2u);
}

TEST(FactoryServiceClarification, ValidatesQuestionOptionsAndRecordsArtifact) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  auto question_request = [&](const json& question) {
    return json{{"questionId", "Q-bad"}, {"scopeRevision", "rev-bad"}, {"question", question}};
  };
  auto with_options = [&](const json& options) {
    auto request = question_request("Which option?");
    request["options"] = options;
    return request;
  };
  auto expect_invalid = [&](const json& request, const char* error) {
    const auto response = env.service->ask_clarification(id, request);
    EXPECT_EQ(response.status, 400) << request.dump();
    EXPECT_EQ(response.body["error"], error);
  };

  expect_invalid(question_request("   \n\t"), "invalid_question");
  expect_invalid(question_request(std::string(8001, 'x')), "invalid_question");
  expect_invalid(question_request(std::string("bad\0question", 12)), "invalid_question");
  expect_invalid(question_request("Use <!-- agamemnon-factory-question:5162 -->"),
                 "invalid_question");

  expect_invalid(with_options("not-an-array"), "invalid_options");
  json too_many = json::array();
  for (int i = 0; i < 21; ++i) too_many.push_back("Option " + std::to_string(i));
  expect_invalid(with_options(too_many), "invalid_options");
  expect_invalid(with_options(json::array({7})), "invalid_options");
  expect_invalid(with_options(json::array({"   "})), "invalid_options");
  expect_invalid(with_options(json::array({std::string(1001, 'x')})), "invalid_options");
  expect_invalid(with_options(json::array({"<!-- agamemnon-factory-question:5162 -->"})),
                 "invalid_options");
  expect_invalid(with_options(json::array({{{"label", "<!-- agamemnon-factory-question:1 -->"}}})),
                 "invalid_options");
  expect_invalid(with_options(json::array({{{"label", std::string(2100, 'x')}}})),
                 "invalid_options");

  const auto idle = env.service->get_task(id);
  ASSERT_EQ(idle.status, 200);
  EXPECT_FALSE(idle.body["paused"].get<bool>());
  EXPECT_TRUE(idle.body["pendingQuestion"].is_null());

  const auto asked = env.service->ask_clarification(
      id,
      {{"questionId", "Q-valid"},
       {"scopeRevision", "rev-valid"},
       {"question", "Choose one"},
       {"options", json::array({"Odysseus", {{"label", "Agamemnon"}, {"recommended", true}}})}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  EXPECT_EQ(asked.body["pendingQuestion"]["artifact"], "sha256:research-1");
  ASSERT_EQ(asked.body["pendingQuestion"]["options"].size(), 2u);
  const std::string key = "HomericIntelligence/Odysseus#27";
  ASSERT_EQ(env.gh->issue_comments[key].size(), 1u);
  const auto& body = env.gh->issue_comments[key][0].second;
  EXPECT_NE(body.find("Artifact: `sha256:research-1`"), std::string::npos);
  EXPECT_NE(body.find("- Odysseus"), std::string::npos);
  EXPECT_NE(body.find("Agamemnon"), std::string::npos);
}

TEST(FactoryServiceClarification, AnswerRequiresResponderIdentity) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(
      env.service
          ->ask_clarification(
              id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Which scope?"}})
          .status,
      201);

  const auto missing = env.service->answer_clarification(id, "Q-1", {{"scopeRevision", "rev-1"}});
  EXPECT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "missing_responder");
  const auto wrong_type =
      env.service->answer_clarification(id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", 7}});
  EXPECT_EQ(wrong_type.status, 400);
  EXPECT_EQ(wrong_type.body["error"], "missing_responder");
  const auto invalid = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator with space"}});
  EXPECT_EQ(invalid.status, 400);
  EXPECT_EQ(invalid.body["error"], "invalid_responder");
  const auto still_paused = env.service->get_task(id);
  ASSERT_EQ(still_paused.status, 200);
  EXPECT_TRUE(still_paused.body["paused"].get<bool>());

  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_EQ(answered.body["questions"][0]["answer"]["responder"], "operator-1");
}

TEST(FactoryServiceClarification, GitHubAnswerCommentResumesAndReplaysIdempotently) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  const auto asked = env.service->ask_clarification(
      id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Which repository?"}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  const std::string issue_key = "HomericIntelligence/Odysseus#27";
  ASSERT_EQ(env.gh->issue_comments[issue_key].size(), 1u);
  EXPECT_NE(env.gh->issue_comments[issue_key][0].second.find("### Factory clarification answer"),
            std::string::npos);

  const std::string body =
      "### Factory clarification answer\n"
      "Question ID: `Q-1`\n"
      "Scope revision: `rev-1`\n"
      "Changes requirements: `false`\n\n"
      "Use Odysseus\n";
  const auto payload = issue_comment_payload(body, "operator-1", "MEMBER");
  const auto answered = env.service->handle_github_issue_comment_event(payload);
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_TRUE(answered.body["answered"].get<bool>());
  EXPECT_EQ(answered.body["taskId"], id);
  EXPECT_EQ(answered.body["questionId"], "Q-1");

  const auto current = env.service->get_task(id);
  ASSERT_EQ(current.status, 200) << current.body.dump();
  EXPECT_FALSE(current.body["paused"].get<bool>());
  EXPECT_TRUE(current.body["pendingQuestion"].is_null());
  EXPECT_TRUE(current.body["pendingAdmission"].get<bool>());
  ASSERT_EQ(current.body["questions"].size(), 1u);
  const auto& answer = current.body["questions"][0]["answer"];
  EXPECT_EQ(answer["responder"], "operator-1");
  EXPECT_EQ(answer["text"], "Use Odysseus");
  EXPECT_FALSE(answer["changesRequirements"].get<bool>());
  EXPECT_EQ(current.body["questions"][0]["outcome"], "resumed");

  const auto replay = env.service->handle_github_issue_comment_event(payload);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_TRUE(replay.body["answered"].get<bool>());
  const auto after_replay = env.service->get_task(id);
  ASSERT_EQ(after_replay.status, 200);
  EXPECT_EQ(after_replay.body["questions"].size(), 1u);
  EXPECT_EQ(after_replay.body["questions"][0]["answer"]["text"], "Use Odysseus");

  const std::string changed_body =
      "### Factory clarification answer\n"
      "Question ID: `Q-1`\n"
      "Scope revision: `rev-1`\n\n"
      "Use Agamemnon\n";
  const auto changed =
      env.service->handle_github_issue_comment_event(issue_comment_payload(changed_body));
  ASSERT_EQ(changed.status, 200) << changed.body.dump();
  EXPECT_EQ(changed.body["ignored"], "answer_rejected");
  EXPECT_EQ(changed.body["error"], "question_not_pending");
}

TEST(FactoryServiceClarification, GitHubAnswerCommentRejectsUnauthorizedAndMalformedReplies) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-1"},
                                         {"scopeRevision", "rev-1"},
                                         {"question", "Which repository?"}})
                .status,
            201);

  const std::string valid =
      "### Factory clarification answer\n"
      "Question ID: `Q-1`\n"
      "Scope revision: `rev-1`\n\n"
      "Use Odysseus\n";
  auto expect_ignored = [&](const json& payload, const char* reason) {
    const auto response = env.service->handle_github_issue_comment_event(payload);
    EXPECT_EQ(response.status, 200) << payload.dump();
    EXPECT_EQ(response.body["ignored"], reason) << payload.dump();
    const auto current = env.service->get_task(id);
    ASSERT_EQ(current.status, 200);
    EXPECT_TRUE(current.body["paused"].get<bool>());
  };

  expect_ignored(issue_comment_payload(valid, "operator-1", "NONE"), "responder_not_authorized");
  expect_ignored(issue_comment_payload(valid, "operator-1", "CONTRIBUTOR"),
                 "responder_not_authorized");
  expect_ignored(issue_comment_payload(valid, "factory-bot", "OWNER"), "responder_not_authorized");
  expect_ignored(issue_comment_payload("<!-- agamemnon-factory-question:512d -->\n\n" + valid,
                                       "operator-1", "OWNER"),
                 "factory_question_comment");
  expect_ignored(issue_comment_payload("Looks good to me", "operator-1", "MEMBER"),
                 "unsupported_event");
  expect_ignored(
      issue_comment_payload("### Factory clarification answer\nQuestion ID: Q-1\nUse Odysseus\n",
                            "operator-1", "MEMBER"),
      "malformed_answer");
  expect_ignored(
      issue_comment_payload(valid, "operator-1", "MEMBER", "created", 27, "homeric/other"),
      "repository_not_allowed");
  expect_ignored(issue_comment_payload(valid, "operator-1", "MEMBER", "created", 99),
                 "task_not_found");
  expect_ignored(issue_comment_payload(valid, "operator-1", "MEMBER", "edited"),
                 "unsupported_event");

  const std::string wrong_scope =
      "### Factory clarification answer\n"
      "Question ID: `Q-1`\n"
      "Scope revision: `rev-2`\n\n"
      "Use Odysseus\n";
  const auto scope = env.service->handle_github_issue_comment_event(
      issue_comment_payload(wrong_scope, "operator-1", "MEMBER"));
  ASSERT_EQ(scope.status, 200) << scope.body.dump();
  EXPECT_EQ(scope.body["ignored"], "answer_rejected");
  EXPECT_EQ(scope.body["error"], "scope_mismatch");
  EXPECT_TRUE(env.service->get_task(id).body["paused"].get<bool>());

  seed_issue_readback(*env.gh, 27, "state:needs-plan");
  const auto ineligible = env.service->handle_github_issue_comment_event(
      issue_comment_payload(valid, "operator-1", "MEMBER"));
  ASSERT_EQ(ineligible.status, 200) << ineligible.body.dump();
  EXPECT_EQ(ineligible.body["ignored"], "answer_rejected");
  EXPECT_EQ(ineligible.body["error"], "clarification_issue_ineligible");
  const auto still_paused = env.service->get_task(id);
  ASSERT_EQ(still_paused.status, 200);
  EXPECT_TRUE(still_paused.body["paused"].get<bool>());
  EXPECT_TRUE(still_paused.body["pendingQuestion"].is_object());

  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto applied = env.service->handle_github_issue_comment_event(
      issue_comment_payload(valid, "operator-1", "COLLABORATOR"));
  ASSERT_EQ(applied.status, 200) << applied.body.dump();
  EXPECT_TRUE(applied.body["answered"].get<bool>());
  EXPECT_FALSE(env.service->get_task(id).body["paused"].get<bool>());
}

TEST(FactoryServiceClarification, GitHubAnswerRequirementsChangeReroutesToResearch) {
  FactoryEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  seed_issue_readback(*env.gh, 27, "state:plan-go");
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-req"},
                                         {"scopeRevision", "rev-req"},
                                         {"question", "Change the requirements?"}})
                .status,
            201);

  const std::string body =
      "### Factory clarification answer\n"
      "Question ID: `Q-req`\n"
      "Scope revision: `rev-req`\n"
      "Changes requirements: `true`\n\n"
      "Requirements changed\n";
  const auto response = env.service->handle_github_issue_comment_event(
      issue_comment_payload(body, "operator-1", "OWNER"));
  ASSERT_EQ(response.status, 200) << response.body.dump();
  EXPECT_TRUE(response.body["answered"].get<bool>());
  EXPECT_EQ(response.body["state"], "state:needs-research");

  const auto current = env.service->get_task(id);
  ASSERT_EQ(current.status, 200) << current.body.dump();
  EXPECT_FALSE(current.body["paused"].get<bool>());
  EXPECT_EQ(current.body["state"], "state:needs-research");
  EXPECT_FALSE(current.body["approvals"]["research"].get<bool>());
  EXPECT_FALSE(current.body["approvals"]["plan"].get<bool>());
  EXPECT_FALSE(current.body["approvals"]["implementation"].get<bool>());
  ASSERT_EQ(current.body["questions"].size(), 1u);
  EXPECT_TRUE(current.body["questions"][0]["answer"]["changesRequirements"].get<bool>());
  EXPECT_EQ(current.body["questions"][0]["outcome"], "rerouted_to_research");
}

TEST(FactoryServicePersistence, PausedClarificationSurvivesRestartAndStoreFailureIsReported) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const auto task = admitted_with_artifact(env, "research-digest", "sha256:research-1");
  const auto id = task["id"].get<std::string>();
  ASSERT_EQ(env.service
                ->ask_clarification(id, {{"questionId", "Q-durable"},
                                         {"scopeRevision", "rev-durable"},
                                         {"question", "Persisted question?"}})
                .status,
            201);

  rehydrate(*env.gh, "agamemnon-factory-task");
  Store restarted_store(env.gh);
  FactoryService restarted(restarted_store, env.auth, factory_config());
  const auto fetched = restarted.get_task(id);
  ASSERT_EQ(fetched.status, 200) << fetched.body.dump();
  EXPECT_TRUE(fetched.body["paused"].get<bool>());
  EXPECT_EQ(fetched.body["pendingQuestion"]["questionId"], "Q-durable");
  const auto answered = restarted.answer_clarification(
      id, "Q-durable", {{"scopeRevision", "rev-durable"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  EXPECT_FALSE(answered.body["paused"].get<bool>());

  class FailingUpdateGitHub : public MockGitHubClient {
   public:
    void update_issue_body(std::string_view, std::string_view) override {
      throw std::runtime_error("github unavailable");
    }
  };
  auto failing = std::make_shared<FailingUpdateGitHub>();
  Store failing_store(failing);
  FactoryService failing_service(failing_store, env.auth);
  const auto created = failing_service.create_task(task_request("homeric/repo", 55));
  ASSERT_EQ(created.status, 201) << created.body.dump();
  const auto failed = failing_service.admit(created.body["id"], json::object());
  EXPECT_EQ(failed.status, 503);
  EXPECT_EQ(failed.body["error"], "factory_persistence_uncertain");
}

TEST(FactoryServiceFailure, CreateReportsUncertainPersistenceWhenGitHubFails) {
  class FailingCreateGitHub : public MockGitHubClient {
   public:
    std::string create_issue(std::string_view, std::string_view, std::string_view) override {
      return "";
    }
  };
  auto gh = std::make_shared<FailingCreateGitHub>();
  Store store(gh);
  AuthMiddleware auth{"factory-test-key"};
  FactoryService service(store, auth);
  const auto response = service.create_task(task_request());
  EXPECT_EQ(response.status, 503);
  EXPECT_EQ(response.body["error"], "factory_persistence_uncertain");
}

TEST(FactoryServiceLabelProjection, WritesSingleStateAndClarificationWithReadback) {
  FactoryEnv env;
  seed_issue_readback(*env.gh, 27, "state:needs-research");
  const std::string key = "HomericIntelligence/Odysseus#27";
  env.gh->issue_labels[key] = {"bug", "state:needs-research", "factory"};
  const auto id = create_id(env);
  EXPECT_EQ(env.service->get_task(id).body["labelProjection"]["status"], "pending");

  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["labelProjection"]["status"], "applied");
  EXPECT_EQ(admitted.body["labelProjection"]["state"], "state:needs-research");
  EXPECT_FALSE(admitted.body["labelProjection"]["clarification"].get<bool>());
  const auto after_admit = env.gh->issue_labels[key];
  EXPECT_EQ(std::count(after_admit.begin(), after_admit.end(), "state:needs-research"), 1);
  EXPECT_EQ(std::count(after_admit.begin(), after_admit.end(), "bug"), 1);
  EXPECT_EQ(std::count(after_admit.begin(), after_admit.end(), "factory"), 1);

  const auto recorded = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", 2}});
  ASSERT_EQ(recorded.status, 200);
  const auto asked = env.service->ask_clarification(
      id, {{"questionId", "Q-1"}, {"scopeRevision", "rev-1"}, {"question", "Which scope?"}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  EXPECT_EQ(asked.body["labelProjection"]["status"], "applied");
  const auto paused_labels = env.gh->issue_labels[key];
  EXPECT_NE(std::find(paused_labels.begin(), paused_labels.end(), "attention:clarification"),
            paused_labels.end());
  EXPECT_NE(std::find(paused_labels.begin(), paused_labels.end(), "state:needs-research"),
            paused_labels.end());

  const auto answered = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_EQ(answered.status, 200) << answered.body.dump();
  const auto resumed_labels = env.gh->issue_labels[key];
  EXPECT_EQ(std::find(resumed_labels.begin(), resumed_labels.end(), "attention:clarification"),
            resumed_labels.end());
  EXPECT_NE(std::find(resumed_labels.begin(), resumed_labels.end(), "state:needs-research"),
            resumed_labels.end());

  const auto readmitted = env.service->admit(id, json::object());
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();
  const int generation = readmitted.body.value("generation", 0);
  ASSERT_EQ(env.service
                ->record_artifact(id, {{"artifactKind", "research-digest"},
                                       {"artifact", "sha256:r"},
                                       {"generation", generation}})
                .status,
            200);
  const auto verdict = env.service->record_verdict(id, {{"kind", "research-go"},
                                                        {"artifact", "sha256:r"},
                                                        {"reviewer", "reviewer-1"},
                                                        {"author", "research-worker"}});
  ASSERT_EQ(verdict.status, 200) << verdict.body.dump();
  auto labels = env.gh->issue_labels[key];
  EXPECT_NE(std::find(labels.begin(), labels.end(), "state:research-go"), labels.end());
  EXPECT_EQ(std::count_if(labels.begin(), labels.end(),
                          [](const std::string& l) { return l.starts_with("state:"); }),
            1);

  const auto admitted_plan = env.service->admit(id, json::object());
  ASSERT_EQ(admitted_plan.status, 200) << admitted_plan.body.dump();
  labels = env.gh->issue_labels[key];
  EXPECT_NE(std::find(labels.begin(), labels.end(), "state:needs-plan"), labels.end());
  EXPECT_EQ(std::count_if(labels.begin(), labels.end(),
                          [](const std::string& l) { return l.starts_with("state:"); }),
            1);
  EXPECT_EQ(std::find(labels.begin(), labels.end(), "bug") != labels.end(), true);
}

TEST(FactoryServiceLabelProjection, FailureAndReadbackMismatchStayPendingUntilReconciled) {
  {
    FactoryEnv env;
    env.gh->fail_label_projection = true;
    const auto id = create_id(env);
    const auto admitted = env.service->admit(id, json::object());
    ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
    EXPECT_EQ(admitted.body["labelProjection"]["status"], "pending");
    EXPECT_EQ(env.service->get_task(id).body["state"], "state:needs-research");

    env.gh->fail_label_projection = false;
    const auto reconciled = env.service->reconcile_labels();
    ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
    EXPECT_EQ(reconciled.body["checked"], 1);
    EXPECT_EQ(reconciled.body["applied"], 1);
    EXPECT_EQ(reconciled.body["pending"], 0);
    EXPECT_EQ(env.service->get_task(id).body["labelProjection"]["status"], "applied");

    const auto repeated = env.service->reconcile_labels();
    ASSERT_EQ(repeated.status, 200);
    EXPECT_EQ(repeated.body["applied"], 1);
  }
  {
    FactoryEnv env;
    env.gh->label_readback_override = std::vector<std::string>{"state:somewhere-else"};
    const auto id = create_id(env);
    const auto admitted = env.service->admit(id, json::object());
    ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
    EXPECT_EQ(admitted.body["labelProjection"]["status"], "pending");
    env.gh->label_readback_override.reset();
    const auto reconciled = env.service->reconcile_labels();
    ASSERT_EQ(reconciled.status, 200);
    EXPECT_EQ(reconciled.body["applied"], 1);
    EXPECT_EQ(env.service->get_task(id).body["labelProjection"]["status"], "applied");
  }
}

TEST(FactoryServiceIntakeEvent, RequiresAllowlistedRepositoryAndFactoryAssignment) {
  FactoryEnv env;
  FactoryConfig config{"factory-bot", {"HomericIntelligence/Odysseus"}};
  FactoryService service(*env.store, env.auth, config);

  auto other_repo = issue_payload({"state:needs-research"}, {"factory-bot"});
  other_repo["repository"]["full_name"] = "homeric/other";
  const auto rejected_repo = service.handle_github_issue_event(other_repo);
  ASSERT_EQ(rejected_repo.status, 200);
  EXPECT_EQ(rejected_repo.body["ignored"], "repository_not_allowed");

  const auto unassigned =
      service.handle_github_issue_event(issue_payload({"state:needs-research"}, {"someone-else"}));
  ASSERT_EQ(unassigned.status, 200);
  EXPECT_EQ(unassigned.body["ignored"], "not_assigned_to_factory");
  EXPECT_TRUE(env.gh->created_issues.empty());

  FactoryService unconfigured(*env.store, env.auth);
  const auto no_config = unconfigured.handle_github_issue_event(
      issue_payload({"state:needs-research"}, {"factory-bot"}));
  ASSERT_EQ(no_config.status, 200);
  EXPECT_EQ(no_config.body["ignored"], "repository_not_allowed");
}

TEST(FactoryServiceIntakeReconciliation, RecoversMissedWebhooksIdempotently) {
  FactoryEnv env;
  env.gh->issue_labels["HomericIntelligence/Odysseus#41"] = {"state:needs-research", "bug"};
  FactoryIntakeIssue eligible;
  eligible.issue = 41;
  eligible.state = "open";
  eligible.labels = {"state:needs-research", "bug"};
  eligible.assignees = {"factory-bot"};
  FactoryIntakeIssue unassigned;
  unassigned.issue = 42;
  unassigned.state = "open";
  unassigned.labels = {"state:needs-research"};
  unassigned.assignees = {"someone-else"};
  FactoryIntakeIssue ineligible;
  ineligible.issue = 43;
  ineligible.state = "open";
  ineligible.labels = {"state:plan-go"};
  ineligible.assignees = {"factory-bot"};
  FactoryIntakeIssue duplicate_state;
  duplicate_state.issue = 44;
  duplicate_state.state = "open";
  duplicate_state.labels = {"state:needs-research", "state:needs-plan"};
  duplicate_state.assignees = {"factory-bot"};
  env.gh->factory_intake_issues["HomericIntelligence/Odysseus"] = {eligible, unassigned, ineligible,
                                                                   duplicate_state};

  const auto reconciled = env.service->reconcile_intake();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["repositories"], 2);
  EXPECT_EQ(reconciled.body["checked"], 4);
  EXPECT_EQ(reconciled.body["admitted"], 1);
  EXPECT_EQ(reconciled.body["ignored"], 3);

  const auto listed = env.service->list_tasks(50, 0);
  ASSERT_EQ(listed.status, 200) << listed.body.dump();
  ASSERT_EQ(listed.body["tasks"].size(), 1u);
  const auto& task = listed.body["tasks"][0];
  EXPECT_EQ(task["repository"], "HomericIntelligence/Odysseus");
  EXPECT_EQ(task["issue"], 41);
  EXPECT_EQ(task["state"], "state:needs-research");
  EXPECT_EQ(task["generation"], 2);
  EXPECT_EQ(task["claim"]["role"], "research");

  const auto replay = env.service->reconcile_intake();
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["checked"], 4);
  EXPECT_EQ(replay.body["admitted"], 0);
  EXPECT_EQ(replay.body["ignored"], 4);
  const auto after_replay = env.service->list_tasks(50, 0);
  ASSERT_EQ(after_replay.status, 200);
  EXPECT_EQ(after_replay.body["tasks"].size(), 1u);
  EXPECT_EQ(after_replay.body["tasks"][0]["generation"], 2);

  env.gh->fail_factory_issue_list = true;
  const auto unavailable = env.service->reconcile_intake();
  EXPECT_EQ(unavailable.status, 503);
  EXPECT_EQ(unavailable.body["error"], "factory_intake_unavailable");
}

TEST(FactoryServiceIntakeEvent, AdmitsEligibleWorkOnceAndRejectsInvalidLabels) {
  FactoryEnv env;
  env.gh->issue_labels["HomericIntelligence/Odysseus#27"] = {"state:needs-research"};
  FactoryConfig config{"factory-bot", {"HomericIntelligence/Odysseus"}};
  FactoryService service(*env.store, env.auth, config);

  const auto payload = issue_payload({"state:needs-research"}, {"factory-bot"});
  const auto admitted = service.handle_github_issue_event(payload);
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const auto id = admitted.body.value("taskId", "");
  ASSERT_FALSE(id.empty());
  EXPECT_TRUE(admitted.body["admitted"].get<bool>());
  EXPECT_EQ(admitted.body["labelProjection"]["status"], "applied");
  EXPECT_EQ(env.gh->created_issues.size(), 1u);
  const auto fetched = service.get_task(id);
  ASSERT_EQ(fetched.status, 200);
  EXPECT_EQ(fetched.body["state"], "state:needs-research");
  EXPECT_EQ(fetched.body["claim"]["role"], "research");
  EXPECT_EQ(fetched.body["outbox"].size(), 1u);

  const auto duplicate = service.handle_github_issue_event(payload);
  ASSERT_EQ(duplicate.status, 200) << duplicate.body.dump();
  EXPECT_EQ(duplicate.body["taskId"], id);
  EXPECT_EQ(duplicate.body["ignored"], "already_current");
  EXPECT_EQ(env.gh->created_issues.size(), 1u);
  EXPECT_EQ(service.get_task(id).body["outbox"].size(), 1u);

  auto drift = issue_payload({"state:research-go"}, {"factory-bot"}, "labeled");
  const auto drifted = service.handle_github_issue_event(drift);
  ASSERT_EQ(drifted.status, 200);
  EXPECT_EQ(drifted.body["ignored"], "label_drift");
  EXPECT_EQ(service.get_task(id).body["state"], "state:needs-research");

  auto bypass = issue_payload({"state:needs-plan"}, {"factory-bot"}, "assigned", 88);
  const auto planned = service.handle_github_issue_event(bypass);
  ASSERT_EQ(planned.status, 200) << planned.body.dump();
  const auto plan_task = service.get_task(planned.body.value("taskId", ""));
  ASSERT_EQ(plan_task.status, 200);
  EXPECT_EQ(plan_task.body["state"], "state:needs-plan");
  EXPECT_EQ(plan_task.body["claim"]["role"], "plan");

  EXPECT_EQ(service.handle_github_issue_event(issue_payload({}, {"factory-bot"})).body["error"],
            "missing_state_label");
  EXPECT_EQ(service
                .handle_github_issue_event(
                    issue_payload({"state:needs-research", "state:needs-plan"}, {"factory-bot"}))
                .body["error"],
            "duplicate_state_label");
  EXPECT_EQ(service.handle_github_issue_event(issue_payload({"state:bogus"}, {"factory-bot"}))
                .body["error"],
            "unknown_state_label");
  auto skipped = issue_payload({"state:skip"}, {"factory-bot"}, "labeled", 99);
  const auto skip_response = service.handle_github_issue_event(skipped);
  EXPECT_EQ(skip_response.status, 409);
  EXPECT_EQ(skip_response.body["error"], "ineligible_state");
  EXPECT_EQ(service
                .handle_github_issue_event(
                    issue_payload({"state:needs-research"}, {"factory-bot"}, "closed", 5))
                .body["ignored"],
            "closed");
}

TEST(FactoryWebhookNormalizer, ExtractsRepositoryIssueLabelsAndAssignees) {
  const auto payload = issue_payload({"state:needs-research", "attention:clarification"},
                                     {"factory-bot", "reviewer"}, "assigned", 42);
  const auto event = normalize_factory_issue_event(payload);
  ASSERT_TRUE(event.has_value());
  EXPECT_EQ(event->action, "assigned");
  EXPECT_EQ(event->repository, "HomericIntelligence/Odysseus");
  EXPECT_EQ(event->issue, 42);
  EXPECT_EQ(event->labels,
            (std::vector<std::string>{"state:needs-research", "attention:clarification"}));
  EXPECT_EQ(event->assignees, (std::vector<std::string>{"factory-bot", "reviewer"}));
  EXPECT_EQ(event->updated_at, "2026-12-29T00:00:00Z");

  EXPECT_FALSE(normalize_factory_issue_event({{"action", "milestoned"}}).has_value());
  EXPECT_FALSE(
      normalize_factory_issue_event({{"action", "opened"}, {"issue", json::object()}}).has_value());
}

class FactoryRoutesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    gh_ = std::make_shared<MockGitHubClient>();
    seed_issue_readback(*gh_, 27, "state:needs-research");
    store_ = std::make_unique<Store>(gh_);
    auth_ = std::make_unique<AuthMiddleware>("route-key");
    service_ = std::make_shared<FactoryService>(*store_, *auth_, factory_config(), &publisher_);
    server_ = std::make_unique<httplib::Server>();
    server_->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
      if (!auth_->validate(req)) {
        res.status = 401;
        res.set_content(R"({"error":"unauthorized"})", "application/json");
        return httplib::Server::HandlerResponse::Handled;
      }
      return httplib::Server::HandlerResponse::Unhandled;
    });
    register_factory_routes(*server_, service_);
    port_ = server_->bind_to_any_port("127.0.0.1");
    ASSERT_GT(port_, 0);
    thread_ = std::thread([this] { server_->listen_after_bind(); });
    client_ = std::make_unique<httplib::Client>("127.0.0.1", port_);
    client_->set_connection_timeout(5);
    client_->set_read_timeout(5);
    server_->wait_until_ready();
  }

  void TearDown() override {
    client_.reset();
    if (server_) server_->stop();
    if (thread_.joinable()) thread_.join();
    server_.reset();
    service_.reset();
    auth_.reset();
    store_.reset();
  }

  httplib::Headers auth_headers() const { return {{"Authorization", "Bearer route-key"}}; }

  httplib::Result Post(const std::string& path, const json& body) {
    return client_->Post(path, auth_headers(), body.dump(), "application/json");
  }

  std::shared_ptr<MockGitHubClient> gh_;
  std::unique_ptr<Store> store_;
  std::unique_ptr<AuthMiddleware> auth_;
  FakeNatsPublisher publisher_;
  std::shared_ptr<FactoryService> service_;
  std::unique_ptr<httplib::Server> server_;
  std::unique_ptr<httplib::Client> client_;
  std::thread thread_;
  int port_{0};
};

TEST_F(FactoryRoutesTest, ExercisesTaskLifecycleAndRejectsUnauthorizedAndMalformedInput) {
  const auto unauthorized =
      client_->Post("/v1/factory/tasks", task_request().dump(), "application/json");
  ASSERT_TRUE(unauthorized);
  EXPECT_EQ(unauthorized->status, 401);

  const auto malformed =
      client_->Post("/v1/factory/tasks", auth_headers(), "{", "application/json");
  ASSERT_TRUE(malformed);
  EXPECT_EQ(malformed->status, 400);
  EXPECT_EQ(json::parse(malformed->body)["error"], "invalid_json");

  const auto wrong_types =
      Post("/v1/factory/tasks",
           {{"repository", 7}, {"issue", "not-an-int"}, {"labels", json::array({7})}});
  ASSERT_TRUE(wrong_types);
  EXPECT_EQ(wrong_types->status, 400);
  EXPECT_EQ(json::parse(wrong_types->body)["error"], "invalid_repository");

  const auto created = Post("/v1/factory/tasks", task_request());
  ASSERT_TRUE(created);
  ASSERT_EQ(created->status, 201) << created->body;
  const auto id = json::parse(created->body).value("id", "");
  ASSERT_FALSE(id.empty());

  const auto listed = client_->Get("/v1/factory/tasks?limit=10", auth_headers());
  ASSERT_TRUE(listed);
  EXPECT_EQ(listed->status, 200);
  EXPECT_EQ(json::parse(listed->body)["total"], 1);

  const auto bad_page = client_->Get("/v1/factory/tasks?limit=abc", auth_headers());
  ASSERT_TRUE(bad_page);
  EXPECT_EQ(bad_page->status, 400);

  const auto fetched = client_->Get("/v1/factory/tasks/" + id, auth_headers());
  ASSERT_TRUE(fetched);
  EXPECT_EQ(fetched->status, 200);

  const auto admitted = Post("/v1/factory/tasks/" + id + "/admit", json::object());
  ASSERT_TRUE(admitted);
  ASSERT_EQ(admitted->status, 200) << admitted->body;
  EXPECT_EQ(json::parse(admitted->body)["generation"], 2);

  const auto artifact =
      Post("/v1/factory/tasks/" + id + "/artifacts",
           json{{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", 2}});
  ASSERT_TRUE(artifact);
  ASSERT_EQ(artifact->status, 200) << artifact->body;

  const auto asked =
      Post("/v1/factory/tasks/" + id + "/clarifications",
           json{{"questionId", "Q-r"}, {"scopeRevision", "rev-1"}, {"question", "Which?"}});
  ASSERT_TRUE(asked);
  ASSERT_EQ(asked->status, 201) << asked->body;

  const auto answer = Post("/v1/factory/tasks/" + id + "/clarifications/Q-r/answer",
                           json{{"scopeRevision", "rev-1"}, {"responder", "operator-1"}});
  ASSERT_TRUE(answer);
  ASSERT_EQ(answer->status, 200) << answer->body;
  EXPECT_FALSE(json::parse(answer->body)["paused"].get<bool>());
  EXPECT_TRUE(json::parse(answer->body)["pendingAdmission"].get<bool>());

  const auto missing = client_->Get("/v1/factory/tasks/nope", auth_headers());
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->status, 404);

  const auto reconciled = Post("/v1/factory/reconcile-labels", json::object());
  ASSERT_TRUE(reconciled);
  ASSERT_EQ(reconciled->status, 200) << reconciled->body;
  EXPECT_EQ(json::parse(reconciled->body)["checked"], 1);
  EXPECT_EQ(json::parse(reconciled->body)["applied"], 1);
  EXPECT_EQ(json::parse(reconciled->body)["pending"], 0);

  const auto outbox = Post("/v1/factory/reconcile-outbox", json::object());
  ASSERT_TRUE(outbox);
  ASSERT_EQ(outbox->status, 200) << outbox->body;
  EXPECT_EQ(json::parse(outbox->body)["checked"], 1);
  EXPECT_EQ(json::parse(outbox->body)["dispatched"], 0);
  EXPECT_EQ(json::parse(outbox->body)["pending"], 0);

  const auto admissions = Post("/v1/factory/reconcile-admissions", json::object());
  ASSERT_TRUE(admissions);
  ASSERT_EQ(admissions->status, 200) << admissions->body;
  EXPECT_EQ(json::parse(admissions->body)["checked"], 1);
  EXPECT_EQ(json::parse(admissions->body)["admitted"], 1);
  const auto readmitted = client_->Get("/v1/factory/tasks/" + id, auth_headers());
  ASSERT_TRUE(readmitted);
  EXPECT_EQ(json::parse(readmitted->body)["state"], "state:needs-research");
  EXPECT_EQ(json::parse(readmitted->body)["generation"], 3);
  EXPECT_EQ(json::parse(readmitted->body)["claim"]["role"], "research");

  const auto clarifications = Post("/v1/factory/reconcile-clarifications", json::object());
  ASSERT_TRUE(clarifications);
  ASSERT_EQ(clarifications->status, 200) << clarifications->body;
  EXPECT_EQ(json::parse(clarifications->body)["checked"], 0);

  const auto combined = Post("/v1/factory/reconcile", json::object());
  ASSERT_TRUE(combined);
  ASSERT_EQ(combined->status, 200) << combined->body;
  EXPECT_EQ(json::parse(combined->body)["labels"]["applied"], 1);
  EXPECT_EQ(json::parse(combined->body)["clarifications"]["checked"], 0);
  EXPECT_EQ(json::parse(combined->body)["admissions"]["checked"], 1);
  EXPECT_EQ(json::parse(combined->body)["admissions"]["admitted"], 0);
  EXPECT_EQ(json::parse(combined->body)["outbox"]["checked"], 1);
}

TEST_F(FactoryRoutesTest, ClaimsHeartbeatsAndReleasesWorkerLeaseThroughHttp) {
  const auto created = Post("/v1/factory/tasks", task_request());
  ASSERT_TRUE(created);
  ASSERT_EQ(created->status, 201) << created->body;
  const auto id = json::parse(created->body).value("id", "");
  const auto admitted = Post("/v1/factory/tasks/" + id + "/admit", json::object());
  ASSERT_TRUE(admitted);
  ASSERT_EQ(admitted->status, 200) << admitted->body;
  const int generation = json::parse(admitted->body).value("generation", 0);

  const auto claim = Post("/v1/factory/tasks/" + id + "/claim", json{{"generation", generation},
                                                                     {"role", "research"},
                                                                     {"agentId", "agent-http"},
                                                                     {"workerId", "worker-http"},
                                                                     {"sessionId", "session-http"},
                                                                     {"leaseSeconds", 120}});
  ASSERT_TRUE(claim);
  ASSERT_EQ(claim->status, 200) << claim->body;
  const auto lease_id = json::parse(claim->body)["claim"].value("leaseId", "");
  ASSERT_FALSE(lease_id.empty());

  const auto heartbeat = Post("/v1/factory/tasks/" + id + "/heartbeat",
                              json{{"generation", generation}, {"leaseId", lease_id}});
  ASSERT_TRUE(heartbeat);
  ASSERT_EQ(heartbeat->status, 200) << heartbeat->body;
  EXPECT_EQ(json::parse(heartbeat->body)["claim"]["leaseId"], lease_id);

  const auto bad_json = client_->Post("/v1/factory/tasks/" + id + "/heartbeat", auth_headers(), "{",
                                      "application/json");
  ASSERT_TRUE(bad_json);
  EXPECT_EQ(bad_json->status, 400);

  const auto release = Post("/v1/factory/tasks/" + id + "/release",
                            json{{"generation", generation}, {"leaseId", lease_id}});
  ASSERT_TRUE(release);
  ASSERT_EQ(release->status, 200) << release->body;
  EXPECT_FALSE(json::parse(release->body)["claim"].contains("leaseId"));
}

TEST_F(FactoryRoutesTest, OperatorControlsPauseResumeCancelThroughHttp) {
  const auto created = Post("/v1/factory/tasks", task_request());
  ASSERT_TRUE(created);
  ASSERT_EQ(created->status, 201) << created->body;
  const auto id = json::parse(created->body).value("id", "");
  const auto admitted = Post("/v1/factory/tasks/" + id + "/admit", json::object());
  ASSERT_TRUE(admitted);
  ASSERT_EQ(admitted->status, 200) << admitted->body;

  const auto unauthorized =
      client_->Post("/v1/factory/tasks/" + id + "/pause", "{}", "application/json");
  ASSERT_TRUE(unauthorized);
  EXPECT_EQ(unauthorized->status, 401);

  const auto malformed =
      client_->Post("/v1/factory/tasks/" + id + "/pause", auth_headers(), "{", "application/json");
  ASSERT_TRUE(malformed);
  EXPECT_EQ(malformed->status, 400);
  EXPECT_EQ(json::parse(malformed->body)["error"], "invalid_json");

  const auto paused = Post("/v1/factory/tasks/" + id + "/pause", json{{"reason", "maintenance"}});
  ASSERT_TRUE(paused);
  ASSERT_EQ(paused->status, 200) << paused->body;
  EXPECT_TRUE(json::parse(paused->body)["operatorPaused"].get<bool>());
  EXPECT_FALSE(json::parse(paused->body)["pendingAdmission"].get<bool>());

  const auto resumed = Post("/v1/factory/tasks/" + id + "/resume", json::object());
  ASSERT_TRUE(resumed);
  ASSERT_EQ(resumed->status, 200) << resumed->body;
  EXPECT_FALSE(json::parse(resumed->body)["operatorPaused"].get<bool>());
  EXPECT_TRUE(json::parse(resumed->body)["pendingAdmission"].get<bool>());

  const auto retry = Post("/v1/factory/tasks/" + id + "/retry", json::object());
  ASSERT_TRUE(retry);
  EXPECT_EQ(retry->status, 409);
  EXPECT_EQ(json::parse(retry->body)["error"], "retry_not_eligible");

  const auto canceled = Post("/v1/factory/tasks/" + id + "/cancel", json{{"reason", "stop"}});
  ASSERT_TRUE(canceled);
  ASSERT_EQ(canceled->status, 200) << canceled->body;
  EXPECT_EQ(json::parse(canceled->body)["state"], "state:skip");
  EXPECT_TRUE(json::parse(canceled->body)["canceled"].get<bool>());

  const auto missing = Post("/v1/factory/tasks/nope/cancel", json::object());
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->status, 404);
}

TEST(FactoryWebhookRoute, AppliesSignedFactoryIntakeAndRejectsInvalidSignature) {
  auto gh = std::make_shared<MockGitHubClient>();
  Store store(gh);
  FakeNatsPublisher publisher;
  RateLimiter limiter{100000, 100000};
  AuthMiddleware auth{"route-key"};
  MetricsRegistry metrics;
  Orchestrator orchestrator(store, publisher);
  FactoryConfig config{"factory-bot", {"HomericIntelligence/Odysseus"}};
  auto factory = std::make_shared<FactoryService>(store, auth, config);

  const char* previous_secret = std::getenv("GITHUB_WEBHOOK_SECRET");
  const std::optional<std::string> saved_secret =
      previous_secret ? std::optional<std::string>(previous_secret) : std::nullopt;
  ASSERT_EQ(setenv("GITHUB_WEBHOOK_SECRET", "webhook-secret", 1), 0);

  httplib::Server server;
  register_routes(server, store, publisher, limiter, auth, metrics, orchestrator, nullptr, nullptr,
                  nullptr, factory);
  const int port = server.bind_to_any_port("127.0.0.1");
  ASSERT_GT(port, 0);
  std::thread thread([&server] { server.listen_after_bind(); });
  server.wait_until_ready();
  httplib::Client client("127.0.0.1", port);
  client.set_connection_timeout(5);
  client.set_read_timeout(5);

  const std::string payload = issue_payload({"state:needs-research"}, {"factory-bot"}).dump();
  const auto unsigned_response = client.Post("/v1/github/webhook", {{"X-GitHub-Event", "issues"}},
                                             payload, "application/json");
  ASSERT_TRUE(unsigned_response);
  EXPECT_EQ(unsigned_response->status, 401);

  const auto response =
      client.Post("/v1/github/webhook",
                  {{"X-GitHub-Event", "issues"},
                   {"X-Hub-Signature-256", signed_body_hmac("webhook-secret", payload)}},
                  payload, "application/json");
  ASSERT_TRUE(response);
  ASSERT_EQ(response->status, 200) << response->body;
  const auto body = json::parse(response->body);
  EXPECT_EQ(body["factoryStatus"], 200);
  EXPECT_TRUE(body["factory"]["admitted"].get<bool>());
  EXPECT_EQ(gh->created_issues.size(), 1u);

  const auto duplicate =
      client.Post("/v1/github/webhook",
                  {{"X-GitHub-Event", "issues"},
                   {"X-Hub-Signature-256", signed_body_hmac("webhook-secret", payload)}},
                  payload, "application/json");
  ASSERT_TRUE(duplicate);
  ASSERT_EQ(duplicate->status, 200) << duplicate->body;
  EXPECT_EQ(json::parse(duplicate->body)["factory"]["ignored"], "already_current");
  EXPECT_EQ(gh->created_issues.size(), 1u);

  const std::string pr_payload = pull_request_payload("synchronize", 42, "def456abc789").dump();
  const auto pr_response =
      client.Post("/v1/github/webhook",
                  {{"X-GitHub-Event", "pull_request"},
                   {"X-Hub-Signature-256", signed_body_hmac("webhook-secret", pr_payload)}},
                  pr_payload, "application/json");
  ASSERT_TRUE(pr_response);
  ASSERT_EQ(pr_response->status, 200) << pr_response->body;
  const auto pr_body = json::parse(pr_response->body);
  EXPECT_EQ(pr_body["factoryStatus"], 200);
  EXPECT_EQ(pr_body["factory"]["matched"], 0);

  const std::string comment_payload =
      issue_comment_payload("unrelated comment", "operator-1", "MEMBER").dump();
  const auto comment_response =
      client.Post("/v1/github/webhook",
                  {{"X-GitHub-Event", "issue_comment"},
                   {"X-Hub-Signature-256", signed_body_hmac("webhook-secret", comment_payload)}},
                  comment_payload, "application/json");
  ASSERT_TRUE(comment_response);
  ASSERT_EQ(comment_response->status, 200) << comment_response->body;
  const auto comment_body = json::parse(comment_response->body);
  EXPECT_EQ(comment_body["factoryStatus"], 200);
  EXPECT_EQ(comment_body["factory"]["ignored"], "unsupported_event");

  server.stop();
  thread.join();
  if (saved_secret)
    setenv("GITHUB_WEBHOOK_SECRET", saved_secret->c_str(), 1);
  else
    unsetenv("GITHUB_WEBHOOK_SECRET");
}

TEST_F(FactoryRoutesTest, WorkRequestRouteAcceptsReworkAndReturnsTypedErrors) {
  const auto created = Post("/v1/factory/tasks", task_request());
  ASSERT_TRUE(created);
  ASSERT_EQ(created->status, 201);
  const auto id = json::parse(created->body).value("id", "");

  const auto inactive = Post("/v1/factory/tasks/" + id + "/work-requests",
                             rework_request(id, "wr-1", "implementation", "1", ""));
  ASSERT_TRUE(inactive);
  EXPECT_EQ(inactive->status, 409);
  EXPECT_EQ(json::parse(inactive->body)["error"], "claim_inactive");
}

TEST(FactoryRoutesUnconfigured, ReturnsServiceUnavailableWhenNoServiceIsWired) {
  httplib::Server server;
  register_factory_routes(server, nullptr);
  const int port = server.bind_to_any_port("127.0.0.1");
  ASSERT_GT(port, 0);
  std::thread thread([&server] { server.listen_after_bind(); });
  httplib::Client client("127.0.0.1", port);
  server.wait_until_ready();
  const auto response = client.Get("/v1/factory/tasks");
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, 503);
  EXPECT_EQ(json::parse(response->body)["error"], "factory_unavailable");
  server.stop();
  thread.join();
}

TEST(FactoryServiceVerdicts, EnforceActiveClaimGenerationLeaseOwnerAndRole) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const int generation = admitted.body.value("generation", 0);
  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "research"},
                                                    {"agentId", "agent-1"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "session-1"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  const auto artifact = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                          {"artifact", "sha256:r"},
                                                          {"generation", generation},
                                                          {"leaseId", lease_id},
                                                          {"workerId", "worker-1"}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();

  const auto base = json{{"kind", "research-go"},
                         {"artifact", "sha256:r"},
                         {"reviewer", "reviewer-1"},
                         {"author", "author-1"}};
  const auto missing_generation = env.service->record_verdict(id, base);
  EXPECT_EQ(missing_generation.status, 400);
  EXPECT_EQ(missing_generation.body["error"], "missing_generation");

  auto request = base;
  request["generation"] = generation;
  request["leaseId"] = "lease-wrong";
  request["workerId"] = "worker-1";
  const auto wrong_lease = env.service->record_verdict(id, request);
  EXPECT_EQ(wrong_lease.status, 409);
  EXPECT_EQ(wrong_lease.body["error"], "claim_lease_mismatch");

  request["leaseId"] = lease_id;
  request["workerId"] = "worker-2";
  const auto wrong_owner = env.service->record_verdict(id, request);
  EXPECT_EQ(wrong_owner.status, 409);
  EXPECT_EQ(wrong_owner.body["error"], "claim_owner_mismatch");

  request["workerId"] = "worker-1";
  request["generation"] = generation - 1;
  const auto stale = env.service->record_verdict(id, request);
  EXPECT_EQ(stale.status, 409);
  EXPECT_EQ(stale.body["error"], "stale_generation");

  request["generation"] = generation;
  request["kind"] = "plan-go";
  const auto wrong_role = env.service->record_verdict(id, request);
  EXPECT_EQ(wrong_role.status, 409);
  EXPECT_EQ(wrong_role.body["error"], "role_mismatch");

  request["kind"] = "research-go";
  const auto reviewer_mismatch = env.service->record_verdict(id, request);
  EXPECT_EQ(reviewer_mismatch.status, 409);
  EXPECT_EQ(reviewer_mismatch.body["error"], "reviewer_identity_mismatch");

  request["reviewer"] = "worker-1:review-1";
  request["author"] = "worker-1:other";
  const auto author_mismatch = env.service->record_verdict(id, request);
  EXPECT_EQ(author_mismatch.status, 409);
  EXPECT_EQ(author_mismatch.body["error"], "author_identity_mismatch");

  request["author"] = "worker-1:session-1";
  request["reviewer"] = "worker-1:session-1";
  const auto self_review = env.service->record_verdict(id, request);
  EXPECT_EQ(self_review.status, 409);
  EXPECT_EQ(self_review.body["error"], "self_review");

  request["reviewer"] = "worker-1:review-1";
  const auto accepted = env.service->record_verdict(id, request);
  ASSERT_EQ(accepted.status, 200) << accepted.body.dump();
  EXPECT_EQ(accepted.body["state"], "state:research-go");
  EXPECT_TRUE(accepted.body["claim"].is_null());
  ASSERT_EQ(accepted.body["verdicts"].size(), 1u);
  EXPECT_EQ(accepted.body["verdicts"][0]["reviewer"], "worker-1:review-1");
  EXPECT_EQ(accepted.body["verdicts"][0]["author"], "worker-1:session-1");

  const auto duplicate = env.service->record_verdict(id, request);
  EXPECT_EQ(duplicate.status, 409);
  EXPECT_EQ(duplicate.body["error"], "duplicate_verdict");
}

TEST(FactoryServiceVerdicts, NoGoVerdictsExhaustRemediationBudgetToNeedsHuman) {
  FactoryEnv env;
  const auto id = create_id(env);
  auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  int generation = admitted.body.value("generation", 0);
  const auto artifact = env.service->record_artifact(
      id,
      {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", generation}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();

  for (int round = 1; round <= 4; ++round) {
    const auto verdict = env.service->record_verdict(
        id, {{"kind", "research-no-go"},
             {"artifact", "sha256:r"},
             {"reviewer", "reviewer-1"},
             {"author", "research-worker"},
             {"findingsRef", "reviews/no-go-" + std::to_string(round)}});
    ASSERT_EQ(verdict.status, 200) << verdict.body.dump();
    EXPECT_EQ(verdict.body["remediation"]["used"]["research"], round);
    if (round < 4) {
      EXPECT_EQ(verdict.body["state"], "state:research-no-go");
      EXPECT_TRUE(verdict.body["pendingAdmission"].get<bool>());
      admitted = env.service->admit(id, json::object());
      ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
      generation = admitted.body.value("generation", 0);
    } else {
      EXPECT_EQ(verdict.body["state"], "state:needs-human");
      EXPECT_FALSE(verdict.body["pendingAdmission"].get<bool>());
      EXPECT_TRUE(verdict.body["claim"].is_null());
      EXPECT_EQ(verdict.body["transitions"].back()["reason"], "remediation_budget_exhausted");
      ASSERT_FALSE(verdict.body["escalations"].empty());
      EXPECT_EQ(verdict.body["escalations"].back()["reason"], "remediation_budget_exhausted");
      const auto blocked = env.service->admit(id, json::object());
      EXPECT_EQ(blocked.status, 409);
    }
  }
  EXPECT_EQ(env.service->get_task(id).body["state"], "state:needs-human");
}

TEST(FactoryServiceRework, ReworkRequestsConsumeStageRemediationBudget) {
  FactoryEnv env;
  const auto id = create_id(env);
  auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  int generation = admitted.body.value("generation", 0);
  const auto artifact = env.service->record_artifact(
      id,
      {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", generation}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();

  for (int round = 1; round <= 4; ++round) {
    const auto response = env.service->submit_work_request(
        id, rework_request(id, "wr-budget-" + std::to_string(round), "requirements",
                           std::to_string(generation), "sha256:r", "research"));
    ASSERT_EQ(response.status, 201) << response.body.dump();
    EXPECT_EQ(response.body["remediation"]["used"]["research"], round);
    if (round < 4) {
      EXPECT_EQ(response.body["state"], "state:research-no-go");
      EXPECT_TRUE(response.body["pendingAdmission"].get<bool>());
      admitted = env.service->admit(id, json::object());
      ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
      generation = admitted.body.value("generation", 0);
    } else {
      EXPECT_EQ(response.body["state"], "state:needs-human");
      EXPECT_FALSE(response.body["pendingAdmission"].get<bool>());
    }
  }
}

MergeGateReadback valid_merge_gate(const std::string& pr_head) {
  MergeGateReadback readback;
  readback.head_sha = pr_head;
  readback.state = "MERGED";
  readback.merge_commit_sha = "abcdef123456";
  readback.base_ref = "main";
  readback.base_sha = "111111111111";
  readback.merged = true;
  readback.required_signatures = true;
  readback.signature_valid = true;
  readback.requires_merge_queue = true;
  readback.merge_queue_used = true;
  readback.required_checks = {"lint", "unit-tests"};
  readback.checks = {{"lint", "COMPLETED", "SUCCESS"}, {"unit-tests", "COMPLETED", "SUCCESS"}};
  return readback;
}

TEST(FactoryServiceMergeReceipt, RequiresDriveGreenLeaseBoundHeadAndRecordsReceipt) {
  // Prepare a drive-green claim bound to the current PR head.
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto pr_head = head["head"].get<std::string>();
  env.gh->merge_gate_readback = valid_merge_gate(pr_head);
  seed_issue_readback(*env.gh, 27, "state:implementation-go", "HomericIntelligence/Odysseus",
                      "open");
  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", pr_head},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();
  const auto green = env.service->admit(id, json::object());
  ASSERT_EQ(green.status, 200) << green.body.dump();
  const int generation = green.body.value("generation", 0);
  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "drive-green"},
                                                    {"agentId", "agent-green"},
                                                    {"workerId", "worker-green"},
                                                    {"sessionId", "session-green"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  const auto base =
      json{{"generation", generation}, {"leaseId", lease_id},         {"workerId", "worker-green"},
           {"prNumber", 42},           {"mergedSha", "abcdef123456"}, {"prHead", pr_head}};

  // Reject malformed receipt inputs, stale heads, and high-risk changes.
  auto invalid = base;
  invalid["mergedSha"] = "not-a-sha";
  const auto invalid_sha = env.service->record_merge_receipt(id, invalid);
  EXPECT_EQ(invalid_sha.status, 400);
  EXPECT_EQ(invalid_sha.body["error"], "invalid_merged_sha");

  auto missing_pr = base;
  missing_pr["changedPaths"] = json::array({"src/app.cpp"});
  missing_pr.erase("prNumber");
  const auto missing_pr_response = env.service->record_merge_receipt(id, missing_pr);
  EXPECT_EQ(missing_pr_response.status, 400);
  EXPECT_EQ(missing_pr_response.body["error"], "invalid_pr_number");

  auto missing_paths = base;
  const auto missing_paths_response = env.service->record_merge_receipt(id, missing_paths);
  EXPECT_EQ(missing_paths_response.status, 400);
  EXPECT_EQ(missing_paths_response.body["error"], "invalid_changed_paths");

  auto bad_flag = base;
  bad_flag["changedPaths"] = json::array({"src/app.cpp"});
  bad_flag["modelEscalated"] = "yes";
  const auto bad_flag_response = env.service->record_merge_receipt(id, bad_flag);
  EXPECT_EQ(bad_flag_response.status, 400);
  EXPECT_EQ(bad_flag_response.body["error"], "invalid_model_escalated");

  auto stale = base;
  stale["changedPaths"] = json::array({"src/app.cpp"});
  stale["prHead"] = "deadbeef1234";
  const auto stale_head = env.service->record_merge_receipt(id, stale);
  EXPECT_EQ(stale_head.status, 409);
  EXPECT_EQ(stale_head.body["error"], "stale_pr_head");

  auto modeled = base;
  modeled["changedPaths"] = json::array({"src/app.cpp"});
  modeled["modelEscalated"] = true;
  const auto escalated = env.service->record_merge_receipt(id, modeled);
  EXPECT_EQ(escalated.status, 409);
  EXPECT_EQ(escalated.body["error"], "high_risk_merge_requires_human");

  auto high_risk = base;
  high_risk["changedPaths"] = json::array({"docs/adr/027-contract.md"});
  const auto denied = env.service->record_merge_receipt(id, high_risk);
  EXPECT_EQ(denied.status, 409);
  EXPECT_EQ(denied.body["error"], "high_risk_merge_requires_human");

  auto auto_request = base;
  auto_request["changedPaths"] = json::array({"src/app.cpp"});
  env.gh->fail_merge_gate_readback = true;
  const auto unavailable = env.service->record_merge_receipt(id, auto_request);
  EXPECT_EQ(unavailable.status, 503);
  EXPECT_EQ(unavailable.body["error"], "merge_gate_unavailable");
  env.gh->fail_merge_gate_readback = false;

  // Gate readback failure and unresolved threads also deny the receipt.
  auto gate_facts = valid_merge_gate(pr_head);
  gate_facts.unresolved_review_threads = 1;
  env.gh->merge_gate_readback = gate_facts;
  const auto gate_denied = env.service->record_merge_receipt(id, auto_request);
  EXPECT_EQ(gate_denied.status, 409);
  EXPECT_EQ(gate_denied.body["error"], "merge_gate_denied");
  EXPECT_NE(std::find(gate_denied.body["reasons"].begin(), gate_denied.body["reasons"].end(),
                      "unresolved_review_threads"),
            gate_denied.body["reasons"].end());
  env.gh->merge_gate_readback = valid_merge_gate(pr_head);

  // Read-back files and submodule paths can override a caller-supplied low-risk list.
  auto hidden_risk = valid_merge_gate(pr_head);
  hidden_risk.changed_paths = {"docs/adr/027-contract.md"};
  env.gh->merge_gate_readback = hidden_risk;
  const auto hidden_risk_response = env.service->record_merge_receipt(id, auto_request);
  EXPECT_EQ(hidden_risk_response.status, 409);
  EXPECT_EQ(hidden_risk_response.body["error"], "high_risk_merge_requires_human");
  auto hidden_submodule = valid_merge_gate(pr_head);
  hidden_submodule.changed_paths = {"control/Agamemnon"};
  hidden_submodule.protected_paths = {"control/Agamemnon"};
  env.gh->merge_gate_readback = hidden_submodule;
  const auto hidden_submodule_response = env.service->record_merge_receipt(id, auto_request);
  EXPECT_EQ(hidden_submodule_response.status, 409);
  EXPECT_EQ(hidden_submodule_response.body["error"], "high_risk_merge_requires_human");
  env.gh->merge_gate_readback = valid_merge_gate(pr_head);

  // Completion requires verified issue closure readback.
  const auto open_issue = env.service->record_merge_receipt(id, auto_request);
  EXPECT_EQ(open_issue.status, 409);
  EXPECT_EQ(open_issue.body["error"], "merge_issue_not_closed");
  EXPECT_FALSE(env.service->get_task(id).body.value("completed", false));
  env.gh->fail_factory_issue_readback = true;
  const auto issue_unavailable = env.service->record_merge_receipt(id, auto_request);
  EXPECT_EQ(issue_unavailable.status, 503);
  EXPECT_EQ(issue_unavailable.body["error"], "merge_issue_unavailable");
  env.gh->fail_factory_issue_readback = false;
  seed_issue_readback(*env.gh, 27, "state:implementation-go", "HomericIntelligence/Odysseus",
                      "closed");

  // Human approval permits a high-risk receipt; replay is idempotent.
  high_risk["humanApproved"] = true;
  high_risk["changedPaths"] = json::array({"docs/adr/027-contract.md", "src/app.cpp"});
  const auto recorded = env.service->record_merge_receipt(id, high_risk);
  ASSERT_EQ(recorded.status, 200) << recorded.body.dump();
  EXPECT_TRUE(recorded.body["completed"].get<bool>());
  EXPECT_EQ(recorded.body["mergeReceipt"]["mergedSha"], "abcdef123456");
  EXPECT_EQ(recorded.body["mergeReceipt"]["prHead"], pr_head);
  EXPECT_EQ(recorded.body["mergeReceipt"]["prNumber"], 42);
  EXPECT_TRUE(recorded.body["mergeReceipt"]["issueClosed"].get<bool>());
  EXPECT_EQ(recorded.body["mergeReceipt"]["gate"]["requiredChecks"],
            json::array({"lint", "unit-tests"}));
  EXPECT_TRUE(recorded.body["mergeReceipt"]["gate"]["mergeQueueUsed"].get<bool>());
  EXPECT_TRUE(recorded.body["claim"].is_null());
  EXPECT_FALSE(recorded.body["pendingAdmission"].get<bool>());
  EXPECT_EQ(recorded.body["mergePolicy"]["autonomous"], false);

  EXPECT_EQ(recorded.body["mergeReceipt"]["changedPaths"],
            json::array({"docs/adr/027-contract.md", "src/app.cpp"}));
  EXPECT_FALSE(recorded.body["mergeReceipt"]["modelEscalated"].get<bool>());
  EXPECT_TRUE(recorded.body["mergeReceipt"]["humanApproved"].get<bool>());

  const auto replay = env.service->record_merge_receipt(id, high_risk);
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["mergeReceipt"]["mergedSha"], "abcdef123456");

  auto reordered = high_risk;
  reordered["changedPaths"] =
      json::array({"src/app.cpp", "docs/adr/027-contract.md", "src/app.cpp"});
  const auto reordered_replay = env.service->record_merge_receipt(id, reordered);
  ASSERT_EQ(reordered_replay.status, 200) << reordered_replay.body.dump();
  EXPECT_EQ(env.service->get_task(id).body["mergeReceipt"]["changedPaths"],
            json::array({"docs/adr/027-contract.md", "src/app.cpp"}));

  auto conflict = high_risk;
  conflict["mergedSha"] = "123456abcdef";
  const auto conflict_response = env.service->record_merge_receipt(id, conflict);
  EXPECT_EQ(conflict_response.status, 409);
  EXPECT_EQ(conflict_response.body["error"], "merge_receipt_conflict");

  auto changed_paths = high_risk;
  changed_paths["changedPaths"] = json::array({"docs/adr/027-contract.md"});
  const auto changed_paths_response = env.service->record_merge_receipt(id, changed_paths);
  EXPECT_EQ(changed_paths_response.status, 409);
  EXPECT_EQ(changed_paths_response.body["error"], "merge_receipt_conflict");

  auto changed_generation = high_risk;
  changed_generation["generation"] = generation + 1;
  const auto changed_generation_response =
      env.service->record_merge_receipt(id, changed_generation);
  EXPECT_EQ(changed_generation_response.status, 409);
  EXPECT_EQ(changed_generation_response.body["error"], "merge_receipt_conflict");

  auto changed_pr = high_risk;
  changed_pr["prNumber"] = 43;
  const auto changed_pr_response = env.service->record_merge_receipt(id, changed_pr);
  EXPECT_EQ(changed_pr_response.status, 409);
  EXPECT_EQ(changed_pr_response.body["error"], "merge_receipt_conflict");

  auto changed_policy = high_risk;
  changed_policy["modelEscalated"] = true;
  const auto changed_policy_response = env.service->record_merge_receipt(id, changed_policy);
  EXPECT_EQ(changed_policy_response.status, 409);
  EXPECT_EQ(changed_policy_response.body["error"], "merge_receipt_conflict");

  auto changed_approval = high_risk;
  changed_approval["humanApproved"] = false;
  const auto changed_approval_response = env.service->record_merge_receipt(id, changed_approval);
  EXPECT_EQ(changed_approval_response.status, 409);
  EXPECT_EQ(changed_approval_response.body["error"], "merge_receipt_conflict");
}

TEST(FactoryServiceMergeReceipt, DeniesMergeWhenBoundBaseRefOrShaDiffersFromReadback) {
  FactoryOutboxEnv env;
  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, "abc123def456", "open", "main", "111111111111"};
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto pr_head = head["head"].get<std::string>();
  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", pr_head},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();
  const auto green = env.service->admit(id, json::object());
  ASSERT_EQ(green.status, 200) << green.body.dump();
  const int generation = green.body.value("generation", 0);
  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "drive-green"},
                                                    {"agentId", "agent-green"},
                                                    {"workerId", "worker-green"},
                                                    {"sessionId", "session-green"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  seed_issue_readback(*env.gh, 27, "state:implementation-go", "HomericIntelligence/Odysseus",
                      "closed");
  const auto receipt = json{{"generation", generation},
                            {"leaseId", lease_id},
                            {"workerId", "worker-green"},
                            {"prNumber", 42},
                            {"mergedSha", "abcdef123456"},
                            {"prHead", pr_head},
                            {"changedPaths", json::array({"src/app.cpp"})}};

  auto base_sha_changed = valid_merge_gate(pr_head);
  base_sha_changed.base_sha = "222222222222";
  env.gh->merge_gate_readback = base_sha_changed;
  const auto stale_sha = env.service->record_merge_receipt(id, receipt);
  EXPECT_EQ(stale_sha.status, 409);
  EXPECT_EQ(stale_sha.body["error"], "merge_gate_denied");
  EXPECT_NE(std::find(stale_sha.body["reasons"].begin(), stale_sha.body["reasons"].end(),
                      "pr_base_sha_mismatch"),
            stale_sha.body["reasons"].end());

  auto base_ref_changed = valid_merge_gate(pr_head);
  base_ref_changed.base_ref = "release";
  env.gh->merge_gate_readback = base_ref_changed;
  const auto retargeted = env.service->record_merge_receipt(id, receipt);
  EXPECT_EQ(retargeted.status, 409);
  EXPECT_EQ(retargeted.body["error"], "merge_gate_denied");
  EXPECT_NE(std::find(retargeted.body["reasons"].begin(), retargeted.body["reasons"].end(),
                      "pr_base_ref_mismatch"),
            retargeted.body["reasons"].end());

  env.gh->merge_gate_readback = valid_merge_gate(pr_head);
  const auto recorded = env.service->record_merge_receipt(id, receipt);
  ASSERT_EQ(recorded.status, 200) << recorded.body.dump();
  EXPECT_TRUE(recorded.body["completed"].get<bool>());
  EXPECT_EQ(recorded.body["mergeReceipt"]["prBaseRef"], "main");
  EXPECT_EQ(recorded.body["mergeReceipt"]["prBaseSha"], "111111111111");
}

TEST(FactoryServiceOperatorControls, PauseReleasesClaimBlocksMutationsAndResumeReadmits) {
  FactoryOutboxEnv env;
  const auto id = create_id(env);
  auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const int generation = admitted.body.value("generation", 0);
  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "research"},
                                                    {"agentId", "agent-1"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "session-1"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  ASSERT_FALSE(lease_id.empty());

  const auto paused = env.service->pause_task(id, {{"reason", "operator maintenance"}});
  ASSERT_EQ(paused.status, 200) << paused.body.dump();
  EXPECT_TRUE(paused.body.value("operatorPaused", false));
  EXPECT_EQ(paused.body["operatorPause"]["reason"], "operator maintenance");
  EXPECT_TRUE(paused.body["claim"].is_null());
  EXPECT_FALSE(paused.body.value("pendingAdmission", false));
  EXPECT_EQ(paused.body["transitions"].back()["reason"], "operator_paused");
  const auto replay_pause = env.service->pause_task(id, json::object());
  ASSERT_EQ(replay_pause.status, 200) << replay_pause.body.dump();
  EXPECT_TRUE(replay_pause.body.value("operatorPaused", false));

  const auto artifact_on_pause = env.service->record_artifact(
      id,
      {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", generation}});
  EXPECT_EQ(artifact_on_pause.status, 409);
  EXPECT_EQ(artifact_on_pause.body["error"], "task_paused");
  const auto heartbeat_on_pause =
      env.service->heartbeat_task(id, {{"generation", generation}, {"leaseId", lease_id}});
  EXPECT_EQ(heartbeat_on_pause.status, 409);
  EXPECT_EQ(heartbeat_on_pause.body["error"], "task_paused");
  const auto claim_on_pause = env.service->claim_task(id, {{"generation", generation},
                                                           {"role", "research"},
                                                           {"agentId", "agent-2"},
                                                           {"workerId", "worker-2"},
                                                           {"sessionId", "session-2"},
                                                           {"leaseSeconds", 60}});
  EXPECT_EQ(claim_on_pause.status, 409);
  EXPECT_EQ(claim_on_pause.body["error"], "task_paused");
  const auto reconcile_while_paused = env.service->reconcile_admissions();
  ASSERT_EQ(reconcile_while_paused.status, 200) << reconcile_while_paused.body.dump();
  EXPECT_EQ(reconcile_while_paused.body["admitted"], 0);

  const auto resumed = env.service->resume_task(id, json::object());
  ASSERT_EQ(resumed.status, 200) << resumed.body.dump();
  EXPECT_FALSE(resumed.body.value("operatorPaused", false));
  EXPECT_TRUE(resumed.body.value("pendingAdmission", false));
  EXPECT_TRUE(resumed.body["claim"].is_null());
  EXPECT_EQ(resumed.body["transitions"].back()["reason"], "operator_resumed");
  const auto replay_resume = env.service->resume_task(id, json::object());
  ASSERT_EQ(replay_resume.status, 200) << replay_resume.body.dump();
  EXPECT_TRUE(replay_resume.body.value("pendingAdmission", false));

  const auto readmitted = env.service->reconcile_admissions();
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();
  EXPECT_EQ(readmitted.body["admitted"], 1);
  const auto task = env.service->get_task(id);
  ASSERT_EQ(task.status, 200) << task.body.dump();
  EXPECT_EQ(task.body["generation"], 3);
  EXPECT_FALSE(task.body.value("operatorPaused", false));
  EXPECT_EQ(task.body["claim"]["role"], "research");

  // A pending clarification blocks operator pause; resume also cannot bypass it.
  const auto asked = env.service->ask_clarification(
      id, {{"questionId", "Q-pause"}, {"scopeRevision", "rev-1"}, {"question", "Which?"}});
  ASSERT_EQ(asked.status, 201) << asked.body.dump();
  const auto pause_clarification = env.service->pause_task(id, json::object());
  EXPECT_EQ(pause_clarification.status, 409);
  EXPECT_EQ(pause_clarification.body["error"], "clarification_pending");
}

TEST(FactoryServiceOperatorControls, RetryReopensExhaustedStageAndCancelTerminates) {
  FactoryEnv env;
  const auto id = create_id(env);
  auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  int generation = admitted.body.value("generation", 0);
  const auto artifact = env.service->record_artifact(
      id,
      {{"artifactKind", "research-digest"}, {"artifact", "sha256:r"}, {"generation", generation}});
  ASSERT_EQ(artifact.status, 200) << artifact.body.dump();
  for (int round = 1; round <= 4; ++round) {
    const auto verdict = env.service->record_verdict(
        id, {{"kind", "research-no-go"},
             {"artifact", "sha256:r"},
             {"reviewer", "reviewer-1"},
             {"author", "research-worker"},
             {"findingsRef", "reviews/no-go-" + std::to_string(round)}});
    ASSERT_EQ(verdict.status, 200) << verdict.body.dump();
    if (round < 4) {
      admitted = env.service->admit(id, json::object());
      ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
      generation = admitted.body.value("generation", 0);
    }
  }
  ASSERT_EQ(env.service->get_task(id).body["state"], "state:needs-human");

  const auto other = create_id(env, task_request("HomericIntelligence/Odysseus", 28));
  const auto not_eligible = env.service->retry_task(other, json::object());
  EXPECT_EQ(not_eligible.status, 409);
  EXPECT_EQ(not_eligible.body["error"], "retry_not_eligible");

  const auto retried = env.service->retry_task(id, json::object());
  ASSERT_EQ(retried.status, 200) << retried.body.dump();
  EXPECT_EQ(retried.body["state"], "state:research-no-go");
  EXPECT_TRUE(retried.body.value("pendingAdmission", false));
  EXPECT_EQ(retried.body["remediation"]["used"]["research"], 0);
  EXPECT_TRUE(retried.body["claim"].is_null());
  EXPECT_EQ(retried.body["transitions"].back()["reason"], "operator_retry");
  EXPECT_TRUE(retried.body["escalations"].back().contains("retriedAt"));
  const auto readmitted = env.service->admit(id, json::object());
  ASSERT_EQ(readmitted.status, 200) << readmitted.body.dump();
  EXPECT_EQ(readmitted.body["state"], "state:needs-research");
  EXPECT_EQ(readmitted.body["attempt"], 5);

  const auto cancel_id =
      create_id(env, task_request("HomericIntelligence/Odysseus", 29, {"state:needs-research"}));
  seed_issue_readback(*env.gh, 29, "state:needs-research");
  auto cancel_admitted = env.service->admit(cancel_id, json::object());
  ASSERT_EQ(cancel_admitted.status, 200) << cancel_admitted.body.dump();
  const auto cancel_question =
      env.service->ask_clarification(cancel_id, {{"questionId", "Q-cancel"},
                                                 {"scopeRevision", "rev-1"},
                                                 {"question", "Should this proceed?"}});
  ASSERT_EQ(cancel_question.status, 201) << cancel_question.body.dump();

  const auto invalid = env.service->cancel_task(cancel_id, {{"reason", "bad\nreason"}});
  EXPECT_EQ(invalid.status, 400);
  EXPECT_EQ(invalid.body["error"], "invalid_reason");
  const auto canceled = env.service->cancel_task(cancel_id, {{"reason", "no longer needed"}});
  ASSERT_EQ(canceled.status, 200) << canceled.body.dump();
  EXPECT_EQ(canceled.body["state"], "state:skip");
  EXPECT_TRUE(canceled.body.value("canceled", false));
  EXPECT_TRUE(canceled.body["claim"].is_null());
  EXPECT_FALSE(canceled.body.value("pendingAdmission", false));
  EXPECT_TRUE(canceled.body["pendingQuestion"].is_null());
  EXPECT_EQ(canceled.body["questions"].back()["outcome"], "cancelled");
  EXPECT_EQ(canceled.body["cancelReason"], "no longer needed");
  EXPECT_EQ(canceled.body["labelProjection"]["state"], "state:skip");
  const auto replay_cancel = env.service->cancel_task(cancel_id, json::object());
  ASSERT_EQ(replay_cancel.status, 200) << replay_cancel.body.dump();
  EXPECT_TRUE(replay_cancel.body.value("canceled", false));
  EXPECT_EQ(env.service->pause_task(cancel_id, json::object()).status, 409);
  EXPECT_EQ(env.service->resume_task(cancel_id, json::object()).status, 409);
  EXPECT_EQ(env.service->retry_task(cancel_id, json::object()).status, 409);
}

TEST(FactoryServiceMalformedJson, RejectsWrongFieldTypesWithoutThrowing) {
  FactoryOutboxEnv env;
  const auto bad_repository = env.service->create_task(
      {{"repository", 7}, {"issue", 27}, {"labels", json::array({"state:needs-research"})}});
  EXPECT_EQ(bad_repository.status, 400);
  EXPECT_EQ(bad_repository.body["error"], "invalid_repository");
  const auto bad_artifact =
      env.service->create_task({{"repository", "HomericIntelligence/Odysseus"},
                                {"issue", 27},
                                {"labels", json::array({"state:needs-research"})},
                                {"artifact", 5}});
  EXPECT_EQ(bad_artifact.status, 400);
  EXPECT_EQ(bad_artifact.body["error"], "invalid_artifact");

  const auto id = create_id(env);
  const auto admitted = env.service->admit(id, json::object());
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  const int generation = admitted.body.value("generation", 0);

  const auto bad_kind = env.service->record_artifact(
      id, {{"artifactKind", 7}, {"artifact", "sha256:r"}, {"generation", generation}});
  EXPECT_EQ(bad_kind.status, 400);
  EXPECT_EQ(bad_kind.body["error"], "invalid_artifact_kind");
  const auto bad_artifact_value = env.service->record_artifact(
      id, {{"artifactKind", "research-digest"}, {"artifact", 7}, {"generation", generation}});
  EXPECT_EQ(bad_artifact_value.status, 400);
  EXPECT_EQ(bad_artifact_value.body["error"], "invalid_artifact");

  const auto bad_verdict_kind = env.service->record_verdict(
      id, {{"kind", 7}, {"artifact", "sha256:r"}, {"reviewer", "r"}, {"author", "a"}});
  EXPECT_EQ(bad_verdict_kind.status, 400);
  EXPECT_EQ(bad_verdict_kind.body["error"], "invalid_verdict_kind");
  const auto bad_verdict_artifact = env.service->record_verdict(
      id, {{"kind", "research-go"}, {"artifact", 7}, {"reviewer", "r"}, {"author", "a"}});
  EXPECT_EQ(bad_verdict_artifact.status, 400);
  EXPECT_EQ(bad_verdict_artifact.body["error"], "invalid_artifact");

  const auto bad_clarification = env.service->ask_clarification(
      id, {{"questionId", 7}, {"scopeRevision", 7}, {"question", 7}});
  EXPECT_EQ(bad_clarification.status, 400);
  EXPECT_EQ(bad_clarification.body["error"], "missing_scope_revision");
  const auto bad_clarification_question =
      env.service->ask_clarification(id, {{"scopeRevision", "rev-1"}, {"question", 7}});
  EXPECT_EQ(bad_clarification_question.status, 400);
  EXPECT_EQ(bad_clarification_question.body["error"], "invalid_question");
  const auto bad_clarification_id = env.service->ask_clarification(
      id, {{"scopeRevision", "rev-1"}, {"question", "Which?"}, {"questionId", 7}});
  EXPECT_EQ(bad_clarification_id.status, 400);
  EXPECT_EQ(bad_clarification_id.body["error"], "invalid_question_id");

  const auto bad_answer = env.service->answer_clarification(
      id, "Q-1", {{"scopeRevision", 7}, {"responder", "operator-1"}});
  EXPECT_EQ(bad_answer.status, 400);
  EXPECT_EQ(bad_answer.body["error"], "missing_scope_revision");

  const auto bad_role = env.service->claim_task(id, {{"generation", generation},
                                                     {"role", 7},
                                                     {"agentId", "a"},
                                                     {"workerId", "w"},
                                                     {"sessionId", "s"}});
  EXPECT_EQ(bad_role.status, 400);
  EXPECT_EQ(bad_role.body["error"], "missing_role");
  const auto bad_identity = env.service->claim_task(id, {{"generation", generation},
                                                         {"role", "research"},
                                                         {"agentId", "a"},
                                                         {"workerId", 7},
                                                         {"sessionId", "s"}});
  EXPECT_EQ(bad_identity.status, 400);
  EXPECT_EQ(bad_identity.body["error"], "missing_claim_identity");
  const auto bad_heartbeat =
      env.service->heartbeat_task(id, {{"generation", generation}, {"leaseId", 7}});
  EXPECT_EQ(bad_heartbeat.status, 400);
  EXPECT_EQ(bad_heartbeat.body["error"], "missing_lease_id");
  const auto bad_release =
      env.service->release_task(id, {{"generation", generation}, {"leaseId", 7}});
  EXPECT_EQ(bad_release.status, 400);
  EXPECT_EQ(bad_release.body["error"], "missing_lease_id");

  const auto claimed = env.service->claim_task(id, {{"generation", generation},
                                                    {"role", "research"},
                                                    {"agentId", "agent-1"},
                                                    {"workerId", "worker-1"},
                                                    {"sessionId", "session-1"},
                                                    {"leaseSeconds", 60}});
  ASSERT_EQ(claimed.status, 200) << claimed.body.dump();
  const auto lease_id = claimed.body["claim"].value("leaseId", "");
  const auto bad_lease_type = env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                                                {"artifact", "sha256:r"},
                                                                {"generation", generation},
                                                                {"leaseId", 7}});
  EXPECT_EQ(bad_lease_type.status, 409);
  EXPECT_EQ(bad_lease_type.body["error"], "claim_lease_mismatch");
  const auto bad_worker_type =
      env.service->record_artifact(id, {{"artifactKind", "research-digest"},
                                        {"artifact", "sha256:r"},
                                        {"generation", generation},
                                        {"leaseId", lease_id},
                                        {"workerId", 7}});
  EXPECT_EQ(bad_worker_type.status, 409);
  EXPECT_EQ(bad_worker_type.body["error"], "claim_owner_mismatch");

  const auto bad_request_id = env.service->submit_work_request(id, {{"id", 7}, {"type", "rework"}});
  EXPECT_EQ(bad_request_id.status, 400);
  EXPECT_EQ(bad_request_id.body["error"], "missing_request_identity");
  const auto bad_request_type = env.service->submit_work_request(id, {{"id", "wr-1"}, {"type", 7}});
  EXPECT_EQ(bad_request_type.status, 400);
  EXPECT_EQ(bad_request_type.body["error"], "invalid_request_type");
  const auto bad_request_fields =
      env.service->submit_work_request(id, {{"id", "wr-2"}, {"type", "rework"}, {"repository", 7}});
  EXPECT_EQ(bad_request_fields.status, 400);
  EXPECT_EQ(bad_request_fields.body["error"], "invalid_request");
  const auto bad_request_issue =
      env.service->submit_work_request(id, {{"id", "wr-3"}, {"type", "rework"}, {"issue", "27"}});
  EXPECT_EQ(bad_request_issue.status, 400);
  EXPECT_EQ(bad_request_issue.body["error"], "invalid_request");

  const auto bad_merge = env.service->record_merge_receipt(
      id, {{"mergedSha", 7}, {"prHead", 7}, {"generation", generation}, {"prNumber", 42}});
  EXPECT_EQ(bad_merge.status, 400);
  EXPECT_EQ(bad_merge.body["error"], "invalid_merged_sha");
}

TEST(FactoryServicePullRequestHead, BindsPrNumberAndInvalidatesApprovalOnExternalHeadChange) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto original = head["head"].get<std::string>();
  const auto stored = env.service->get_task(id);
  ASSERT_EQ(stored.status, 200);
  EXPECT_EQ(stored.body["prNumber"], 42);

  const auto missing = env.service->record_artifact(
      id, {{"artifactKind", "pr-head"}, {"artifact", original}, {"generation", 4}});
  EXPECT_EQ(missing.status, 400);
  EXPECT_EQ(missing.body["error"], "invalid_pr_number");

  const auto mismatched = env.service->record_artifact(
      id,
      {{"artifactKind", "pr-head"}, {"artifact", original}, {"generation", 4}, {"prNumber", 99}});
  EXPECT_EQ(mismatched.status, 409);
  EXPECT_EQ(mismatched.body["error"], "pr_number_mismatch");

  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", original},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();
  ASSERT_EQ(implementation_go.body["state"], "state:implementation-go");
  ASSERT_TRUE(implementation_go.body["approvals"]["implementation"].get<bool>());

  const auto invalidated = env.service->handle_github_pull_request_event(
      pull_request_payload("synchronize", 42, "def456abc789"));
  ASSERT_EQ(invalidated.status, 200) << invalidated.body.dump();
  EXPECT_EQ(invalidated.body["matched"], 1);
  EXPECT_EQ(invalidated.body["invalidated"], 1);
  EXPECT_EQ(invalidated.body["ignored"], 0);

  auto task = env.service->get_task(id).body;
  EXPECT_EQ(task["state"], "state:plan-go");
  EXPECT_FALSE(task["approvals"]["implementation"].get<bool>());
  EXPECT_EQ(task["artifact"], "def456abc789");
  EXPECT_EQ(task["artifacts"]["headSha"], "def456abc789");
  EXPECT_EQ(task["prNumber"], 42);
  EXPECT_TRUE(task["claim"].is_null());
  EXPECT_TRUE(task["pendingAdmission"].get<bool>());
  EXPECT_EQ(task["transitions"].back()["reason"], "pr_head_changed");
  EXPECT_EQ(task["labelProjection"]["state"], "state:plan-go");

  const auto replay = env.service->handle_github_pull_request_event(
      pull_request_payload("synchronize", 42, "def456abc789"));
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["invalidated"], 0);
  EXPECT_EQ(replay.body["ignored"], 1);

  const auto admitted = env.service->reconcile_admissions();
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["admitted"], 1);
  task = env.service->get_task(id).body;
  EXPECT_EQ(task["claim"]["role"], "implementation");
  EXPECT_GT(task["generation"].get<int>(), 4);

  const auto stale = env.service->record_verdict(id, {{"kind", "implementation-go"},
                                                      {"artifact", original},
                                                      {"reviewer", "reviewer-3"},
                                                      {"author", "implementation-worker"}});
  EXPECT_EQ(stale.status, 409);
  EXPECT_EQ(stale.body["error"], "stale_artifact");
}

TEST(FactoryServicePullRequestHead, ReconcilesExternalHeadChangesAndFailsClosed) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", head["head"].get<std::string>()},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();

  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, "fedcba987654", "open", "main", "111111111111"};
  const auto reconciled = env.service->reconcile_pull_requests();
  ASSERT_EQ(reconciled.status, 200) << reconciled.body.dump();
  EXPECT_EQ(reconciled.body["checked"], 1);
  EXPECT_EQ(reconciled.body["invalidated"], 1);
  EXPECT_EQ(reconciled.body["current"], 0);
  auto task = env.service->get_task(id).body;
  EXPECT_EQ(task["artifact"], "fedcba987654");
  EXPECT_FALSE(task["approvals"]["implementation"].get<bool>());
  EXPECT_EQ(task["state"], "state:plan-go");

  const auto current = env.service->reconcile_pull_requests();
  ASSERT_EQ(current.status, 200) << current.body.dump();
  EXPECT_EQ(current.body["checked"], 1);
  EXPECT_EQ(current.body["invalidated"], 0);
  EXPECT_EQ(current.body["current"], 1);

  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, "fedcba987654", "open", "main", ""};
  const auto malformed_base = env.service->reconcile_pull_requests();
  EXPECT_EQ(malformed_base.status, 503);
  EXPECT_EQ(malformed_base.body["error"], "factory_pull_request_unavailable");
  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, "fedcba987654", "open", "main", "111111111111"};

  env.gh->fail_factory_pull_request_read = true;
  const auto failed = env.service->reconcile_pull_requests();
  EXPECT_EQ(failed.status, 503);
  EXPECT_EQ(failed.body["error"], "factory_pull_request_unavailable");
}

TEST(FactoryServicePullRequestHead, BindsBaseAtArtifactRecordAndInvalidatesOnBaseShaChange) {
  FactoryOutboxEnv env;
  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, "abc123def456", "open", "main", "111111111111"};
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto original = head["head"].get<std::string>();
  auto task = env.service->get_task(id).body;
  EXPECT_EQ(task["prBaseRef"], "main");
  EXPECT_EQ(task["prBaseSha"], "111111111111");

  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", original},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();

  const auto base_sha_advance = env.service->handle_github_pull_request_event(
      pull_request_payload("edited", 42, original, "main", "222222222222"));
  ASSERT_EQ(base_sha_advance.status, 200) << base_sha_advance.body.dump();
  EXPECT_EQ(base_sha_advance.body["invalidated"], 1);
  task = env.service->get_task(id).body;
  EXPECT_EQ(task["state"], "state:plan-go");
  EXPECT_FALSE(task["approvals"]["implementation"].get<bool>());
  EXPECT_EQ(task["artifact"], original);
  EXPECT_EQ(task["artifacts"]["headSha"], original);
  EXPECT_EQ(task["prBaseRef"], "main");
  EXPECT_EQ(task["prBaseSha"], "222222222222");
  EXPECT_TRUE(task["claim"].is_null());
  EXPECT_TRUE(task["pendingAdmission"].get<bool>());
  EXPECT_EQ(task["transitions"].back()["reason"], "pr_base_changed");
  EXPECT_EQ(task["transitions"].back()["baseSha"], "222222222222");
  EXPECT_EQ(task["labelProjection"]["state"], "state:plan-go");

  const auto replay = env.service->handle_github_pull_request_event(
      pull_request_payload("edited", 42, original, "main", "222222222222"));
  ASSERT_EQ(replay.status, 200) << replay.body.dump();
  EXPECT_EQ(replay.body["invalidated"], 0);
  EXPECT_EQ(replay.body["ignored"], 1);
}

TEST(FactoryServicePullRequestHead, BindsBaseOnFirstObservationThenInvalidatesOnRetarget) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto original = head["head"].get<std::string>();
  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", original},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();

  const auto bind = env.service->handle_github_pull_request_event(
      pull_request_payload("edited", 42, original, "main", "111111111111"));
  ASSERT_EQ(bind.status, 200) << bind.body.dump();
  EXPECT_EQ(bind.body["invalidated"], 0);
  EXPECT_EQ(bind.body["ignored"], 1);
  auto task = env.service->get_task(id).body;
  EXPECT_EQ(task["prBaseRef"], "main");
  EXPECT_EQ(task["prBaseSha"], "111111111111");
  EXPECT_TRUE(task["approvals"]["implementation"].get<bool>());

  const auto retargeted = env.service->handle_github_pull_request_event(
      pull_request_payload("edited", 42, original, "release", "111111111111"));
  ASSERT_EQ(retargeted.status, 200) << retargeted.body.dump();
  EXPECT_EQ(retargeted.body["invalidated"], 1);
  task = env.service->get_task(id).body;
  EXPECT_EQ(task["state"], "state:plan-go");
  EXPECT_FALSE(task["approvals"]["implementation"].get<bool>());
  EXPECT_EQ(task["prBaseRef"], "release");
  EXPECT_EQ(task["prBaseSha"], "111111111111");
  EXPECT_EQ(task["transitions"].back()["reason"], "pr_base_changed");
  EXPECT_EQ(task["transitions"].back()["baseRef"], "release");
}

TEST(FactoryServicePullRequestHead, ReconcileDetectsBaseAdvanceWithoutHeadChange) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto original = head["head"].get<std::string>();
  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", original},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();

  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, original, "open", "main", "111111111111"};
  const auto bind = env.service->reconcile_pull_requests();
  ASSERT_EQ(bind.status, 200) << bind.body.dump();
  EXPECT_EQ(bind.body["checked"], 1);
  EXPECT_EQ(bind.body["invalidated"], 0);
  EXPECT_EQ(bind.body["current"], 1);
  EXPECT_TRUE(env.service->get_task(id).body["approvals"]["implementation"].get<bool>());

  env.gh->factory_pull_request_heads["HomericIntelligence/Odysseus#42"] =
      FactoryPullRequestHead{42, original, "open", "main", "222222222222"};
  const auto invalidated = env.service->reconcile_pull_requests();
  ASSERT_EQ(invalidated.status, 200) << invalidated.body.dump();
  EXPECT_EQ(invalidated.body["invalidated"], 1);
  EXPECT_EQ(invalidated.body["current"], 0);
  auto task = env.service->get_task(id).body;
  EXPECT_EQ(task["state"], "state:plan-go");
  EXPECT_FALSE(task["approvals"]["implementation"].get<bool>());
  EXPECT_EQ(task["artifacts"]["headSha"], original);
  EXPECT_EQ(task["prBaseSha"], "222222222222");
  EXPECT_EQ(task["transitions"].back()["reason"], "pr_base_changed");
}

TEST(FactoryServicePullRequestHead, InvalidatesPausedTaskAndDefersAdmissionUntilResume) {
  FactoryOutboxEnv env;
  const auto head = drive_to_pr_head(env);
  const auto id = head["id"].get<std::string>();
  const auto implementation_go =
      env.service->record_verdict(id, {{"kind", "implementation-go"},
                                       {"artifact", head["head"].get<std::string>()},
                                       {"reviewer", "reviewer-3"},
                                       {"author", "implementation-worker"}});
  ASSERT_EQ(implementation_go.status, 200) << implementation_go.body.dump();
  const auto paused = env.service->pause_task(id, {{"reason", "operator maintenance"}});
  ASSERT_EQ(paused.status, 200) << paused.body.dump();

  const auto invalidated = env.service->handle_github_pull_request_event(
      pull_request_payload("synchronize", 42, "def456abc789"));
  ASSERT_EQ(invalidated.status, 200) << invalidated.body.dump();
  EXPECT_EQ(invalidated.body["invalidated"], 1);
  auto task = env.service->get_task(id).body;
  EXPECT_EQ(task["state"], "state:plan-go");
  EXPECT_TRUE(task.value("operatorPaused", false));
  EXPECT_FALSE(task.value("pendingAdmission", false));
  EXPECT_FALSE(task["approvals"]["implementation"].get<bool>());
  EXPECT_EQ(task["labelProjection"]["state"], "state:plan-go");

  const auto resumed = env.service->resume_task(id, json::object());
  ASSERT_EQ(resumed.status, 200) << resumed.body.dump();
  EXPECT_TRUE(resumed.body.value("pendingAdmission", false));
  EXPECT_EQ(resumed.body["state"], "state:plan-go");
  const auto admitted = env.service->reconcile_admissions();
  ASSERT_EQ(admitted.status, 200) << admitted.body.dump();
  EXPECT_EQ(admitted.body["admitted"], 1);
  task = env.service->get_task(id).body;
  EXPECT_EQ(task["claim"]["role"], "implementation");
}

}  // namespace agamemnon::test
