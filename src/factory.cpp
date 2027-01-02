#include "agamemnon/factory.hpp"

#include "agamemnon/auth.hpp"
#include "agamemnon/factory_pipeline.hpp"
#include "agamemnon/github_webhook.hpp"
#include "agamemnon/hmas_types.hpp"
#include "agamemnon/nats_publisher.hpp"
#include "agamemnon/store.hpp"
#include "agamemnon/version.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "httplib.h"
#include "nlohmann/json.hpp"

namespace agamemnon {
namespace {

using json = nlohmann::json;

constexpr std::string_view kFactorySchema = "hi/agamemnon/factory-task/v1";

FactoryResponse failure(int status, std::string code) {
  return {status, {{"error", std::move(code)}}};
}

std::string role_name(FactoryRole role) {
  switch (role) {
    case FactoryRole::Research:
      return "research";
    case FactoryRole::Plan:
      return "plan";
    case FactoryRole::Implementation:
      return "implementation";
    case FactoryRole::DriveGreen:
      return "drive-green";
  }
  return "unknown";
}

std::optional<VerdictKind> parse_verdict_kind(const std::string& value) {
  if (value == "research-go") return VerdictKind::ResearchGo;
  if (value == "research-no-go") return VerdictKind::ResearchNoGo;
  if (value == "plan-go") return VerdictKind::PlanGo;
  if (value == "plan-no-go") return VerdictKind::PlanNoGo;
  if (value == "implementation-go") return VerdictKind::ImplementationGo;
  if (value == "implementation-no-go") return VerdictKind::ImplementationNoGo;
  return std::nullopt;
}

std::string verdict_kind_name(VerdictKind kind) {
  switch (kind) {
    case VerdictKind::ResearchGo:
      return "research-go";
    case VerdictKind::ResearchNoGo:
      return "research-no-go";
    case VerdictKind::PlanGo:
      return "plan-go";
    case VerdictKind::PlanNoGo:
      return "plan-no-go";
    case VerdictKind::ImplementationGo:
      return "implementation-go";
    case VerdictKind::ImplementationNoGo:
      return "implementation-no-go";
  }
  return "unknown";
}

std::optional<ArtifactKind> parse_artifact_kind(const std::string& value) {
  if (value == "research-digest") return ArtifactKind::ResearchDigest;
  if (value == "plan-digest") return ArtifactKind::PlanDigest;
  if (value == "pr-head") return ArtifactKind::PullRequestHead;
  return std::nullopt;
}

std::string artifact_kind_name(ArtifactKind kind) {
  switch (kind) {
    case ArtifactKind::ResearchDigest:
      return "research-digest";
    case ArtifactKind::PlanDigest:
      return "plan-digest";
    case ArtifactKind::PullRequestHead:
      return "pr-head";
  }
  return "unknown";
}

std::string artifact_field(ArtifactKind kind) {
  switch (kind) {
    case ArtifactKind::ResearchDigest:
      return "researchDigest";
    case ArtifactKind::PlanDigest:
      return "planDigest";
    case ArtifactKind::PullRequestHead:
      return "headSha";
  }
  return "researchDigest";
}

std::optional<FindingScope> parse_finding_scope(const std::string& value) {
  if (value == "implementation") return FindingScope::Implementation;
  if (value == "plan") return FindingScope::Plan;
  if (value == "requirements") return FindingScope::Requirements;
  return std::nullopt;
}

std::optional<WorkRequestType> parse_request_type(const std::string& value) {
  if (value == "rework") return WorkRequestType::Rework;
  if (value == "split") return WorkRequestType::Split;
  if (value == "clarification") return WorkRequestType::Clarification;
  if (value == "escalation") return WorkRequestType::Escalation;
  if (value == "child") return WorkRequestType::Child;
  return std::nullopt;
}

bool valid_repository(const std::string& repository) {
  static const std::regex kPattern(R"(^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$)");
  return std::regex_match(repository, kPattern);
}

bool valid_identifier(const std::string& value) {
  return !value.empty() && value.size() <= 256 &&
         value.find_first_of("\r\n\t ") == std::string::npos;
}

bool valid_pr_base_ref(const std::string& value) {
  if (value.empty() || value.size() > 256) return false;
  return std::all_of(value.begin(), value.end(),
                     [](unsigned char c) { return !std::isspace(c) && !std::iscntrl(c); });
}

bool valid_control_reason(const std::string& value) {
  return value.size() <= 320 && value.find_first_of("\r\n") == std::string::npos;
}

bool read_optional_string(const json& request, const char* key, std::string* out) {
  if (!request.contains(key)) {
    out->clear();
    return true;
  }
  if (!request[key].is_string()) return false;
  *out = request[key].get<std::string>();
  return true;
}

constexpr std::size_t kMaxClarificationAnswerLength = 8000;
constexpr std::size_t kMaxClarificationQuestionLength = 8000;
constexpr std::size_t kMaxClarificationOptions = 20;
constexpr std::size_t kMaxClarificationOptionLength = 1000;
constexpr std::size_t kMaxClarificationOptionObjectLength = 2000;
constexpr std::string_view kClarificationQuestionMarkerPrefix = "<!-- agamemnon-factory-question:";

bool valid_clarification_answer_text(const std::string& value) {
  if (value.empty() || value.size() > kMaxClarificationAnswerLength) return false;
  if (value.find('\0') != std::string::npos) return false;
  return std::any_of(value.begin(), value.end(), [](unsigned char c) { return !std::isspace(c); });
}

bool contains_clarification_marker(const std::string& value) {
  return value.find(kClarificationQuestionMarkerPrefix) != std::string::npos;
}

bool valid_clarification_question(const std::string& value) {
  if (value.empty() || value.size() > kMaxClarificationQuestionLength) return false;
  if (value.find('\0') != std::string::npos) return false;
  if (contains_clarification_marker(value)) return false;
  return std::any_of(value.begin(), value.end(), [](unsigned char c) { return !std::isspace(c); });
}

bool valid_clarification_option(const json& option) {
  if (option.is_string()) {
    const auto& text = option.get_ref<const std::string&>();
    if (text.empty() || text.size() > kMaxClarificationOptionLength) return false;
    if (text.find('\0') != std::string::npos) return false;
    if (contains_clarification_marker(text)) return false;
    return std::any_of(text.begin(), text.end(), [](unsigned char c) { return !std::isspace(c); });
  }
  if (option.is_object()) {
    if (option.empty()) return false;
    const auto dump = option.dump();
    if (dump.size() > kMaxClarificationOptionObjectLength) return false;
    return !contains_clarification_marker(dump);
  }
  return false;
}

constexpr std::size_t kMaxChildIssues = 20;
constexpr std::string_view kChildIssueMarkerPrefix = "<!-- agamemnon-factory-child:";

std::string hex_encode(const std::string& value);

struct ChildIssueSpec {
  std::string title;
  std::string body;
  std::string base_branch;
};

bool valid_child_title(const std::string& value) {
  if (value.empty() || value.size() > 256) return false;
  if (value.find_first_of("\r\n") != std::string::npos || value.find('\0') != std::string::npos)
    return false;
  if (value.find(kChildIssueMarkerPrefix) != std::string::npos) return false;
  return std::any_of(value.begin(), value.end(), [](unsigned char c) { return !std::isspace(c); });
}

bool valid_child_body(const std::string& value) {
  if (value.size() > 8000 || value.find('\0') != std::string::npos) return false;
  return value.find(kChildIssueMarkerPrefix) == std::string::npos;
}

bool valid_base_branch(const std::string& value) {
  if (value.empty() || value.size() > 200) return false;
  if (value.front() == '-' || value.front() == '/' || value.back() == '/' || value.back() == '.')
    return false;
  if (value.find("..") != std::string::npos || value.find("//") != std::string::npos ||
      value.find("@{") != std::string::npos)
    return false;
  if (value.size() >= 5 && value.compare(value.size() - 5, 5, ".lock") == 0) return false;
  return std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.';
  });
}

std::optional<std::vector<ChildIssueSpec>> parse_child_issue_specs(const json& request,
                                                                   std::string* error) {
  *error = "invalid_child_spec";
  if (!request.contains("children") || !request["children"].is_array()) {
    *error = "missing_children";
    return std::nullopt;
  }
  const auto& children = request["children"];
  if (children.empty() || children.size() > kMaxChildIssues) return std::nullopt;
  std::vector<ChildIssueSpec> specs;
  specs.reserve(children.size());
  for (const auto& child : children) {
    if (!child.is_object() || !child.contains("title") || !child["title"].is_string())
      return std::nullopt;
    ChildIssueSpec spec;
    spec.title = child["title"].get<std::string>();
    if (!valid_child_title(spec.title)) return std::nullopt;
    if (child.contains("body")) {
      if (!child["body"].is_string()) return std::nullopt;
      spec.body = child["body"].get<std::string>();
    }
    if (!valid_child_body(spec.body)) return std::nullopt;
    if (child.contains("baseBranch")) {
      if (!child["baseBranch"].is_string()) return std::nullopt;
      spec.base_branch = child["baseBranch"].get<std::string>();
      if (!valid_base_branch(spec.base_branch)) return std::nullopt;
    }
    specs.push_back(std::move(spec));
  }
  return specs;
}

json child_specs_json(const std::vector<ChildIssueSpec>& specs) {
  json out = json::array();
  for (const auto& spec : specs) {
    out.push_back({{"title", spec.title}, {"body", spec.body}, {"baseBranch", spec.base_branch}});
  }
  return out;
}

std::string child_issue_marker(const std::string& request_id, std::size_t index) {
  return std::string(kChildIssueMarkerPrefix) + hex_encode(request_id) + ":" +
         std::to_string(index) + " -->";
}

std::string hex_encode(const std::string& value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(value.size() * 2);
  for (const unsigned char c : value) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0x0f]);
  }
  return out;
}

std::string clarification_comment_marker(const std::string& question_id) {
  return std::string(kClarificationQuestionMarkerPrefix) + hex_encode(question_id) + " -->";
}

std::string child_issue_body(const json& task, const std::string& task_id,
                             const std::string& request_id, const std::string& kind,
                             std::size_t index, const ChildIssueSpec& spec) {
  std::string body = child_issue_marker(request_id, index);
  body += "\n\nParent: #" + std::to_string(task.value("issue", 0)) + "\n\n";
  body += "Factory task: `" + task_id + "`\n";
  body += "Factory request: `" + request_id + "` (" + kind + ")\n";
  if (!spec.base_branch.empty()) body += "Base branch: `" + spec.base_branch + "`\n";
  if (!spec.body.empty()) body += "\n" + spec.body;
  return body;
}

std::string clarification_comment_body(const json& pending, const std::string& task_id) {
  const auto question_id = pending.value("questionId", std::string{});
  const auto scope_revision = pending.value("scopeRevision", std::string{});
  const auto saved_state = pending.value("savedState", std::string{});
  const auto artifact = pending.value("artifact", std::string{});
  std::string body = clarification_comment_marker(question_id);
  body += "\n\n### Factory clarification needed\n\n";
  body += pending.value("question", std::string{});
  body += "\n\n";
  if (pending.contains("options") && pending["options"].is_array() && !pending["options"].empty()) {
    body += "Options:\n";
    for (const auto& option : pending["options"]) {
      body += "- ";
      body += option.is_string() ? option.get<std::string>() : option.dump();
      body += "\n";
    }
    body += "\n";
  }
  body += "Question ID: `" + question_id + "`\n\n";
  body += "Scope revision: `" + scope_revision + "`\n\n";
  body += "Stage: `" + saved_state + "`\n\n";
  if (!artifact.empty()) body += "Artifact: `" + artifact + "`\n\n";
  body += "Task: `" + task_id + "`\n\n";
  body += "To answer, reply in a new comment with:\n\n";
  body += "```\n### Factory clarification answer\n";
  body += "Question ID: `" + question_id + "`\n";
  body += "Scope revision: `" + scope_revision + "`\n";
  body += "Changes requirements: `false`\n\n";
  body += "<your answer>\n```\n";
  return body;
}

bool authorized_github_responder(const std::string& association) {
  return association == "OWNER" || association == "MEMBER" || association == "COLLABORATOR";
}

std::optional<FactoryState> retry_state_for_stage(const std::string& stage) {
  if (stage == "research") return FactoryState::ResearchNoGo;
  if (stage == "plan") return FactoryState::PlanNoGo;
  if (stage == "implementation") return FactoryState::ImplementationNoGo;
  return std::nullopt;
}

json projection(const json& record) {
  json out = record;
  if (out.is_object()) out.erase("_github_issue");
  return out;
}

FactoryResponse persist_update(Store& store, const std::string& id, const json& record) {
  try {
    const auto updated = store.update_factory_task(id, record);
    if (updated.is_null()) return failure(404, "task_not_found");
    return {200, projection(updated)};
  } catch (const std::exception&) {
    return failure(503, "factory_persistence_uncertain");
  }
}

bool is_admission_outbox(const json& entry) {
  if (!entry.is_object() || entry.value("status", "") != "pending") return false;
  return !entry.contains("kind") || entry["kind"] == "admission";
}

bool label_projection_applied(const json& task) {
  if (!task.contains("labelProjection") || !task["labelProjection"].is_object()) return false;
  const auto& projection = task["labelProjection"];
  return projection.value("status", "") == "applied" &&
         projection.value("state", "") == task.value("state", "") &&
         projection.value("clarification", false) == task.value("paused", false);
}

void supersede_pending_outbox(json& task, const std::string& reason, const std::string& now) {
  if (!task.contains("outbox") || !task["outbox"].is_array()) return;
  for (auto& entry : task["outbox"]) {
    if (!is_admission_outbox(entry)) continue;
    entry["status"] = "superseded";
    entry["supersededAt"] = now;
    entry["supersededReason"] = reason;
  }
}

int64_t epoch_seconds_now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string iso8601_from_epoch(int64_t epoch) {
  const std::time_t value = static_cast<std::time_t>(epoch);
  std::tm tm_buf{};
#ifdef _WIN32
  gmtime_s(&tm_buf, &value);
#else
  gmtime_r(&value, &tm_buf);
#endif
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm_buf) == 0) return "";
  return std::string(buffer);
}

bool admission_dispatched_for_generation(const json& task, int generation) {
  if (!task.contains("outbox") || !task["outbox"].is_array()) return false;
  for (const auto& entry : task["outbox"]) {
    if (!entry.is_object()) continue;
    if (entry.contains("kind") && entry["kind"] != "admission") continue;
    if (entry.value("generation", 0) == generation && entry.value("status", "") == "dispatched")
      return true;
  }
  return false;
}

// Returns an error code when the request does not carry a live lease for a
// worker-claimed task. Legacy claims without a lease ID remain usable by the
// operator/API tests, while worker claims are fenced by lease and generation.
const char* claim_lease_error(const json& task, const json& request, int64_t now_epoch) {
  if (!task.contains("claim") || !task["claim"].is_object()) return "claim_inactive";
  const auto& claim = task["claim"];
  const auto lease_id = claim.value("leaseId", std::string{});
  if (lease_id.empty()) return nullptr;
  if (claim.value("leaseExpiresAtEpoch", int64_t{0}) <= now_epoch) return "claim_expired";
  if (request.contains("leaseId") && !request["leaseId"].is_string()) return "claim_lease_mismatch";
  if (request.value("leaseId", std::string{}) != lease_id) return "claim_lease_mismatch";
  if (request.contains("workerId")) {
    if (!request["workerId"].is_string()) return "claim_owner_mismatch";
    const auto worker_id = claim.value("workerId", std::string{});
    if (!worker_id.empty() && request["workerId"].get<std::string>() != worker_id)
      return "claim_owner_mismatch";
  }
  return nullptr;
}

int pending_outbox_count(const json& task) {
  if (!task.contains("outbox") || !task["outbox"].is_array()) return 0;
  int count = 0;
  for (const auto& entry : task["outbox"])
    if (entry.is_object() && entry.value("status", "") == "pending") ++count;
  return count;
}

constexpr int kDefaultRemediationBudget = 3;

bool valid_commit_sha(const std::string& value) {
  static const std::regex kPattern(R"(^[0-9a-f]{7,64}$)");
  return std::regex_match(value, kPattern);
}

bool verdict_allowed_for_role(const std::string& role, VerdictKind kind) {
  if (role == "research")
    return kind == VerdictKind::ResearchGo || kind == VerdictKind::ResearchNoGo;
  if (role == "plan") return kind == VerdictKind::PlanGo || kind == VerdictKind::PlanNoGo;
  if (role == "implementation" || role == "drive-green")
    return kind == VerdictKind::ImplementationGo || kind == VerdictKind::ImplementationNoGo;
  return false;
}

std::string remediation_stage_for_verdict(VerdictKind kind) {
  switch (kind) {
    case VerdictKind::ResearchNoGo:
      return "research";
    case VerdictKind::PlanNoGo:
      return "plan";
    case VerdictKind::ImplementationNoGo:
      return "implementation";
    default:
      return {};
  }
}

std::string review_stage_for_verdict(VerdictKind kind) {
  switch (kind) {
    case VerdictKind::ResearchGo:
    case VerdictKind::ResearchNoGo:
      return "research";
    case VerdictKind::PlanGo:
    case VerdictKind::PlanNoGo:
      return "plan";
    case VerdictKind::ImplementationGo:
    case VerdictKind::ImplementationNoGo:
      return "implementation";
  }
  return {};
}

std::string remediation_stage_for_scope(FindingScope scope) {
  switch (scope) {
    case FindingScope::Requirements:
      return "research";
    case FindingScope::Plan:
      return "plan";
    case FindingScope::Implementation:
      return "implementation";
  }
  return {};
}

bool consume_remediation_budget(json& task, const std::string& stage, int default_budget) {
  if (stage.empty()) return false;
  if (!task.contains("remediation") || !task["remediation"].is_object()) {
    task["remediation"] = {{"budget", default_budget},
                           {"used", {{"research", 0}, {"plan", 0}, {"implementation", 0}}}};
  }
  auto& remediation = task["remediation"];
  if (!remediation.contains("used") || !remediation["used"].is_object())
    remediation["used"] = {{"research", 0}, {"plan", 0}, {"implementation", 0}};
  const int budget = remediation.value("budget", default_budget);
  const int used = remediation["used"].value(stage, 0) + 1;
  remediation["used"][stage] = used;
  return budget < 1 || used > budget;
}

ArtifactKind expected_kind_for_role(const std::string& role, bool* allowed) {
  if (role == "research") {
    *allowed = true;
    return ArtifactKind::ResearchDigest;
  }
  if (role == "plan") {
    *allowed = true;
    return ArtifactKind::PlanDigest;
  }
  if (role == "implementation" || role == "drive-green") {
    *allowed = true;
    return ArtifactKind::PullRequestHead;
  }
  *allowed = false;
  return ArtifactKind::ResearchDigest;
}

}  // namespace

FactoryService::FactoryService(Store& store, const AuthMiddleware& auth, FactoryConfig config,
                               NatsPublisher* publisher)
    : store_(store), config_(std::move(config)), publisher_(publisher) {
  httplib::Request unauthenticated;
  unauthenticated.path = "/v1/factory/tasks";
  if (!store_.github_client() || auth.validate(unauthenticated))
    throw std::invalid_argument("Factory service requires persistence and authentication");
  if (config_.remediation_budget < 1 || config_.remediation_budget > 100)
    throw std::invalid_argument("Factory remediation budget must be between 1 and 100");
}

FactoryResponse FactoryService::finalize_label_projection_(const std::string& id, json& task,
                                                           FactoryResponse response) {
  const auto state_label = task.value("state", std::string{});
  const bool clarification = task.value("paused", false);
  int attempts = 1;
  if (task.contains("labelProjection") && task["labelProjection"].is_object())
    attempts += task["labelProjection"].value("attempts", 0);
  json projection = {{"state", state_label},
                     {"clarification", clarification},
                     {"attempts", attempts},
                     {"status", "pending"},
                     {"updatedAt", now_iso8601()}};
  try {
    const auto readback = store_.github_client()->apply_issue_labels(
        task.value("repository", std::string{}), task.value("issue", 0), state_label,
        clarification);
    int state_count = 0;
    bool has_state = false;
    bool has_clarification = false;
    for (const auto& label : readback) {
      if (label.starts_with("state:")) {
        ++state_count;
        if (label == state_label) has_state = true;
      }
      if (label == "attention:clarification") has_clarification = true;
    }
    if (has_state && state_count == 1 && has_clarification == clarification)
      projection["status"] = "applied";
  } catch (const std::exception&) {
    // Durable task state already exists; reconcile_labels retries projection.
  }
  task["labelProjection"] = projection;
  try {
    store_.update_factory_task(id, task);
  } catch (const std::exception&) {
    // Projection status remains recoverable from desired state vs. readback later.
  }
  response.body["labelProjection"] = projection;
  return response;
}

FactoryResponse FactoryService::publish_clarification_question_(const std::string& id, json& task,
                                                                FactoryResponse response) {
  if (!task.contains("pendingQuestion") || !task["pendingQuestion"].is_object()) return response;
  auto& pending = task["pendingQuestion"];
  if (!pending.contains("publication") || !pending["publication"].is_object())
    pending["publication"] = {{"status", "pending"}, {"attempts", 0}};
  auto& publication = pending["publication"];
  if (publication.value("status", "") == "published" &&
      !publication.value("commentId", "").empty()) {
    if (response.body.is_object()) response.body["pendingQuestion"] = pending;
    return response;
  }
  const auto now = now_iso8601();
  publication["attempts"] = publication.value("attempts", 0) + 1;
  publication["lastAttemptAt"] = now;
  try {
    const auto marker = clarification_comment_marker(pending.value("questionId", std::string{}));
    const auto body = clarification_comment_body(pending, task.value("id", id));
    const auto comment_id = store_.github_client()->ensure_factory_issue_comment(
        task.value("repository", std::string{}), task.value("issue", 0), marker, body);
    publication["status"] = "published";
    publication["commentId"] = comment_id;
    publication["publishedAt"] = now;
    publication.erase("lastError");
  } catch (const std::exception&) {
    publication["status"] = "pending";
    publication["lastError"] = "publish_failed";
  }
  task["updatedAt"] = now;
  auto updated = persist_update(store_, id, task);
  if (updated.status != 200) return updated;
  updated.status = response.status;
  if (response.body.is_object()) {
    for (const auto& [key, value] : response.body.items())
      if (key != "pendingQuestion") updated.body[key] = value;
  }
  return updated;
}

FactoryResponse FactoryService::dispatch_outbox_(const std::string& id, json& task,
                                                 FactoryResponse response) {
  if (!task.contains("outbox") || !task["outbox"].is_array()) return response;
  const auto now = now_iso8601();
  bool changed = false;
  bool admission_dispatched = false;
  auto github = store_.github_client();
  for (auto& entry : task["outbox"]) {
    if (!entry.is_object()) continue;
    const auto kind = entry.value("kind", std::string("admission"));
    if (kind == "child" || kind == "split") {
      if (entry.value("status", "") != "pending") continue;
      if (task.value("canceled", false)) {
        entry["status"] = "superseded";
        entry["supersededAt"] = now;
        entry["supersededReason"] = "task_canceled";
        changed = true;
        continue;
      }
      if (task.value("operatorPaused", false)) continue;
      const auto request_id = entry.value("requestId", std::string{});
      if (entry.value("id", std::string{}).empty() || request_id.empty() ||
          !entry.contains("children") || !entry["children"].is_array() ||
          entry["children"].empty() || entry["children"].size() > kMaxChildIssues) {
        entry["status"] = "superseded";
        entry["supersededAt"] = now;
        entry["supersededReason"] = "invalid_child_outbox";
        changed = true;
        continue;
      }
      entry["attempts"] = entry.value("attempts", 0) + 1;
      entry["lastAttemptAt"] = now;
      if (!github || config_.factory_assignee.empty()) {
        entry["lastError"] = "factory_child_unavailable";
      } else {
        try {
          json issues = json::array();
          for (std::size_t index = 0; index < entry["children"].size(); ++index) {
            const auto& child = entry["children"][index];
            if (!child.is_object()) throw std::runtime_error("invalid child outbox spec");
            ChildIssueSpec spec{child.value("title", std::string{}),
                                child.value("body", std::string{}),
                                child.value("baseBranch", std::string{})};
            if (!valid_child_title(spec.title) || !valid_child_body(spec.body) ||
                (!spec.base_branch.empty() && !valid_base_branch(spec.base_branch)))
              throw std::runtime_error("invalid child outbox spec");
            const auto marker = child_issue_marker(request_id, index);
            const auto body =
                child_issue_body(task, task.value("id", id), request_id, kind, index, spec);
            const int issue_number = github->ensure_factory_child_issue(
                task.value("repository", std::string{}), marker, spec.title, body,
                factory_state_label(FactoryState::NeedsPlan), config_.factory_assignee);
            issues.push_back(issue_number);
          }
          entry["issues"] = std::move(issues);
          entry["status"] = "dispatched";
          entry["dispatchedAt"] = now;
          entry.erase("lastError");
        } catch (const std::exception&) {
          entry["lastError"] = "child_issue_create_failed";
        }
      }
      changed = true;
      continue;
    }
    if (!is_admission_outbox(entry)) continue;
    if (!publisher_ || !label_projection_applied(task) || admission_dispatched) continue;
    if (entry.value("id", std::string{}).empty()) {
      entry["status"] = "superseded";
      entry["supersededAt"] = now;
      entry["supersededReason"] = "missing_id";
      changed = true;
      continue;
    }
    const int generation = entry.value("generation", 0);
    const bool stale = generation != task.value("generation", 0) || task["claim"].is_null() ||
                       task["claim"].value("generation", 0) != generation ||
                       entry.value("role", "") != task["claim"].value("role", "") ||
                       task.value("paused", false) || task.value("operatorPaused", false);
    if (stale) {
      entry["status"] = "superseded";
      entry["supersededAt"] = now;
      entry["supersededReason"] = "stale_admission";
      changed = true;
      continue;
    }
    const std::string role = entry.value("role", "");
    const std::string subject = mesh_dispatch_subject("pipeline", role, task.value("id", id));
    const json payload = {
        {"schema", "hi/agamemnon/factory-dispatch/v1"},
        {"taskId", task.value("id", id)},
        {"repository", task.value("repository", "")},
        {"issue", task.value("issue", 0)},
        {"state", task.value("state", "")},
        {"generation", generation},
        {"attempt", task.value("attempt", 1)},
        {"role", role},
        {"rework", entry.value("rework", false)},
        {"artifact", task.value("artifact", "")},
        {"artifacts", task.value("artifacts", json::object())},
        {"approvals", task.value("approvals", json::object())},
        {"lastVerdict",
         task.contains("verdicts") && task["verdicts"].is_array() && !task["verdicts"].empty()
             ? task["verdicts"].back()
             : json(nullptr)},
        {"outboxId", entry.value("id", "")},
    };
    const std::string message_id = "factory-outbox-" + entry.value("id", "");
    const bool published = publisher_->publish_durable(subject, payload.dump(), message_id);
    entry["attempts"] = entry.value("attempts", 0) + 1;
    entry["lastAttemptAt"] = now;
    if (published) {
      entry["status"] = "dispatched";
      entry["dispatchedAt"] = now;
      entry["subject"] = subject;
      entry.erase("lastError");
      admission_dispatched = true;
    } else {
      entry["lastError"] = "publish_failed";
    }
    changed = true;
  }
  if (!changed) return response;
  task["updatedAt"] = now;
  const auto admitted = response.body.is_object() && response.body.contains("admission")
                            ? response.body["admission"]
                            : json();
  const auto labels = response.body.is_object() && response.body.contains("labelProjection")
                          ? response.body["labelProjection"]
                          : json();
  auto updated = persist_update(store_, id, task);
  if (updated.status != 200) return updated;
  updated.status = response.status;
  if (!admitted.is_null()) updated.body["admission"] = admitted;
  if (!labels.is_null()) updated.body["labelProjection"] = labels;
  return updated;
}

FactoryResponse FactoryService::create_task(const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string repository;
  if (!read_optional_string(request, "repository", &repository) || !valid_repository(repository))
    return failure(400, "invalid_repository");
  if (!request.contains("issue") || !request["issue"].is_number_integer() ||
      request["issue"].get<int>() <= 0)
    return failure(400, "invalid_issue");
  const int issue = request["issue"].get<int>();
  if (!request.contains("labels") || !request["labels"].is_array())
    return failure(400, "invalid_labels");
  std::vector<std::string> labels;
  for (const auto& label : request["labels"]) {
    if (!label.is_string()) return failure(400, "invalid_labels");
    labels.push_back(label.get<std::string>());
  }
  LabelSetError label_error = LabelSetError::None;
  const auto parsed = parse_factory_labels(labels, &label_error);
  if (!parsed) {
    switch (label_error) {
      case LabelSetError::MissingState:
        return failure(400, "missing_state_label");
      case LabelSetError::DuplicateState:
        return failure(400, "duplicate_state_label");
      case LabelSetError::UnknownState:
        return failure(400, "unknown_state_label");
      default:
        return failure(400, "invalid_labels");
    }
  }
  if (parsed->state != FactoryState::NeedsResearch && parsed->state != FactoryState::NeedsPlan)
    return failure(409, "ineligible_state");
  std::string artifact;
  if (!read_optional_string(request, "artifact", &artifact))
    return failure(400, "invalid_artifact");

  std::lock_guard<std::mutex> lk(mutex_);
  try {
    if (const auto existing = store_.find_factory_task(repository, issue); existing.has_value())
      return {200, projection(*existing)};
    const auto now = now_iso8601();
    const auto state_label = factory_state_label(parsed->state);
    json record = {
        {"schema", std::string(kFactorySchema)},
        {"id", "factory-" + generate_uuid()},
        {"repository", repository},
        {"issue", issue},
        {"state", state_label},
        {"generation", 1},
        {"attempt", 1},
        {"artifact", artifact},
        {"artifacts", {{"researchDigest", ""}, {"planDigest", ""}, {"headSha", ""}}},
        {"artifactHistory", json::array()},
        {"artifactAuthors", json::object()},
        {"approvals", {{"research", false}, {"plan", false}, {"implementation", false}}},
        {"prBaseRef", ""},
        {"prBaseSha", ""},
        {"paused", false},
        {"operatorPaused", false},
        {"operatorPause", nullptr},
        {"canceled", false},
        {"labelProjection",
         {{"state", state_label},
          {"clarification", false},
          {"attempts", 0},
          {"status", "pending"}}},
        {"pendingAdmission", true},
        {"claim", nullptr},
        {"pendingQuestion", nullptr},
        {"questions", json::array()},
        {"verdicts", json::array()},
        {"escalations", json::array()},
        {"requests", json::object()},
        {"workRequestRecords", json::object()},
        {"remediation",
         {{"budget", config_.remediation_budget},
          {"used", {{"research", 0}, {"plan", 0}, {"implementation", 0}}}}},
        {"transitions",
         json::array(
             {{{"from", nullptr}, {"to", state_label}, {"reason", "created"}, {"at", now}}})},
        {"outbox", json::array()},
        {"createdAt", now},
        {"updatedAt", now},
    };
    const auto stored = store_.create_factory_task(record);
    return {201, projection(stored)};
  } catch (const std::exception&) {
    return failure(503, "factory_persistence_uncertain");
  }
}

FactoryResponse FactoryService::get_task(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  try {
    const auto record = store_.get_factory_task(id);
    if (record.is_null()) return failure(404, "task_not_found");
    return {200, projection(record)};
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
}

FactoryResponse FactoryService::list_tasks(std::size_t limit, std::size_t offset) {
  std::lock_guard<std::mutex> lk(mutex_);
  try {
    auto listed = store_.list_factory_tasks(limit, offset);
    for (auto& task : listed["tasks"]) task = projection(task);
    return {200, std::move(listed)};
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
}

FactoryResponse FactoryService::record_artifact(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string artifact_kind_value;
  if (!read_optional_string(request, "artifactKind", &artifact_kind_value))
    return failure(400, "invalid_artifact_kind");
  const auto kind = parse_artifact_kind(artifact_kind_value);
  if (!kind) return failure(400, "invalid_artifact_kind");
  std::string artifact;
  if (!read_optional_string(request, "artifact", &artifact))
    return failure(400, "invalid_artifact");
  if (!valid_identifier(artifact)) return failure(400, "missing_artifact");
  if (!request.contains("generation") || !request["generation"].is_number_integer())
    return failure(400, "missing_generation");
  const int generation = request["generation"].get<int>();

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null()) return failure(409, "claim_inactive");
  if (task["claim"].value("generation", 0) != generation ||
      task.value("generation", 0) != generation)
    return failure(409, "stale_generation");
  if (const char* lease_error = claim_lease_error(task, request, epoch_seconds_now()))
    return failure(409, lease_error);
  bool allowed = false;
  const auto expected = expected_kind_for_role(task["claim"].value("role", ""), &allowed);
  if (!allowed || *kind != expected) return failure(409, "artifact_kind_mismatch");

  int pr_number = 0;
  if (*kind == ArtifactKind::PullRequestHead) {
    if (!request.contains("prNumber") || !request["prNumber"].is_number_integer() ||
        request["prNumber"].get<int>() <= 0)
      return failure(400, "invalid_pr_number");
    pr_number = request["prNumber"].get<int>();
    if (task.contains("prNumber") && task["prNumber"].is_number_integer() &&
        task["prNumber"].get<int>() != pr_number)
      return failure(409, "pr_number_mismatch");
  }

  if (*kind == ArtifactKind::PullRequestHead && (task.value("prBaseRef", std::string{}).empty() ||
                                                 task.value("prBaseSha", std::string{}).empty())) {
    try {
      if (const auto client = store_.github_client()) {
        const auto readback =
            client->factory_pull_request_head(task.value("repository", std::string{}), pr_number);
        if (readback.number == pr_number && readback.head_sha == artifact &&
            valid_pr_base_ref(readback.base_ref) && valid_commit_sha(readback.base_sha)) {
          task["prBaseRef"] = readback.base_ref;
          task["prBaseSha"] = readback.base_sha;
        }
      }
    } catch (const std::exception&) {
      // PR events and reconcile bind the base when artifact-time readback is unavailable.
    }
  }

  const auto& claim = task["claim"];
  const auto author_worker = claim.value("workerId", std::string{});
  const auto author_session = claim.value("sessionId", std::string{});
  const auto author_agent = claim.value("agentId", std::string{});

  const auto now = now_iso8601();
  const std::string field = artifact_field(*kind);
  const bool changed = task.value("artifact", std::string{}) != artifact;
  if (*kind == ArtifactKind::PullRequestHead) task["prNumber"] = pr_number;
  task["artifacts"][field] = artifact;
  task["artifact"] = artifact;
  task["artifactHistory"].push_back({{"artifactKind", artifact_kind_name(*kind)},
                                     {"artifact", artifact},
                                     {"generation", generation},
                                     {"at", now}});
  if (!author_worker.empty() && !author_session.empty()) {
    if (!task.contains("artifactAuthors") || !task["artifactAuthors"].is_object())
      task["artifactAuthors"] = json::object();
    task["artifactAuthors"][field] = {{"identity", author_worker + ":" + author_session},
                                      {"workerId", author_worker},
                                      {"sessionId", author_session},
                                      {"agentId", author_agent},
                                      {"generation", generation},
                                      {"at", now}};
  }
  if (changed) {
    switch (*kind) {
      case ArtifactKind::ResearchDigest:
        task["approvals"]["research"] = false;
        task["approvals"]["plan"] = false;
        task["approvals"]["implementation"] = false;
        break;
      case ArtifactKind::PlanDigest:
        task["approvals"]["plan"] = false;
        task["approvals"]["implementation"] = false;
        break;
      case ArtifactKind::PullRequestHead:
        task["approvals"]["implementation"] = false;
        break;
    }
    task["transitions"].push_back({{"from", task["state"]},
                                   {"to", task["state"]},
                                   {"reason", "artifact_changed"},
                                   {"at", now}});
  }
  task["updatedAt"] = now;
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::record_verdict(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  if ((request.contains("reviewer") && !request["reviewer"].is_string()) ||
      (request.contains("author") && !request["author"].is_string()))
    return failure(400, "invalid_verdict_identity");
  std::string kind_value;
  if (!read_optional_string(request, "kind", &kind_value))
    return failure(400, "invalid_verdict_kind");
  const auto kind = parse_verdict_kind(kind_value);
  if (!kind) return failure(400, "invalid_verdict_kind");
  ArtifactKind artifact_kind = expected_artifact_kind(*kind);
  if (request.contains("artifactKind")) {
    if (!request["artifactKind"].is_string()) return failure(400, "invalid_artifact_kind");
    const auto parsed = parse_artifact_kind(request["artifactKind"].get<std::string>());
    if (!parsed) return failure(400, "invalid_artifact_kind");
    artifact_kind = *parsed;
  }
  Verdict verdict;
  verdict.kind = *kind;
  verdict.artifact_kind = artifact_kind;
  if (!read_optional_string(request, "artifact", &verdict.artifact))
    return failure(400, "invalid_artifact");
  verdict.reviewer = request.value("reviewer", std::string{});
  verdict.author = request.value("author", std::string{});
  if ((!verdict.reviewer.empty() && !valid_identifier(verdict.reviewer)) ||
      (!verdict.author.empty() && !valid_identifier(verdict.author)))
    return failure(400, "invalid_verdict_identity");
  std::string verdict_id;
  if (request.contains("verdictId")) {
    if (!request["verdictId"].is_string() ||
        !valid_identifier(request["verdictId"].get<std::string>()))
      return failure(400, "invalid_verdict_id");
    verdict_id = request["verdictId"].get<std::string>();
  } else {
    verdict_id = "verdict-" + generate_uuid();
  }

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.contains("verdicts") && task["verdicts"].is_array()) {
    for (const auto& existing : task["verdicts"]) {
      if (!existing.is_object() || existing.value("verdictId", "") != verdict_id) continue;
      const bool same = existing.value("kind", "") == verdict_kind_name(*kind) &&
                        existing.value("artifact", "") == verdict.artifact &&
                        existing.value("reviewer", "") == verdict.reviewer &&
                        existing.value("author", "") == verdict.author &&
                        (!request.contains("generation") || !existing.contains("generation") ||
                         existing["generation"] == request["generation"]);
      if (!same) return failure(409, "verdict_conflict");
      return {200, projection(task)};
    }
    for (const auto& existing : task["verdicts"]) {
      if (!existing.is_object()) continue;
      if (existing.value("stage", "") == review_stage_for_verdict(*kind) &&
          existing.value("artifact", "") == verdict.artifact &&
          existing.value("generation", -1) == task.value("generation", 0))
        return failure(409, "duplicate_verdict");
    }
  }
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null()) return failure(409, "claim_inactive");
  const auto& claim = task["claim"];
  if (task.value("generation", 0) != claim.value("generation", 0))
    return failure(409, "stale_generation");
  if (request.contains("generation")) {
    if (!request["generation"].is_number_integer()) return failure(400, "invalid_generation");
    const int generation = request["generation"].get<int>();
    if (generation != task.value("generation", 0) || generation != claim.value("generation", 0))
      return failure(409, "stale_generation");
  } else if (!claim.value("leaseId", std::string{}).empty()) {
    return failure(400, "missing_generation");
  }
  if (const char* lease_error = claim_lease_error(task, request, epoch_seconds_now()))
    return failure(409, lease_error);
  if (!verdict_allowed_for_role(claim.value("role", ""), *kind))
    return failure(409, "role_mismatch");

  const auto error = validate_verdict(verdict, task.value("artifact", std::string{}));
  if (!error) return failure(503, "verdict_validation_unavailable");
  switch (*error) {
    case VerdictError::MissingBinding:
      return failure(400, "missing_binding");
    case VerdictError::WrongArtifactKind:
      return failure(409, "artifact_kind_mismatch");
    case VerdictError::StaleArtifact:
      return failure(409, "stale_artifact");
    case VerdictError::SelfReview:
      return failure(409, "self_review");
    case VerdictError::None:
      break;
  }

  if (!claim.value("leaseId", std::string{}).empty()) {
    const auto claimant_worker = claim.value("workerId", std::string{});
    const auto claimant_session = claim.value("sessionId", std::string{});
    const auto reviewer_prefix = claimant_worker + ":";
    if (claimant_worker.empty() || claimant_session.empty() ||
        !verdict.reviewer.starts_with(reviewer_prefix) ||
        verdict.reviewer.size() <= reviewer_prefix.size())
      return failure(409, "reviewer_identity_mismatch");

    const auto field = artifact_field(artifact_kind);
    bool author_matches = false;
    if (task.contains("artifactAuthors") && task["artifactAuthors"].is_object()) {
      const auto& authors = task["artifactAuthors"];
      const auto it = authors.find(field);
      if (it != authors.end() && it->is_object())
        author_matches = it->value("identity", std::string{}) == verdict.author;
    }
    if (!author_matches) return failure(409, "author_identity_mismatch");
  }

  const auto now = now_iso8601();
  const auto previous_state = task.value("state", std::string{});
  const auto verdict_label = factory_state_label(label_for_verdict(*kind));
  const bool exhausted = consume_remediation_budget(task, remediation_stage_for_verdict(*kind),
                                                    config_.remediation_budget);
  const auto target_label =
      exhausted ? factory_state_label(FactoryState::NeedsHuman) : verdict_label;
  task["state"] = target_label;
  switch (*kind) {
    case VerdictKind::ResearchGo:
      task["approvals"]["research"] = true;
      break;
    case VerdictKind::ResearchNoGo:
      task["approvals"]["research"] = false;
      task["approvals"]["plan"] = false;
      task["approvals"]["implementation"] = false;
      break;
    case VerdictKind::PlanGo:
      task["approvals"]["plan"] = true;
      break;
    case VerdictKind::PlanNoGo:
      task["approvals"]["plan"] = false;
      task["approvals"]["implementation"] = false;
      break;
    case VerdictKind::ImplementationGo:
      task["approvals"]["implementation"] = true;
      break;
    case VerdictKind::ImplementationNoGo:
      task["approvals"]["implementation"] = false;
      break;
  }
  task["artifacts"][artifact_field(artifact_kind)] = verdict.artifact;
  json verdict_record = {{"verdictId", verdict_id},
                         {"kind", verdict_kind_name(*kind)},
                         {"stage", review_stage_for_verdict(*kind)},
                         {"generation", task.value("generation", 0)},
                         {"attempt", task.value("attempt", 1)},
                         {"role", claim.value("role", "")},
                         {"state", verdict_label},
                         {"artifactKind", artifact_kind_name(artifact_kind)},
                         {"artifact", verdict.artifact},
                         {"reviewer", verdict.reviewer},
                         {"author", verdict.author},
                         {"at", now}};
  if (exhausted) verdict_record["routedState"] = target_label;
  if (request.contains("findingsRef") && request["findingsRef"].is_string())
    verdict_record["findingsRef"] = request["findingsRef"];
  if (request.contains("findings") && !request["findings"].is_null())
    verdict_record["findings"] = request["findings"];
  task["verdicts"].push_back(std::move(verdict_record));
  task["transitions"].push_back({{"from", previous_state},
                                 {"to", target_label},
                                 {"reason", exhausted ? "remediation_budget_exhausted" : "verdict"},
                                 {"at", now}});
  if (exhausted) {
    task["escalations"].push_back({{"reason", "remediation_budget_exhausted"},
                                   {"stage", remediation_stage_for_verdict(*kind)},
                                   {"artifact", verdict.artifact},
                                   {"generation", task.value("generation", 0)},
                                   {"at", now}});
  }
  task["pendingAdmission"] = !exhausted;
  task["claim"] = nullptr;
  supersede_pending_outbox(task, exhausted ? "remediation_budget_exhausted" : "verdict", now);
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status == 200) return finalize_label_projection_(id, task, std::move(response));
  return response;
}

FactoryResponse FactoryService::admit_locked_(const std::string& id, json& task) {
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (!task.value("pendingAdmission", false)) return failure(409, "already_admitted");
  const auto state = parse_factory_state(task.value("state", ""));
  if (!state) return failure(409, "not_admissible");
  const auto route = admission_for_state(*state);
  if (!route) return failure(409, "not_admissible");

  const auto now = now_iso8601();
  const auto previous_label = task.value("state", std::string{});
  const int generation = task.value("generation", 0) + 1;
  const auto work_state = factory_state_label(route->work_state);
  task["generation"] = generation;
  if (route->is_rework) task["attempt"] = task.value("attempt", 1) + 1;
  task["state"] = work_state;
  task["claim"] = {{"generation", generation},
                   {"role", role_name(route->role)},
                   {"state", work_state},
                   {"at", now}};
  task["pendingAdmission"] = false;
  supersede_pending_outbox(task, "new_admission", now);
  json admission_record = {{"id", "adm-" + generate_uuid()},
                           {"kind", "admission"},
                           {"generation", generation},
                           {"role", role_name(route->role)},
                           {"state", work_state},
                           {"rework", route->is_rework},
                           {"status", "pending"},
                           {"attempts", 0},
                           {"createdAt", now}};
  task["outbox"].push_back(admission_record);
  task["transitions"].push_back({{"from", previous_label},
                                 {"to", work_state},
                                 {"reason", route->is_rework ? "admit_rework" : "admit"},
                                 {"at", now}});
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status != 200) return response;
  response.body["admission"] = admission_record;
  response = finalize_label_projection_(id, task, std::move(response));
  return dispatch_outbox_(id, task, std::move(response));
}

FactoryResponse FactoryService::admit(const std::string& id, const json& /*request*/) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  return admit_locked_(id, task);
}

FactoryResponse FactoryService::submit_work_request(const std::string& id, const json& request) {
  // Work requests are idempotent by client-supplied id; replay returns the stored projection.
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string request_id, type_value;
  if (!read_optional_string(request, "id", &request_id) || !valid_identifier(request_id))
    return failure(400, "missing_request_identity");
  if (!read_optional_string(request, "type", &type_value))
    return failure(400, "invalid_request_type");
  const auto type = parse_request_type(type_value);
  if (!type) return failure(400, "invalid_request_type");
  std::string escalation_reason;
  if (*type == WorkRequestType::Escalation) {
    if (!request.contains("reason")) return failure(400, "missing_escalation_reason");
    if (!request["reason"].is_string()) return failure(400, "invalid_escalation_reason");
    escalation_reason = request["reason"].get<std::string>();
    if (escalation_reason.empty()) return failure(400, "missing_escalation_reason");
    if (!valid_control_reason(escalation_reason)) return failure(400, "invalid_escalation_reason");
  }
  std::string repository, parent_task, attempt_generation, requester, requester_role,
      requester_session, requester_worker, lease_id, requested_stage, requested_role, scope_value,
      artifact, findings_ref, clarification_id, causation_id, correlation_id;
  int issue = 0;
  bool fields_ok = read_optional_string(request, "repository", &repository) &&
                   read_optional_string(request, "parentTask", &parent_task) &&
                   read_optional_string(request, "attemptGeneration", &attempt_generation) &&
                   read_optional_string(request, "requester", &requester) &&
                   read_optional_string(request, "requesterRole", &requester_role) &&
                   read_optional_string(request, "requesterSession", &requester_session) &&
                   read_optional_string(request, "requesterWorker", &requester_worker) &&
                   read_optional_string(request, "leaseId", &lease_id) &&
                   read_optional_string(request, "requestedStage", &requested_stage) &&
                   read_optional_string(request, "requestedRole", &requested_role) &&
                   read_optional_string(request, "scope", &scope_value) &&
                   read_optional_string(request, "artifact", &artifact) &&
                   read_optional_string(request, "findingsRef", &findings_ref) &&
                   read_optional_string(request, "clarificationId", &clarification_id) &&
                   read_optional_string(request, "causationId", &causation_id) &&
                   read_optional_string(request, "correlationId", &correlation_id);
  if (fields_ok && request.contains("issue")) {
    if (!request["issue"].is_number_integer())
      fields_ok = false;
    else
      issue = request["issue"].get<int>();
  }
  if (!fields_ok) return failure(400, "invalid_request");

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task["requests"].is_object() && task["requests"].contains(request_id)) {
    auto replay = dispatch_outbox_(id, task, {200, projection(task)});
    if (replay.status != 200) return replay;
    return {200, replay.body};
  }

  // Clarification requests only confirm a pending question for the current scope revision.
  if (*type == WorkRequestType::Clarification) {
    if (clarification_id.empty()) return failure(400, "missing_clarification");
    if (!task["pendingQuestion"].is_object() ||
        task["pendingQuestion"].value("questionId", "") != clarification_id)
      return failure(409, "clarification_not_pending");
    const json stored_result = projection(task);
    task["requests"][request_id] = stored_result;
    auto response = persist_update(store_, id, task);
    if (response.status != 200) return response;
    return {201, stored_result};
  }

  const bool is_child_request = *type == WorkRequestType::Split || *type == WorkRequestType::Child;
  json child_specs = json::array();
  if (is_child_request) {
    std::string child_error;
    const auto parsed_children = parse_child_issue_specs(request, &child_error);
    if (!parsed_children) return failure(400, child_error);
    child_specs = child_specs_json(*parsed_children);
  }

  // Parse the finding scope before validation; rework requires a valid owner scope.
  std::optional<std::string> scope;
  if (*type == WorkRequestType::Rework) {
    scope =
        parse_finding_scope(scope_value) ? std::optional<std::string>(scope_value) : std::nullopt;
  }
  int requested_budget = 0;
  if (request.contains("requestedBudget")) {
    if (!request["requestedBudget"].is_number_integer())
      return failure(400, "invalid_requested_budget");
    requested_budget = request["requestedBudget"].get<int>();
  }

  WorkRequest work_request;
  work_request.id = request_id;
  work_request.repository = repository;
  work_request.issue = issue;
  work_request.parent_task = parent_task;
  work_request.attempt_generation = attempt_generation;
  work_request.requester_agent = requester;
  work_request.requester_role = requester_role;
  work_request.requester_session = requester_session;
  work_request.requester_worker = requester_worker;
  work_request.lease_id = lease_id;
  work_request.type = *type;
  work_request.requested_stage = requested_stage;
  work_request.requested_role = requested_role;
  work_request.scope = scope_value;
  work_request.requested_budget = requested_budget;
  work_request.artifact = artifact;
  work_request.findings_ref = findings_ref;
  work_request.clarification_id = clarification_id;
  work_request.causation_id = causation_id;
  work_request.correlation_id = correlation_id;

  if (work_request.repository != task.value("repository", std::string{}) ||
      work_request.issue != task.value("issue", 0) || work_request.parent_task != id)
    return failure(409, "request_identity_mismatch");

  ClaimContext claim;
  claim.generation = std::to_string(task.value("generation", 0));
  claim.artifact = task.value("artifact", "");
  claim.claim_active = !task.value("paused", false) && !task.value("operatorPaused", false) &&
                       !task["claim"].is_null();
  if (task["claim"].is_object()) {
    claim.lease_id = task["claim"].value("leaseId", std::string{});
    if (!claim.lease_id.empty() &&
        task["claim"].value("leaseExpiresAtEpoch", int64_t{0}) <= epoch_seconds_now())
      claim.claim_expired = true;
  }
  claim.role = task["claim"].is_object() ? task["claim"].value("role", std::string{}) : "";
  claim.agent_id = task["claim"].is_object() ? task["claim"].value("agentId", std::string{}) : "";
  claim.session_id =
      task["claim"].is_object() ? task["claim"].value("sessionId", std::string{}) : "";
  claim.worker_id = task["claim"].is_object() ? task["claim"].value("workerId", std::string{}) : "";
  claim.max_budget = config_.remediation_budget;

  if (!task.contains("workRequestRecords") || !task["workRequestRecords"].is_object())
    task["workRequestRecords"] = json::object();
  for (const auto& [existing_id, record] : task["workRequestRecords"].items()) {
    (void)existing_id;
    if (!record.is_object()) continue;
    if (record.value("type", "") == type_value &&
        record.value("attemptGeneration", "") == work_request.attempt_generation &&
        record.value("artifact", "") == work_request.artifact &&
        record.value("scope", "") == work_request.scope &&
        record.value("findingsRef", "") == work_request.findings_ref &&
        record.value("clarificationId", "") == work_request.clarification_id &&
        record.value("requestedStage", "") == work_request.requested_stage &&
        record.value("requestedRole", "") == work_request.requested_role &&
        (!is_child_request || record.value("children", json::array()) == child_specs))
      return failure(409, "equivalent_request_active");
  }

  // Validate identity, generation, stage, findings, and the active claim before mutation.
  const auto error = validate_work_request(work_request, claim);
  if (!error) return failure(503, "work_request_validation_unavailable");
  switch (*error) {
    case WorkRequestError::MissingIdentity:
      return failure(400, "missing_request_identity");
    case WorkRequestError::MissingRequester:
      return failure(400, "missing_requester_identity");
    case WorkRequestError::UnknownStage:
      return failure(400, "unknown_stage");
    case WorkRequestError::UnknownRole:
      return failure(400, "unknown_role");
    case WorkRequestError::RoleMismatch:
      return failure(409, "role_mismatch");
    case WorkRequestError::RequesterMismatch:
      return failure(409, "requester_mismatch");
    case WorkRequestError::MissingFindings:
      return failure(400, "missing_findings");
    case WorkRequestError::MissingClarification:
      return failure(400, "missing_clarification");
    case WorkRequestError::MissingScope:
      return failure(400, "missing_scope");
    case WorkRequestError::MissingTracing:
      return failure(400, "missing_tracing");
    case WorkRequestError::InvalidBudget:
      return failure(400, "invalid_requested_budget");
    case WorkRequestError::BudgetExceeded:
      return failure(409, "request_budget_exceeded");
    case WorkRequestError::ClaimInactive:
      return failure(409, "claim_inactive");
    case WorkRequestError::ClaimExpired:
      return failure(409, "claim_expired");
    case WorkRequestError::LeaseMismatch:
      return failure(409, "claim_lease_mismatch");
    case WorkRequestError::StaleGeneration:
      return failure(409, "stale_generation");
    case WorkRequestError::ArtifactMismatch:
      return failure(409, "artifact_mismatch");
    case WorkRequestError::None:
      break;
  }

  if (is_child_request) {
    if (work_request.requested_stage != factory_state_label(FactoryState::NeedsPlan) ||
        work_request.requested_role != "plan")
      return failure(400, "invalid_child_stage");
    if (!store_.github_client() || config_.factory_assignee.empty())
      return failure(503, "factory_child_unavailable");
    if (config_.allowed_repositories.empty() ||
        std::find(config_.allowed_repositories.begin(), config_.allowed_repositories.end(),
                  work_request.repository) == config_.allowed_repositories.end())
      return failure(409, "repository_not_allowed");
  }

  const auto now = now_iso8601();
  const auto previous_state = task.value("state", std::string{});
  const bool previous_paused = task.value("paused", false);
  // Apply the type-specific state transition and invalidate downstream approvals on rework.
  switch (*type) {
    case WorkRequestType::Rework: {
      if (!scope) return failure(400, "invalid_finding_scope");
      const auto parsed_scope = parse_finding_scope(*scope);
      const auto route = route_defect(*parsed_scope);
      if (work_request.requested_role != role_name(route.role))
        return failure(409, "role_mismatch");
      const auto label = factory_state_label(route.verdict_state);
      const auto stage = remediation_stage_for_scope(*parsed_scope);
      const bool exhausted = consume_remediation_budget(task, stage, config_.remediation_budget);
      const auto target_label = exhausted ? factory_state_label(FactoryState::NeedsHuman) : label;
      const Approvals approvals{task["approvals"].value("research", false),
                                task["approvals"].value("plan", false),
                                task["approvals"].value("implementation", false)};
      const auto invalidated = invalidate_downstream(*parsed_scope, approvals);
      task["approvals"]["research"] = invalidated.research;
      task["approvals"]["plan"] = invalidated.plan;
      task["approvals"]["implementation"] = invalidated.implementation;
      task["state"] = target_label;
      json verdict_record = {
          {"verdictId", "rework-" + work_request.id},
          {"kind", verdict_kind_name(route.verdict)},
          {"stage", review_stage_for_verdict(route.verdict)},
          {"generation", task.value("generation", 0)},
          {"attempt", task.value("attempt", 1)},
          {"role", claim.role},
          {"state", label},
          {"artifactKind", artifact_kind_name(expected_artifact_kind(route.verdict))},
          {"artifact", work_request.artifact},
          {"requester", work_request.requester_agent},
          {"findingsRef", work_request.findings_ref},
          {"scope", *scope},
          {"at", now}};
      if (exhausted) verdict_record["routedState"] = target_label;
      task["verdicts"].push_back(std::move(verdict_record));
      task["transitions"].push_back(
          {{"from", previous_state},
           {"to", target_label},
           {"reason", exhausted ? "remediation_budget_exhausted" : "rework_requested"},
           {"at", now}});
      if (exhausted) {
        task["escalations"].push_back({{"requestId", work_request.id},
                                       {"requester", work_request.requester_agent},
                                       {"reason", "remediation_budget_exhausted"},
                                       {"stage", stage},
                                       {"artifact", work_request.artifact},
                                       {"generation", task.value("generation", 0)},
                                       {"at", now}});
      }
      task["pendingAdmission"] = !exhausted;
      task["claim"] = nullptr;
      supersede_pending_outbox(
          task, exhausted ? "remediation_budget_exhausted" : "rework_requested", now);
      break;
    }
    case WorkRequestType::Clarification: {
      return failure(409, "clarification_not_pending");
    }
    case WorkRequestType::Escalation: {
      const auto target_label = factory_state_label(FactoryState::NeedsHuman);
      task["escalations"].push_back({{"requestId", work_request.id},
                                     {"requester", work_request.requester_agent},
                                     {"requesterRole", work_request.requester_role},
                                     {"requesterWorker", work_request.requester_worker},
                                     {"role", claim.role},
                                     {"reason", escalation_reason},
                                     {"artifact", work_request.artifact},
                                     {"generation", task.value("generation", 0)},
                                     {"at", now}});
      task["state"] = target_label;
      task["pendingAdmission"] = false;
      task["claim"] = nullptr;
      supersede_pending_outbox(task, "escalation_requested", now);
      task["transitions"].push_back({{"from", previous_state},
                                     {"to", target_label},
                                     {"reason", "escalation_requested"},
                                     {"at", now}});
      break;
    }
    case WorkRequestType::Child:
    case WorkRequestType::Split: {
      task["outbox"].push_back({{"id", "outbox-" + work_request.id},
                                {"kind", type_value},
                                {"requestId", work_request.id},
                                {"requester", work_request.requester_agent},
                                {"requestedRole", work_request.requested_role},
                                {"stage", work_request.requested_stage},
                                {"status", "pending"},
                                {"attempts", 0},
                                {"children", child_specs},
                                {"generation", task.value("generation", 0)},
                                {"artifact", work_request.artifact},
                                {"createdAt", now}});
      task["transitions"].push_back(
          {{"from", previous_state},
           {"to", previous_state},
           {"reason", *type == WorkRequestType::Split ? "split_requested" : "child_requested"},
           {"at", now}});
      break;
    }
  }
  task["updatedAt"] = now;
  task["workRequestRecords"][request_id] = {{"id", request_id},
                                            {"type", type_value},
                                            {"repository", work_request.repository},
                                            {"issue", work_request.issue},
                                            {"parentTask", work_request.parent_task},
                                            {"attemptGeneration", work_request.attempt_generation},
                                            {"requester", work_request.requester_agent},
                                            {"requesterRole", work_request.requester_role},
                                            {"requesterSession", work_request.requester_session},
                                            {"requesterWorker", work_request.requester_worker},
                                            {"requestedStage", work_request.requested_stage},
                                            {"requestedRole", work_request.requested_role},
                                            {"scope", work_request.scope},
                                            {"requestedBudget", work_request.requested_budget},
                                            {"artifact", work_request.artifact},
                                            {"findingsRef", work_request.findings_ref},
                                            {"clarificationId", work_request.clarification_id},
                                            {"children", child_specs},
                                            {"causationId", work_request.causation_id},
                                            {"correlationId", work_request.correlation_id},
                                            {"at", now}};
  const json stored_result = projection(task);
  task["requests"][request_id] = stored_result;
  auto response = persist_update(store_, id, task);
  if (response.status != 200) return response;
  FactoryResponse created{201, stored_result};
  // Project labels when the state or pause flag changed so routing follows GitHub.
  if (task.value("state", std::string{}) != previous_state ||
      task.value("paused", false) != previous_paused)
    response = finalize_label_projection_(id, task, std::move(created));
  else
    response = std::move(created);
  if (is_child_request) return dispatch_outbox_(id, task, std::move(response));
  return response;
}

FactoryResponse FactoryService::ask_clarification(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string scope_revision, question_text, requested_id;
  if (!read_optional_string(request, "scopeRevision", &scope_revision) ||
      !valid_identifier(scope_revision))
    return failure(400, "missing_scope_revision");
  if (!read_optional_string(request, "question", &question_text))
    return failure(400, "invalid_question");
  if (question_text.empty()) return failure(400, "missing_question");
  if (!valid_clarification_question(question_text)) return failure(400, "invalid_question");
  if (request.contains("options")) {
    if (!request["options"].is_array() || request["options"].size() > kMaxClarificationOptions)
      return failure(400, "invalid_options");
    for (const auto& option : request["options"]) {
      if (!valid_clarification_option(option)) return failure(400, "invalid_options");
    }
  }
  if (!read_optional_string(request, "questionId", &requested_id))
    return failure(400, "invalid_question_id");
  if (!requested_id.empty() && !valid_identifier(requested_id))
    return failure(400, "invalid_question_id");

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  json options = request.contains("options") ? request["options"] : json::array();
  if (task["pendingQuestion"].is_object()) {
    const auto& pending = task["pendingQuestion"];
    if (pending.value("scopeRevision", "") != scope_revision)
      return failure(409, "clarification_pending");
    const auto pending_options = pending.contains("options") && pending["options"].is_array()
                                     ? pending["options"]
                                     : json::array();
    if ((!requested_id.empty() && pending.value("questionId", "") != requested_id) ||
        pending.value("question", "") != question_text || pending_options != options)
      return failure(409, "clarification_conflict");
    return publish_clarification_question_(id, task, {200, projection(task)});
  }
  if (!requested_id.empty() && task.contains("questions") && task["questions"].is_array()) {
    for (const auto& prior : task["questions"]) {
      if (prior.is_object() && prior.value("questionId", "") == requested_id)
        return failure(409, "clarification_conflict");
    }
  }
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null() || task.value("paused", false)) return failure(409, "claim_inactive");
  if (const char* lease_error = claim_lease_error(task, request, epoch_seconds_now()))
    return failure(409, lease_error);

  const auto now = now_iso8601();
  const std::string question_id = requested_id.empty() ? "Q-" + generate_uuid() : requested_id;
  task["pendingQuestion"] = {{"questionId", question_id},
                             {"scopeRevision", scope_revision},
                             {"savedState", task.value("state", "")},
                             {"artifact", task.value("artifact", "")},
                             {"question", question_text},
                             {"options", options},
                             {"askedAt", now},
                             {"publication", {{"status", "pending"}, {"attempts", 0}}}};
  task["paused"] = true;
  task["pendingAdmission"] = false;
  task["claim"] = nullptr;
  supersede_pending_outbox(task, "clarification_asked", now);
  task["transitions"].push_back({{"from", task["state"]},
                                 {"to", task["state"]},
                                 {"reason", "clarification_asked"},
                                 {"at", now}});
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status != 200) return response;
  response.status = 201;
  response = finalize_label_projection_(id, task, std::move(response));
  return publish_clarification_question_(id, task, std::move(response));
}

FactoryResponse FactoryService::answer_clarification(const std::string& id,
                                                     const std::string& question_id,
                                                     const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string scope_revision;
  if (!read_optional_string(request, "scopeRevision", &scope_revision) ||
      !valid_identifier(scope_revision))
    return failure(400, "missing_scope_revision");
  if (!request.contains("responder") || !request["responder"].is_string())
    return failure(400, "missing_responder");
  const auto responder = request["responder"].get<std::string>();
  if (!valid_identifier(responder)) return failure(400, "invalid_responder");
  bool changes = false;
  if (request.contains("changesRequirements")) {
    if (!request["changesRequirements"].is_boolean())
      return failure(400, "invalid_changes_requirements");
    changes = request["changesRequirements"].get<bool>();
  }
  std::string answer_text;
  if (request.contains("answer")) {
    if (!request["answer"].is_string()) return failure(400, "invalid_answer");
    answer_text = request["answer"].get<std::string>();
    if (!valid_clarification_answer_text(answer_text)) return failure(400, "invalid_answer");
  }

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("completed", false) || task.value("canceled", false))
    return failure(409, "task_ineligible");
  auto replay_recorded_answer = [&]() -> std::optional<FactoryResponse> {
    if (!task.contains("questions") || !task["questions"].is_array()) return std::nullopt;
    for (auto it = task["questions"].rbegin(); it != task["questions"].rend(); ++it) {
      if (!it->is_object() || it->value("questionId", "") != question_id) continue;
      if (it->value("superseded", false)) return failure(409, "question_not_pending");
      const auto answer =
          it->contains("answer") && (*it)["answer"].is_object() ? (*it)["answer"] : json::object();
      if (answer.value("scopeRevision", "") != scope_revision ||
          answer.value("changesRequirements", false) != changes ||
          answer.value("responder", "") != responder || answer.value("text", "") != answer_text)
        return failure(409, "question_not_pending");
      return FactoryResponse{200, projection(task)};
    }
    return std::nullopt;
  };
  if (task["pendingQuestion"].is_object() &&
      task["pendingQuestion"].value("questionId", "") != question_id) {
    if (auto replay = replay_recorded_answer()) return *replay;
  }
  if (!task["pendingQuestion"].is_object()) {
    if (auto replay = replay_recorded_answer()) return *replay;
    return failure(409, "question_not_pending");
  }
  const auto& pending = task["pendingQuestion"];
  const auto saved_state = parse_factory_state(pending.value("savedState", ""));
  if (!saved_state) return failure(409, "question_not_pending");
  if (!admission_for_state(*saved_state).has_value()) return failure(409, "task_ineligible");

  ClarificationState question_state;
  question_state.question_id = pending.value("questionId", "");
  question_state.question_scope_revision = pending.value("scopeRevision", "");
  question_state.saved_state = *saved_state;
  ClarificationAnswer answer{question_id, scope_revision, changes};
  ClarificationAnswerError error = ClarificationAnswerError::None;
  const auto outcome = resolve_clarification_answer(question_state, answer, &error);
  if (!outcome) {
    switch (error) {
      case ClarificationAnswerError::UnknownQuestion:
        return failure(404, "unknown_question");
      case ClarificationAnswerError::ScopeMismatch:
        return failure(409, "scope_mismatch");
      case ClarificationAnswerError::QuestionNotPending:
      case ClarificationAnswerError::None:
        return failure(409, "question_not_pending");
    }
  }

  FactoryIssueReadback issue_readback;
  try {
    issue_readback = store_.github_client()->factory_issue_readback(
        task.value("repository", std::string{}), task.value("issue", 0));
  } catch (const std::exception&) {
    return failure(503, "factory_issue_unavailable");
  }
  const auto eligibility = evaluate_factory_issue_eligibility(
      issue_readback, task.value("repository", std::string{}), *saved_state,
      config_.factory_assignee, config_.allowed_repositories);
  if (!eligibility.eligible)
    return {409, {{"error", "clarification_issue_ineligible"}, {"reasons", eligibility.reasons}}};

  const auto now = now_iso8601();
  const auto previous_state = task.value("state", std::string{});
  json history = pending;
  history["answer"] = {{"scopeRevision", scope_revision},
                       {"changesRequirements", changes},
                       {"responder", responder},
                       {"text", answer_text},
                       {"answeredAt", now}};
  history["outcome"] = outcome->resume ? "resumed" : "rerouted_to_research";
  if (outcome->reroute_to_research && task["questions"].is_array()) {
    for (auto& prior : task["questions"]) {
      if (!prior.is_object() || prior.value("superseded", false)) continue;
      prior["superseded"] = true;
      prior["supersededAt"] = now;
      prior["supersededBy"] = question_id;
    }
  }
  task["questions"].push_back(history);
  task["pendingQuestion"] = nullptr;
  task["paused"] = false;
  if (outcome->reroute_to_research) {
    if (outcome->invalidate_research) task["approvals"]["research"] = false;
    if (outcome->invalidate_plan) task["approvals"]["plan"] = false;
    if (outcome->invalidate_implementation) task["approvals"]["implementation"] = false;
    task["state"] = factory_state_label(outcome->next_state);
    task["transitions"].push_back({{"from", previous_state},
                                   {"to", task["state"]},
                                   {"reason", "clarification_requirements_changed"},
                                   {"at", now}});
  } else {
    task["transitions"].push_back({{"from", previous_state},
                                   {"to", task["state"]},
                                   {"reason", "clarification_resumed"},
                                   {"at", now}});
  }
  task["pendingAdmission"] = true;
  task["claim"] = nullptr;
  supersede_pending_outbox(task, "clarification_answered", now);
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status == 200) return finalize_label_projection_(id, task, std::move(response));
  return response;
}

FactoryResponse FactoryService::claim_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  if (!request.contains("generation") || !request["generation"].is_number_integer())
    return failure(400, "missing_generation");
  const int generation = request["generation"].get<int>();
  std::string role, agent_id, worker_id, session_id;
  if (!read_optional_string(request, "role", &role)) return failure(400, "missing_role");
  if (role.empty()) return failure(400, "missing_role");
  if (!read_optional_string(request, "agentId", &agent_id) ||
      !read_optional_string(request, "workerId", &worker_id) ||
      !read_optional_string(request, "sessionId", &session_id))
    return failure(400, "missing_claim_identity");
  if (!valid_identifier(agent_id) || !valid_identifier(worker_id) || !valid_identifier(session_id))
    return failure(400, "missing_claim_identity");
  int lease_seconds = 300;
  if (request.contains("leaseSeconds")) {
    if (!request["leaseSeconds"].is_number_integer()) return failure(400, "invalid_lease_seconds");
    lease_seconds = request["leaseSeconds"].get<int>();
  }
  if (lease_seconds < 1 || lease_seconds > 3600) return failure(400, "invalid_lease_seconds");

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null()) return failure(409, "claim_inactive");
  if (task.value("generation", 0) != generation ||
      task["claim"].value("generation", 0) != generation)
    return failure(409, "stale_generation");
  if (task["claim"].value("role", "") != role) return failure(409, "role_mismatch");
  if (!label_projection_applied(task)) return failure(409, "label_projection_pending");
  if (!admission_dispatched_for_generation(task, generation))
    return failure(409, "admission_not_dispatched");

  const auto now_epoch = epoch_seconds_now();
  auto& claim = task["claim"];
  const auto existing_lease = claim.value("leaseId", std::string{});
  if (!existing_lease.empty() && claim.value("leaseExpiresAtEpoch", int64_t{0}) > now_epoch) {
    const bool same_identity = claim.value("agentId", "") == agent_id &&
                               claim.value("workerId", "") == worker_id &&
                               claim.value("sessionId", "") == session_id;
    if (!same_identity) return failure(409, "claim_leased");
    return {200, projection(task)};
  }

  const auto now = now_iso8601();
  const auto lease_id = "lease-" + generate_uuid();
  const auto expires_epoch = now_epoch + lease_seconds;
  claim["agentId"] = agent_id;
  claim["workerId"] = worker_id;
  claim["sessionId"] = session_id;
  claim["leaseId"] = lease_id;
  claim["leaseSeconds"] = lease_seconds;
  claim["claimedAt"] = now;
  claim["heartbeatAt"] = now;
  claim["leaseExpiresAtEpoch"] = expires_epoch;
  claim["leaseExpiresAt"] = iso8601_from_epoch(expires_epoch);
  task["updatedAt"] = now;
  task["transitions"].push_back(
      {{"from", task["state"]},
       {"to", task["state"]},
       {"reason", existing_lease.empty() ? "worker_claimed" : "worker_claimed_after_expiry"},
       {"at", now}});
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::heartbeat_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  if (!request.contains("generation") || !request["generation"].is_number_integer())
    return failure(400, "missing_generation");
  const int generation = request["generation"].get<int>();
  std::string lease_id;
  if (!read_optional_string(request, "leaseId", &lease_id) || lease_id.empty())
    return failure(400, "missing_lease_id");

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null()) return failure(409, "claim_inactive");
  if (task.value("generation", 0) != generation ||
      task["claim"].value("generation", 0) != generation)
    return failure(409, "stale_generation");
  if (task["claim"].value("leaseId", "") != lease_id) return failure(409, "claim_lease_mismatch");
  if (request.contains("workerId") &&
      (!request["workerId"].is_string() ||
       request["workerId"].get<std::string>() != task["claim"].value("workerId", "")))
    return failure(409, "claim_owner_mismatch");
  const auto now_epoch = epoch_seconds_now();
  if (task["claim"].value("leaseExpiresAtEpoch", int64_t{0}) <= now_epoch)
    return failure(409, "claim_expired");

  const int lease_seconds = task["claim"].value("leaseSeconds", 300);
  const auto now = now_iso8601();
  const auto expires_epoch = now_epoch + lease_seconds;
  task["claim"]["heartbeatAt"] = now;
  task["claim"]["leaseExpiresAtEpoch"] = expires_epoch;
  task["claim"]["leaseExpiresAt"] = iso8601_from_epoch(expires_epoch);
  task["updatedAt"] = now;
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::release_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  if (!request.contains("generation") || !request["generation"].is_number_integer())
    return failure(400, "missing_generation");
  const int generation = request["generation"].get<int>();
  std::string lease_id;
  if (!read_optional_string(request, "leaseId", &lease_id) || lease_id.empty())
    return failure(400, "missing_lease_id");

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null()) return failure(409, "claim_inactive");
  if (task.value("generation", 0) != generation ||
      task["claim"].value("generation", 0) != generation)
    return failure(409, "stale_generation");
  if (task["claim"].value("leaseId", "") != lease_id) return failure(409, "claim_lease_mismatch");
  if (request.contains("workerId") &&
      (!request["workerId"].is_string() ||
       request["workerId"].get<std::string>() != task["claim"].value("workerId", "")))
    return failure(409, "claim_owner_mismatch");
  const auto now_epoch = epoch_seconds_now();
  if (task["claim"].value("leaseExpiresAtEpoch", int64_t{0}) <= now_epoch)
    return failure(409, "claim_expired");

  const auto now = now_iso8601();
  task["claim"].erase("agentId");
  task["claim"].erase("workerId");
  task["claim"].erase("sessionId");
  task["claim"].erase("leaseId");
  task["claim"].erase("leaseSeconds");
  task["claim"].erase("claimedAt");
  task["claim"].erase("heartbeatAt");
  task["claim"].erase("leaseExpiresAtEpoch");
  task["claim"].erase("leaseExpiresAt");
  task["claim"]["releasedAt"] = now;
  if (request.contains("reason") && request["reason"].is_string())
    task["claim"]["releasedReason"] = request["reason"].get<std::string>();
  task["transitions"].push_back(
      {{"from", task["state"]}, {"to", task["state"]}, {"reason", "worker_released"}, {"at", now}});
  task["updatedAt"] = now;
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::pause_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string reason;
  if (request.contains("reason")) {
    if (!request["reason"].is_string() ||
        !valid_control_reason(request["reason"].get<std::string>()))
      return failure(400, "invalid_reason");
    reason = request["reason"].get<std::string>();
  }

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("completed", false) || task.value("canceled", false))
    return failure(409, "task_ineligible");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return {200, projection(task)};
  const auto state = parse_factory_state(task.value("state", std::string{}));
  if (!state || !admission_for_state(*state)) return failure(409, "task_ineligible");

  const auto now = now_iso8601();
  const auto state_label = task.value("state", std::string{});
  task["operatorPaused"] = true;
  task["operatorPause"] = {{"reason", reason}, {"pausedAt", now}};
  task["pendingAdmission"] = false;
  task["claim"] = nullptr;
  supersede_pending_outbox(task, "operator_paused", now);
  task["transitions"].push_back(
      {{"from", state_label}, {"to", state_label}, {"reason", "operator_paused"}, {"at", now}});
  task["updatedAt"] = now;
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::resume_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("completed", false) || task.value("canceled", false))
    return failure(409, "task_ineligible");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (!task.value("operatorPaused", false)) return {200, projection(task)};
  const auto state = parse_factory_state(task.value("state", std::string{}));
  if (!state || !admission_for_state(*state)) return failure(409, "task_ineligible");

  const auto now = now_iso8601();
  const auto state_label = task.value("state", std::string{});
  task["operatorPaused"] = false;
  task["operatorPause"] = nullptr;
  task["pendingAdmission"] = true;
  task["claim"] = nullptr;
  supersede_pending_outbox(task, "operator_resumed", now);
  task["transitions"].push_back(
      {{"from", state_label}, {"to", state_label}, {"reason", "operator_resumed"}, {"at", now}});
  task["updatedAt"] = now;
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::retry_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("completed", false) || task.value("canceled", false))
    return failure(409, "task_ineligible");
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task.value("state", std::string{}) != factory_state_label(FactoryState::NeedsHuman))
    return failure(409, "retry_not_eligible");

  std::string stage;
  if (task.contains("escalations") && task["escalations"].is_array()) {
    for (auto it = task["escalations"].rbegin(); it != task["escalations"].rend(); ++it) {
      if (!it->is_object() || it->value("reason", "") != "remediation_budget_exhausted") continue;
      stage = it->value("stage", std::string{});
      break;
    }
  }
  const auto next_state = retry_state_for_stage(stage);
  if (!next_state) return failure(409, "retry_not_eligible");

  const auto now = now_iso8601();
  const auto previous_state = task.value("state", std::string{});
  const auto state_label = factory_state_label(*next_state);
  task["state"] = state_label;
  task["remediation"]["used"][stage] = 0;
  task["pendingAdmission"] = true;
  task["claim"] = nullptr;
  if (task.contains("escalations") && task["escalations"].is_array()) {
    for (auto it = task["escalations"].rbegin(); it != task["escalations"].rend(); ++it) {
      if (!it->is_object() || it->value("reason", "") != "remediation_budget_exhausted") continue;
      (*it)["retriedAt"] = now;
      break;
    }
  }
  supersede_pending_outbox(task, "operator_retry", now);
  task["transitions"].push_back(
      {{"from", previous_state}, {"to", state_label}, {"reason", "operator_retry"}, {"at", now}});
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status == 200) return finalize_label_projection_(id, task, std::move(response));
  return response;
}

FactoryResponse FactoryService::cancel_task(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string reason;
  if (request.contains("reason")) {
    if (!request["reason"].is_string() ||
        !valid_control_reason(request["reason"].get<std::string>()))
      return failure(400, "invalid_reason");
    reason = request["reason"].get<std::string>();
  }

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.value("completed", false)) return failure(409, "task_ineligible");
  if (task.value("canceled", false)) return {200, projection(task)};

  const auto now = now_iso8601();
  const auto previous_state = task.value("state", std::string{});
  if (task["pendingQuestion"].is_object()) {
    json history = task["pendingQuestion"];
    history["outcome"] = "cancelled";
    history["cancelledAt"] = now;
    task["questions"].push_back(history);
    task["pendingQuestion"] = nullptr;
  }
  task["state"] = factory_state_label(FactoryState::Skip);
  task["paused"] = false;
  task["operatorPaused"] = false;
  task["operatorPause"] = nullptr;
  task["pendingAdmission"] = false;
  task["claim"] = nullptr;
  task["canceled"] = true;
  task["canceledAt"] = now;
  if (!reason.empty()) task["cancelReason"] = reason;
  supersede_pending_outbox(task, "operator_cancelled", now);
  task["transitions"].push_back({{"from", previous_state},
                                 {"to", task["state"]},
                                 {"reason", "operator_cancelled"},
                                 {"at", now}});
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status == 200) return finalize_label_projection_(id, task, std::move(response));
  return response;
}

FactoryResponse FactoryService::record_merge_receipt(const std::string& id, const json& request) {
  if (!request.is_object()) return failure(400, "invalid_request");
  std::string merged_sha, pr_head;
  if (!read_optional_string(request, "mergedSha", &merged_sha) || !valid_commit_sha(merged_sha))
    return failure(400, "invalid_merged_sha");
  if (!read_optional_string(request, "prHead", &pr_head) || !valid_commit_sha(pr_head))
    return failure(400, "invalid_pr_head");
  if (!request.contains("generation") || !request["generation"].is_number_integer())
    return failure(400, "missing_generation");
  const int generation = request["generation"].get<int>();
  if (!request.contains("prNumber") || !request["prNumber"].is_number_integer() ||
      request["prNumber"].get<int>() <= 0)
    return failure(400, "invalid_pr_number");
  const int pr_number = request["prNumber"].get<int>();
  if (!request.contains("changedPaths") || !request["changedPaths"].is_array() ||
      request["changedPaths"].size() > 4096)
    return failure(400, "invalid_changed_paths");
  std::vector<std::string> paths;
  for (const auto& item : request["changedPaths"]) {
    if (!item.is_string() || item.get_ref<const std::string&>().size() > 4096)
      return failure(400, "invalid_changed_paths");
    paths.push_back(item.get<std::string>());
  }
  std::sort(paths.begin(), paths.end());
  paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  if (request.contains("modelEscalated") && !request["modelEscalated"].is_boolean())
    return failure(400, "invalid_model_escalated");
  if (request.contains("humanApproved") && !request["humanApproved"].is_boolean())
    return failure(400, "invalid_human_approved");
  const bool model_escalated = request.value("modelEscalated", false);
  const bool human_approved = request.value("humanApproved", false);
  const MergePolicyDecision request_policy = classify_merge_risk(paths, model_escalated);

  std::lock_guard<std::mutex> lk(mutex_);
  auto task = store_.get_factory_task(id);
  if (task.is_null()) return failure(404, "task_not_found");
  if (task.contains("mergeReceipt") && task["mergeReceipt"].is_object()) {
    const auto& existing = task["mergeReceipt"];
    const bool same_paths =
        !existing.contains("changedPaths") ||
        (existing["changedPaths"].is_array() && existing["changedPaths"] == json(paths));
    const bool same_model = !existing.contains("modelEscalated") ||
                            (existing["modelEscalated"].is_boolean() &&
                             existing["modelEscalated"].get<bool>() == model_escalated);
    const bool same_approval = !existing.contains("humanApproved") ||
                               (existing["humanApproved"].is_boolean() &&
                                existing["humanApproved"].get<bool>() == human_approved);
    if (existing.value("mergedSha", "") == merged_sha && existing.value("prHead", "") == pr_head &&
        existing.value("generation", 0) == generation &&
        existing.value("prNumber", 0) == pr_number && same_paths && same_model && same_approval)
      return {200, projection(task)};
    return failure(409, "merge_receipt_conflict");
  }
  if (task.value("paused", false)) return failure(409, "clarification_pending");
  if (task.value("operatorPaused", false)) return failure(409, "task_paused");
  if (task["claim"].is_null()) return failure(409, "claim_inactive");
  const auto& claim = task["claim"];
  if (task.value("generation", 0) != generation || claim.value("generation", 0) != generation)
    return failure(409, "stale_generation");
  if (claim.value("role", "") != "drive-green") return failure(409, "role_mismatch");
  if (const char* lease_error = claim_lease_error(task, request, epoch_seconds_now()))
    return failure(409, lease_error);
  if (task.value("state", "") != "state:implementation-go") return failure(409, "invalid_state");
  if (!task["approvals"].value("implementation", false))
    return failure(409, "implementation_approval_required");
  if (task.value("artifact", std::string{}) != pr_head ||
      task["artifacts"].value("headSha", std::string{}) != pr_head)
    return failure(409, "stale_pr_head");
  if (task.contains("prNumber") && task["prNumber"].is_number_integer() &&
      task["prNumber"].get<int>() != pr_number)
    return failure(409, "pr_number_mismatch");
  if (task.contains("mergePolicy") && task["mergePolicy"].is_object() &&
      task["mergePolicy"].value("autonomous", true) == false && !human_approved)
    return failure(409, "high_risk_merge_requires_human");
  if (!request_policy.autonomous && !human_approved)
    return failure(409, "high_risk_merge_requires_human");

  MergeGateReadback readback;
  try {
    readback = store_.github_client()->factory_merge_gate_readback(
        task.value("repository", std::string{}), pr_number, pr_head);
  } catch (const std::exception&) {
    return failure(503, "merge_gate_unavailable");
  }
  const auto gate = evaluate_merge_gate(readback, pr_head, merged_sha, config_.merge_identity,
                                        task.value("prBaseRef", std::string{}),
                                        task.value("prBaseSha", std::string{}));
  if (!gate.approved) return {409, {{"error", "merge_gate_denied"}, {"reasons", gate.reasons}}};

  // Classify the union of caller-supplied and GitHub-read-back paths, treating
  // submodule paths derived from head .gitmodules as repository-protected.
  std::vector<std::string> effective_paths = paths;
  effective_paths.insert(effective_paths.end(), readback.changed_paths.begin(),
                         readback.changed_paths.end());
  const MergePolicyDecision readback_policy =
      classify_merge_risk(effective_paths, model_escalated, readback.protected_paths);
  MergePolicyDecision policy = request_policy;
  policy.autonomous = request_policy.autonomous && readback_policy.autonomous;
  std::set<std::string> merged_reasons(request_policy.reasons.begin(),
                                       request_policy.reasons.end());
  merged_reasons.insert(readback_policy.reasons.begin(), readback_policy.reasons.end());
  policy.reasons.assign(merged_reasons.begin(), merged_reasons.end());
  if (!policy.autonomous && !human_approved) return failure(409, "high_risk_merge_requires_human");

  FactoryIssueReadback issue_readback;
  try {
    issue_readback = store_.github_client()->factory_issue_readback(
        task.value("repository", std::string{}), task.value("issue", 0));
  } catch (const std::exception&) {
    return failure(503, "merge_issue_unavailable");
  }
  if (issue_readback.state != "closed") return failure(409, "merge_issue_not_closed");

  const auto now = now_iso8601();
  task["prNumber"] = pr_number;
  task["mergePolicy"] = {{"autonomous", policy.autonomous},
                         {"reasons", policy.reasons},
                         {"modelEscalated", model_escalated}};
  task["mergeReceipt"] = {{"mergedSha", merged_sha},
                          {"prHead", pr_head},
                          {"prBaseRef", readback.base_ref},
                          {"prBaseSha", readback.base_sha},
                          {"prNumber", pr_number},
                          {"generation", generation},
                          {"changedPaths", paths},
                          {"modelEscalated", model_escalated},
                          {"humanApproved", human_approved},
                          {"issueClosed", true},
                          {"workerId", claim.value("workerId", std::string{})},
                          {"gate",
                           {{"requiredChecks", readback.required_checks},
                            {"requiredSignatures", readback.required_signatures},
                            {"signatureValid", readback.signature_valid},
                            {"unresolvedReviewThreads", readback.unresolved_review_threads},
                            {"requiresMergeQueue", readback.requires_merge_queue},
                            {"mergeQueueUsed", readback.merge_queue_used},
                            {"autoMergeEnabled", readback.auto_merge_enabled},
                            {"autoMergeActor", readback.auto_merge_actor},
                            {"requiredApprovingReviews", readback.required_approving_reviews},
                            {"approvingReviews", readback.approving_reviews}}},
                          {"recordedAt", now}};
  task["completed"] = true;
  task["completedAt"] = now;
  task["pendingAdmission"] = false;
  task["claim"] = nullptr;
  supersede_pending_outbox(task, "merge_receipt", now);
  task["transitions"].push_back(
      {{"from", task["state"]}, {"to", task["state"]}, {"reason", "merge_receipt"}, {"at", now}});
  task["updatedAt"] = now;
  return persist_update(store_, id, task);
}

FactoryResponse FactoryService::apply_pr_change_locked_(const std::string& id, json& task,
                                                        const std::string& new_head,
                                                        const std::string& new_base_ref,
                                                        const std::string& new_base_sha,
                                                        const std::string& source) {
  if (!valid_commit_sha(new_head)) return failure(400, "invalid_pr_head");
  if (!valid_pr_base_ref(new_base_ref)) return failure(400, "invalid_pr_base_ref");
  if (!valid_commit_sha(new_base_sha)) return failure(400, "invalid_pr_base_sha");
  if (task.value("completed", false) || task.value("canceled", false))
    return {200, {{"changed", false}, {"ignored", "inactive_task"}}};
  if (!task.contains("artifacts") || !task["artifacts"].is_object())
    return {200, {{"changed", false}, {"ignored", "missing_head_binding"}}};
  const auto bound = task["artifacts"].value("headSha", std::string{});
  if (bound.empty()) return {200, {{"changed", false}, {"ignored", "missing_head_binding"}}};
  const auto bound_base_ref = task.value("prBaseRef", std::string{});
  const auto bound_base_sha = task.value("prBaseSha", std::string{});
  const bool head_changed = bound != new_head;
  const bool base_changed = (!bound_base_ref.empty() && bound_base_ref != new_base_ref) ||
                            (!bound_base_sha.empty() && bound_base_sha != new_base_sha);
  const bool base_binding_incomplete = bound_base_ref.empty() || bound_base_sha.empty();
  if (!head_changed && !base_changed && !base_binding_incomplete)
    return {200, {{"changed", false}, {"ignored", "head_current"}}};
  if (!head_changed && !base_changed && base_binding_incomplete) {
    task["prBaseRef"] = new_base_ref;
    task["prBaseSha"] = new_base_sha;
    task["updatedAt"] = now_iso8601();
    auto response = persist_update(store_, id, task);
    if (response.status != 200) return response;
    response.status = 200;
    response.body = {{"changed", false}, {"ignored", "base_bound"}};
    return response;
  }
  if (task.value("artifact", std::string{}) != bound)
    return {200, {{"changed", false}, {"ignored", "head_not_current_artifact"}}};

  const auto now = now_iso8601();
  const auto previous_state = task.value("state", std::string{});
  const std::string reason = head_changed ? "pr_head_changed" : "pr_base_changed";
  if (head_changed) {
    task["artifacts"]["headSha"] = new_head;
    task["artifact"] = new_head;
    if (!task.contains("artifactHistory") || !task["artifactHistory"].is_array())
      task["artifactHistory"] = json::array();
    task["artifactHistory"].push_back({{"artifactKind", "pr-head"},
                                       {"artifact", new_head},
                                       {"generation", task.value("generation", 0)},
                                       {"reason", reason},
                                       {"source", source},
                                       {"at", now}});
  }
  task["prBaseRef"] = new_base_ref;
  task["prBaseSha"] = new_base_sha;
  task["approvals"]["implementation"] = false;

  const bool clarification_paused = task.value("paused", false);
  const bool operator_paused = task.value("operatorPaused", false);
  const bool paused = clarification_paused || operator_paused;
  std::string target_state = previous_state;
  bool state_changed = false;
  if (previous_state == "state:implementation-go") {
    target_state = "state:plan-go";
    state_changed = true;
    if (clarification_paused && task["pendingQuestion"].is_object())
      task["pendingQuestion"]["savedState"] = target_state;
  }
  task["state"] = target_state;
  if (!paused &&
      (previous_state == "state:implementation-go" || previous_state == "state:plan-go" ||
       previous_state == "state:implementation-no-go")) {
    task["claim"] = nullptr;
    task["pendingAdmission"] = true;
    supersede_pending_outbox(task, reason, now);
  } else if (paused) {
    task["claim"] = nullptr;
  }
  if (!task.contains("transitions") || !task["transitions"].is_array())
    task["transitions"] = json::array();
  json transition = {{"from", previous_state},
                     {"to", target_state},
                     {"reason", reason},
                     {"source", source},
                     {"at", now}};
  if (base_changed) {
    transition["baseRef"] = new_base_ref;
    transition["baseSha"] = new_base_sha;
  }
  task["transitions"].push_back(std::move(transition));
  task["updatedAt"] = now;
  auto response = persist_update(store_, id, task);
  if (response.status != 200) return response;
  if (state_changed) response = finalize_label_projection_(id, task, std::move(response));
  response.body["changed"] = true;
  response.body["prHead"] = new_head;
  response.body["prBaseRef"] = new_base_ref;
  response.body["prBaseSha"] = new_base_sha;
  if (base_changed) response.body["baseChanged"] = true;
  return response;
}

FactoryResponse FactoryService::handle_github_pull_request_event(const json& payload) {
  const auto event = normalize_factory_pull_request_event(payload);
  if (!event) return {200, {{"ignored", "unsupported_event"}}};
  if (config_.allowed_repositories.empty() ||
      std::find(config_.allowed_repositories.begin(), config_.allowed_repositories.end(),
                event->repository) == config_.allowed_repositories.end())
    return {200, {{"ignored", "repository_not_allowed"}}};

  std::lock_guard<std::mutex> lk(mutex_);
  try {
    auto listed = store_.list_factory_tasks();
    int matched = 0;
    int invalidated = 0;
    int ignored = 0;
    for (auto& task : listed["tasks"]) {
      if (!task.is_object() || task.value("repository", std::string{}) != event->repository)
        continue;
      if (!task.contains("prNumber") || !task["prNumber"].is_number_integer() ||
          task["prNumber"].get<int>() != event->pull_request)
        continue;
      ++matched;
      const auto id = task.value("id", std::string{});
      if (id.empty()) {
        ++ignored;
        continue;
      }
      const auto result = apply_pr_change_locked_(id, task, event->head_sha, event->base_ref,
                                                  event->base_sha, "webhook");
      if (result.status != 200) return result;
      if (result.body.value("changed", false))
        ++invalidated;
      else
        ++ignored;
    }
    return {200,
            {{"repository", event->repository},
             {"prNumber", event->pull_request},
             {"headSha", event->head_sha},
             {"baseRef", event->base_ref},
             {"baseSha", event->base_sha},
             {"matched", matched},
             {"invalidated", invalidated},
             {"ignored", ignored}}};
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
}

FactoryResponse FactoryService::handle_github_issue_comment_event(const json& payload) {
  const auto event = normalize_factory_issue_comment_event(payload);
  if (!event) return {200, {{"ignored", "unsupported_event"}}};
  if (config_.allowed_repositories.empty() ||
      std::find(config_.allowed_repositories.begin(), config_.allowed_repositories.end(),
                event->repository) == config_.allowed_repositories.end())
    return {200, {{"ignored", "repository_not_allowed"}}};
  if (event->body.find("<!-- agamemnon-factory-question:") != std::string::npos)
    return {200, {{"ignored", "factory_question_comment"}}};
  if (!config_.factory_assignee.empty() && event->author_login == config_.factory_assignee)
    return {200, {{"ignored", "responder_not_authorized"}}};
  if (!authorized_github_responder(event->author_association))
    return {200, {{"ignored", "responder_not_authorized"}}};
  const auto parsed = parse_factory_clarification_answer_comment(event->body);
  if (!parsed) {
    if (event->body.find("### Factory clarification answer") != std::string::npos)
      return {200, {{"ignored", "malformed_answer"}}};
    return {200, {{"ignored", "unsupported_event"}}};
  }
  std::string task_id;
  try {
    const auto task = store_.find_factory_task(event->repository, event->issue);
    if (!task.has_value()) return {200, {{"ignored", "task_not_found"}}};
    task_id = task->value("id", std::string{});
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
  if (task_id.empty()) return failure(503, "factory_persistence_uncertain");
  const auto result = answer_clarification(task_id, parsed->question_id,
                                           {{"scopeRevision", parsed->scope_revision},
                                            {"changesRequirements", parsed->changes_requirements},
                                            {"responder", event->author_login},
                                            {"answer", parsed->answer}});
  if (result.status == 200)
    return {200,
            {{"taskId", task_id},
             {"questionId", parsed->question_id},
             {"answered", true},
             {"state", result.body.value("state", std::string{})}}};
  if (result.status >= 500) return result;
  json body = {{"ignored", "answer_rejected"},
               {"taskId", task_id},
               {"questionId", parsed->question_id},
               {"status", result.status}};
  if (result.body.is_object() && result.body.contains("error"))
    body["error"] = result.body["error"];
  if (result.body.is_object() && result.body.contains("reasons"))
    body["reasons"] = result.body["reasons"];
  return {200, std::move(body)};
}

FactoryResponse FactoryService::reconcile_pull_requests() {
  std::lock_guard<std::mutex> lk(mutex_);
  int checked = 0;
  int invalidated = 0;
  int current = 0;
  try {
    auto listed = store_.list_factory_tasks();
    for (auto& task : listed["tasks"]) {
      if (!task.is_object() || task.value("completed", false) || task.value("canceled", false))
        continue;
      if (!task.contains("prNumber") || !task["prNumber"].is_number_integer()) continue;
      const int pr_number = task["prNumber"].get<int>();
      if (pr_number <= 0) continue;
      if (!task.contains("artifacts") || !task["artifacts"].is_object()) continue;
      const auto bound = task["artifacts"].value("headSha", std::string{});
      if (bound.empty() || task.value("artifact", std::string{}) != bound) continue;
      ++checked;
      FactoryPullRequestHead readback;
      try {
        readback = store_.github_client()->factory_pull_request_head(
            task.value("repository", std::string{}), pr_number);
      } catch (const std::exception&) {
        return failure(503, "factory_pull_request_unavailable");
      }
      if (readback.number != pr_number || !valid_commit_sha(readback.head_sha) ||
          !valid_pr_base_ref(readback.base_ref) || !valid_commit_sha(readback.base_sha))
        return failure(503, "factory_pull_request_unavailable");
      const auto bound_base_ref = task.value("prBaseRef", std::string{});
      const auto bound_base_sha = task.value("prBaseSha", std::string{});
      if (readback.head_sha == bound && readback.base_ref == bound_base_ref &&
          readback.base_sha == bound_base_sha) {
        ++current;
        continue;
      }
      const auto id = task.value("id", std::string{});
      if (id.empty()) return failure(503, "factory_persistence_uncertain");
      const auto result = apply_pr_change_locked_(id, task, readback.head_sha, readback.base_ref,
                                                  readback.base_sha, "reconcile");
      if (result.status != 200) return result;
      if (result.body.value("changed", false))
        ++invalidated;
      else
        ++current;
    }
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
  return {200, {{"checked", checked}, {"invalidated", invalidated}, {"current", current}}};
}

FactoryResponse FactoryService::handle_github_issue_event(const json& payload) {
  const auto event = normalize_factory_issue_event(payload);
  if (!event) return {200, {{"ignored", "unsupported_event"}}};
  if (config_.allowed_repositories.empty() ||
      std::find(config_.allowed_repositories.begin(), config_.allowed_repositories.end(),
                event->repository) == config_.allowed_repositories.end())
    return {200, {{"ignored", "repository_not_allowed"}}};
  if (config_.factory_assignee.empty() ||
      std::find(event->assignees.begin(), event->assignees.end(), config_.factory_assignee) ==
          event->assignees.end())
    return {200, {{"ignored", "not_assigned_to_factory"}}};
  if (event->action == "closed") return {200, {{"ignored", "closed"}}};

  LabelSetError label_error = LabelSetError::None;
  const auto parsed = parse_factory_labels(event->labels, &label_error);
  if (!parsed) {
    switch (label_error) {
      case LabelSetError::MissingState:
        return {422, {{"error", "missing_state_label"}}};
      case LabelSetError::DuplicateState:
        return {422, {{"error", "duplicate_state_label"}}};
      case LabelSetError::UnknownState:
        return {422, {{"error", "unknown_state_label"}}};
      default:
        return {422, {{"error", "invalid_labels"}}};
    }
  }

  if (const auto existing = store_.find_factory_task(event->repository, event->issue);
      existing.has_value()) {
    const auto existing_state = existing->value("state", std::string{});
    const bool paused = existing->value("paused", false);
    const auto expected_state = factory_state_label(parsed->state);
    if (existing_state == expected_state && paused == parsed->clarification)
      return {200,
              {{"taskId", existing->value("id", std::string{})}, {"ignored", "already_current"}}};
    return {200,
            {{"taskId", existing->value("id", std::string{})},
             {"ignored", "label_drift"},
             {"taskState", existing_state}}};
  }
  if (parsed->state != FactoryState::NeedsResearch && parsed->state != FactoryState::NeedsPlan)
    return {409, {{"error", "ineligible_state"}}};

  const auto created = create_task(
      {{"repository", event->repository}, {"issue", event->issue}, {"labels", event->labels}});
  if (created.status != 201 && created.status != 200) return created;
  const std::string id = created.body.value("id", "");
  if (id.empty()) return {503, {{"error", "factory_persistence_uncertain"}}};
  const auto admitted = admit(id, json::object());
  if (admitted.status == 200)
    return {200,
            {{"taskId", id},
             {"admitted", true},
             {"state", admitted.body.value("state", std::string{})},
             {"labelProjection", admitted.body.value("labelProjection", json::object())}}};
  if (admitted.status == 409 && admitted.body.value("error", "") == "already_admitted")
    return {200, {{"taskId", id}, {"admitted", true}}};
  return admitted;
}

FactoryResponse FactoryService::reconcile_intake() {
  int repositories = 0;
  int checked = 0;
  int admitted = 0;
  int ignored = 0;
  for (const auto& repository : config_.allowed_repositories) {
    std::vector<FactoryIntakeIssue> issues;
    try {
      issues = store_.github_client()->list_factory_issues(repository);
    } catch (const std::exception&) {
      return failure(503, "factory_intake_unavailable");
    }
    ++repositories;
    for (const auto& issue : issues) {
      ++checked;
      const std::string action = issue.state == "closed" ? "closed" : "opened";
      json payload = {{"action", action},
                      {"repository", {{"full_name", repository}}},
                      {"issue", {{"number", issue.issue}, {"state", issue.state}}}};
      json labels = json::array();
      for (const auto& label : issue.labels) labels.push_back({{"name", label}});
      payload["issue"]["labels"] = std::move(labels);
      json assignees = json::array();
      for (const auto& assignee : issue.assignees) assignees.push_back({{"login", assignee}});
      payload["issue"]["assignees"] = std::move(assignees);
      const auto result = handle_github_issue_event(payload);
      if (result.status == 200 && result.body.value("admitted", false))
        ++admitted;
      else if (result.status == 200 && result.body.contains("ignored"))
        ++ignored;
      else if (result.status != 200)
        ++ignored;
    }
  }
  return {200,
          {{"repositories", repositories},
           {"checked", checked},
           {"admitted", admitted},
           {"ignored", ignored}}};
}

FactoryResponse FactoryService::reconcile_labels() {
  std::lock_guard<std::mutex> lk(mutex_);
  int checked = 0;
  int applied = 0;
  int pending = 0;
  try {
    auto listed = store_.list_factory_tasks();
    for (auto task : listed["tasks"]) {
      ++checked;
      const auto id = task.value("id", std::string{});
      const auto state_label = task.value("state", std::string{});
      const bool clarification = task.value("paused", false);
      const bool already_applied =
          task.contains("labelProjection") && task["labelProjection"].is_object() &&
          task["labelProjection"].value("status", "") == "applied" &&
          task["labelProjection"].value("state", "") == state_label &&
          task["labelProjection"].value("clarification", false) == clarification;
      if (already_applied) {
        ++applied;
      } else {
        const auto result = finalize_label_projection_(id, task, {200, projection(task)});
        if (result.body.contains("labelProjection") &&
            result.body["labelProjection"].value("status", "") == "applied")
          ++applied;
        else
          ++pending;
      }
      const auto dispatched = dispatch_outbox_(id, task, {200, projection(task)});
      if (dispatched.status != 200) return dispatched;
    }
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
  return {200, {{"checked", checked}, {"applied", applied}, {"pending", pending}}};
}

FactoryResponse FactoryService::reconcile_clarifications() {
  std::lock_guard<std::mutex> lk(mutex_);
  int checked = 0;
  int published = 0;
  int pending = 0;
  try {
    auto listed = store_.list_factory_tasks();
    for (auto task : listed["tasks"]) {
      if (!task.contains("pendingQuestion") || !task["pendingQuestion"].is_object()) continue;
      ++checked;
      const auto id = task.value("id", std::string{});
      const auto result = publish_clarification_question_(id, task, {200, projection(task)});
      if (result.status != 200) return result;
      const bool is_published =
          result.body.contains("pendingQuestion") && result.body["pendingQuestion"].is_object() &&
          result.body["pendingQuestion"].contains("publication") &&
          result.body["pendingQuestion"]["publication"].is_object() &&
          result.body["pendingQuestion"]["publication"].value("status", "") == "published";
      if (is_published)
        ++published;
      else
        ++pending;
    }
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
  return {200, {{"checked", checked}, {"published", published}, {"pending", pending}}};
}

FactoryResponse FactoryService::reconcile_admissions() {
  std::lock_guard<std::mutex> lk(mutex_);
  int checked = 0;
  int admitted_count = 0;
  int pending = 0;
  try {
    auto listed = store_.list_factory_tasks();
    for (auto task : listed["tasks"]) {
      ++checked;
      if (!task.value("pendingAdmission", false) || task.value("paused", false) ||
          task.value("operatorPaused", false))
        continue;
      if (!label_projection_applied(task)) {
        ++pending;
        continue;
      }
      const auto state = parse_factory_state(task.value("state", ""));
      if (!state || !admission_for_state(*state)) continue;
      const auto id = task.value("id", std::string{});
      const auto result = admit_locked_(id, task);
      if (result.status == 200) {
        ++admitted_count;
      } else if (result.status != 409) {
        return result;
      }
    }
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
  return {200, {{"checked", checked}, {"admitted", admitted_count}, {"pending", pending}}};
}

FactoryResponse FactoryService::reconcile_outbox() {
  std::lock_guard<std::mutex> lk(mutex_);
  int checked = 0;
  int dispatched_count = 0;
  int pending = 0;
  try {
    auto listed = store_.list_factory_tasks();
    for (auto task : listed["tasks"]) {
      ++checked;
      const auto id = task.value("id", std::string{});
      int before = 0;
      if (task.contains("outbox") && task["outbox"].is_array()) {
        for (const auto& entry : task["outbox"])
          if (entry.is_object() && entry.value("status", "") == "dispatched") ++before;
      }
      const auto result = dispatch_outbox_(id, task, {200, projection(task)});
      if (result.status != 200) return result;
      int after = 0;
      if (task.contains("outbox") && task["outbox"].is_array()) {
        for (const auto& entry : task["outbox"])
          if (entry.is_object() && entry.value("status", "") == "dispatched") ++after;
      }
      if (after > before) dispatched_count += after - before;
      pending += pending_outbox_count(task);
    }
  } catch (const std::exception&) {
    return failure(503, "factory_unavailable");
  }
  return {200, {{"checked", checked}, {"dispatched", dispatched_count}, {"pending", pending}}};
}

void register_factory_routes(httplib::Server& server, std::shared_ptr<FactoryService> service) {
  // Shared JSON reply helper stamps the API version header on every response.
  auto reply = [](httplib::Response& response, int status, const json& body) {
    response.status = status;
    response.set_header("X-API-Version", std::string(kVersion));
    response.set_content(body.dump(), "application/json");
  };
  // Missing bodies parse as an empty object; malformed JSON returns nullopt.
  auto parse_body = [](const httplib::Request& request) -> std::optional<json> {
    if (request.body.empty()) return json::object();
    try {
      return json::parse(request.body);
    } catch (const std::exception&) {
      return std::nullopt;
    }
  };

  // Task creation returns the stored task plus admission state.
  server.Post("/v1/factory/tasks", [service, reply, parse_body](const httplib::Request& request,
                                                                httplib::Response& response) {
    if (!service) {
      reply(response, 503, {{"error", "factory_unavailable"}});
      return;
    }
    const auto body = parse_body(request);
    if (!body) {
      reply(response, 400, {{"error", "invalid_json"}});
      return;
    }
    const auto result = service->create_task(*body);
    reply(response, result.status, result.body);
  });

  // Task listing accepts bounded limit and offset query parameters.
  server.Get("/v1/factory/tasks",
             [service, reply](const httplib::Request& request, httplib::Response& response) {
               if (!service) {
                 reply(response, 503, {{"error", "factory_unavailable"}});
                 return;
               }
               std::size_t limit = 50;
               std::size_t offset = 0;
               try {
                 if (request.has_param("limit"))
                   limit = std::stoul(request.get_param_value("limit"));
                 if (request.has_param("offset"))
                   offset = std::stoul(request.get_param_value("offset"));
               } catch (const std::exception&) {
                 reply(response, 400, {{"error", "invalid_pagination"}});
                 return;
               }
               const auto result = service->list_tasks(limit, offset);
               reply(response, result.status, result.body);
             });

  // Reconcile endpoints retry intake, labels, clarifications, admissions, and outbox.
  server.Post("/v1/factory/reconcile-intake",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto result = service->reconcile_intake();
                reply(response, result.status, result.body);
              });

  server.Post("/v1/factory/reconcile-labels",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto result = service->reconcile_labels();
                reply(response, result.status, result.body);
              });

  server.Post("/v1/factory/reconcile-clarifications",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto result = service->reconcile_clarifications();
                reply(response, result.status, result.body);
              });

  server.Post("/v1/factory/reconcile-pull-requests",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto result = service->reconcile_pull_requests();
                reply(response, result.status, result.body);
              });

  server.Post("/v1/factory/reconcile-admissions",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto result = service->reconcile_admissions();
                reply(response, result.status, result.body);
              });

  server.Post("/v1/factory/reconcile-outbox",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto result = service->reconcile_outbox();
                reply(response, result.status, result.body);
              });

  // Combined reconcile runs the six idempotent repair passes in order.
  server.Post("/v1/factory/reconcile",
              [service, reply](const httplib::Request&, httplib::Response& response) {
                if (!service) {
                  reply(response, 503, {{"error", "factory_unavailable"}});
                  return;
                }
                const auto intake = service->reconcile_intake();
                if (intake.status != 200) {
                  reply(response, intake.status, intake.body);
                  return;
                }
                const auto labels = service->reconcile_labels();
                if (labels.status != 200) {
                  reply(response, labels.status, labels.body);
                  return;
                }
                const auto clarifications = service->reconcile_clarifications();
                if (clarifications.status != 200) {
                  reply(response, clarifications.status, clarifications.body);
                  return;
                }
                const auto pull_requests = service->reconcile_pull_requests();
                if (pull_requests.status != 200) {
                  reply(response, pull_requests.status, pull_requests.body);
                  return;
                }
                const auto admissions = service->reconcile_admissions();
                if (admissions.status != 200) {
                  reply(response, admissions.status, admissions.body);
                  return;
                }
                const auto outbox = service->reconcile_outbox();
                if (outbox.status != 200) {
                  reply(response, outbox.status, outbox.body);
                  return;
                }
                reply(response, 200,
                      {{"intake", intake.body},
                       {"labels", labels.body},
                       {"clarifications", clarifications.body},
                       {"pullRequests", pull_requests.body},
                       {"admissions", admissions.body},
                       {"outbox", outbox.body}});
              });

  // Per-task routes read and mutate one durable factory task by id.
  server.Get(R"(/v1/factory/tasks/([^/]+))",
             [service, reply](const httplib::Request& request, httplib::Response& response) {
               if (!service) {
                 reply(response, 503, {{"error", "factory_unavailable"}});
                 return;
               }
               const auto result = service->get_task(request.matches[1]);
               reply(response, result.status, result.body);
             });

  // Worker routes record artifacts, verdicts, and WorkRequests for one task.
  server.Post(
      R"(/v1/factory/tasks/([^/]+)/artifacts)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->record_artifact(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/verdicts)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->record_verdict(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/merge-receipt)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->record_merge_receipt(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/admit)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->admit(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/work-requests)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->submit_work_request(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  // Lease routes claim, renew, and release worker ownership for the current generation.
  server.Post(
      R"(/v1/factory/tasks/([^/]+)/claim)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->claim_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/heartbeat)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->heartbeat_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/release)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->release_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  // Operator controls pause, resume, retry, and cancel one factory task.
  server.Post(
      R"(/v1/factory/tasks/([^/]+)/pause)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->pause_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/resume)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->resume_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/retry)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->retry_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/cancel)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->cancel_task(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  // Clarification routes pause work on a question and accept its scoped answer.
  server.Post(
      R"(/v1/factory/tasks/([^/]+)/clarifications)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result = service->ask_clarification(request.matches[1], *body);
        reply(response, result.status, result.body);
      });

  server.Post(
      R"(/v1/factory/tasks/([^/]+)/clarifications/([^/]+)/answer)",
      [service, reply, parse_body](const httplib::Request& request, httplib::Response& response) {
        if (!service) {
          reply(response, 503, {{"error", "factory_unavailable"}});
          return;
        }
        const auto body = parse_body(request);
        if (!body) {
          reply(response, 400, {{"error", "invalid_json"}});
          return;
        }
        const auto result =
            service->answer_clarification(request.matches[1], request.matches[2], *body);
        reply(response, result.status, result.body);
      });
}

}  // namespace agamemnon
