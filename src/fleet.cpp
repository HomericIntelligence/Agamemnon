#include "agamemnon/fleet.hpp"

#include "agamemnon/fleet_build.hpp"
#include "agamemnon/fleet_issue.hpp"
#include "agamemnon/nats_publisher.hpp"
#include "agamemnon/orchestrator.hpp"
#include "agamemnon/projects.hpp"
#include "agamemnon/store.hpp"
#include "agamemnon/version.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <openssl/crypto.h>
#include <regex>
#include <set>
#include <string_view>

#include "httplib.h"

namespace agamemnon {
namespace {
const std::set<std::string> kinds{"pools", "workers", "sessions", "executions", "build-jobs"};
const std::regex identifier("[a-zA-Z0-9][a-zA-Z0-9_-]{0,127}");

// Durable fence keys in the fleet database. One row each: generic creation
// and subordinate build admission fence their uncertain writes on these rows.
constexpr const char* creation_fence_key = "fleet-creation";
constexpr const char* build_fence_key = "fleet-build";

std::string creation_phase(const json& attempt) {
  if (!attempt.is_object()) throw FleetError(503, "Fleet creation requires reconciliation");
  for (const auto* field : {"schema", "kind", "id", "phase", "attemptId"})
    if (!attempt.contains(field) || !attempt[field].is_string())
      throw FleetError(503, "Fleet creation requires reconciliation");
  if (!attempt.contains("request") || !attempt.contains("backingIssue"))
    throw FleetError(503, "Fleet creation requires reconciliation");
  const auto phase = attempt.at("phase").get<std::string>();
  const auto attempt_id = attempt.at("attemptId").get<std::string>();
  const bool valid =
      attempt.size() == 7 && attempt.at("schema") == "hi/fleet/create-attempt/v1" &&
      std::regex_match(
          attempt_id,
          std::regex("[a-f0-9]{8}-[a-f0-9]{4}-4[a-f0-9]{3}-[89ab][a-f0-9]{3}-[a-f0-9]{12}")) &&
      ((phase == "creating" && attempt["backingIssue"].is_null()) ||
       (phase == "linked" && attempt["backingIssue"].is_string()));
  if (!valid) throw FleetError(503, "Fleet creation requires reconciliation");
  return phase;
}

std::string string_field(const json& body, const std::string& name, bool required = true) {
  if (!body.contains(name)) {
    if (!required) return "";
    throw FleetError(400, "missing " + name);
  }
  if (!body[name].is_string() || body[name].get_ref<const std::string&>().empty())
    throw FleetError(400, name + " must be a nonempty string");
  auto value = body[name].get<std::string>();
  if (value.size() > 1024) throw FleetError(400, name + " is too long");
  return value;
}

std::string issue_ref_from_record(const json& record) {
  if (!record.contains("issueUrl") || !record.at("issueUrl").is_string()) return "";
  static const std::regex pattern(R"(https://github\.com/([A-Za-z0-9][A-Za-z0-9_.-]{0,99})/)"
                                  R"(([A-Za-z0-9][A-Za-z0-9_.-]{0,99})/issues/([1-9][0-9]{0,9}))");
  std::smatch match;
  const auto& url = record.at("issueUrl").get_ref<const std::string&>();
  if (!std::regex_match(url, match, pattern)) return "";
  return match[1].str() + "/" + match[2].str() + "#" + match[3].str();
}

void check_kind(const std::string& kind) {
  if (!kinds.contains(kind)) throw FleetError(404, "unknown Fleet resource");
}

json canonical_claim(const json& record) {
  return {{"schema", "hi/fleet/claim/v1"},      {"targetKind", record.at("kind")},
          {"targetId", record.at("id")},        {"workerId", record.at("workerId")},
          {"agentId", record.at("agentId")},    {"generation", record.at("generation")},
          {"workspace", record.at("workspace")}};
}

bool shares_build_capacity(const json& worker, const json& allocation) {
  const auto allocation_id = worker.find("allocationId");
  return worker.at("id") == allocation.at("workerId") ||
         (allocation_id != worker.end() && allocation_id->is_string() &&
          *allocation_id == allocation.at("id"));
}

json request_body(const httplib::Request& request) {
  if (request.body.size() > 16384) throw FleetError(413, "Fleet request exceeds 16 KiB");
  auto body = json::parse(request.body, nullptr, false);
  if (!body.is_object()) throw FleetError(400, "request must be a JSON object");
  return body;
}

bool stage_contains(std::string_view value, std::string_view needle) {
  for (std::size_t offset = 0; offset + needle.size() <= value.size(); ++offset)
    if (value.substr(offset, needle.size()) == needle) return true;
  return false;
}

bool stage_hex(std::string_view value, std::size_t length) {
  return value.size() == length && std::ranges::all_of(value, [](unsigned char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

bool stage_printable(std::string_view value, std::size_t maximum) {
  return !value.empty() && value.size() <= maximum &&
         std::ranges::all_of(value, [](unsigned char c) { return c >= 0x20 && c != 0x7f; });
}

bool stage_branch(std::string_view value) {
  if (value.empty() || value.size() > 200 || value == "HEAD" || value.front() == '/' ||
      value.front() == '-' || value.front() == '.' || value.back() == '-' || value.back() == '.' ||
      value.back() == '/' || stage_contains(value, "..") || stage_contains(value, "@{") ||
      stage_contains(value, "\\"))
    return false;
  if (!std::ranges::all_of(value, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '.' || c == '-' || c == '/';
      }))
    return false;
  std::size_t start = 0;
  for (;;) {
    const auto end = value.find('/', start);
    const auto part =
        value.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
    if (part.empty() || part.front() == '.' || part.ends_with(".lock")) return false;
    if (end == std::string_view::npos) return true;
    start = end + 1;
  }
}

bool stage_counter(const json& value, std::uint64_t minimum, std::uint64_t maximum,
                   std::uint64_t* output = nullptr) {
  if (!value.is_number_integer() || value.is_boolean()) return false;
  std::uint64_t number = 0;
  if (value.is_number_unsigned()) {
    number = value.get<std::uint64_t>();
  } else {
    const auto signed_number = value.get<std::int64_t>();
    if (signed_number < 0) return false;
    number = static_cast<std::uint64_t>(signed_number);
  }
  if (number < minimum || number > maximum) return false;
  if (output != nullptr) *output = number;
  return true;
}

void stage_fields(const json& object, std::initializer_list<const char*> names) {
  for (const auto& [key, value] : object.items()) {
    static_cast<void>(value);
    if (key == "prompt" || key == "promptBody" || key == "payload")
      throw FleetError(400, "stage_prompt_body_forbidden");
    const bool known = std::ranges::any_of(names, [&](const char* name) { return key == name; });
    if (!known) throw FleetError(400, "stage_unknown_field");
  }
  for (const auto* name : names)
    if (!object.contains(name)) throw FleetError(400, "stage_missing_field");
}

std::string stage_text(const json& object, const char* key) {
  if (!object.contains(key) || !object.at(key).is_string())
    throw FleetError(400, "stage_invalid_field");
  return object.at(key).get<std::string>();
}

void stage_repository_path(const json& value) {
  if (!value.is_string()) throw FleetError(400, "stage_invalid_field");
  const auto path = value.get<std::string>();
  if (path.empty() || path.size() > 4096 || path.front() == '/' || stage_contains(path, "\\") ||
      stage_contains(path, std::string(1, '\0')))
    throw FleetError(400, "stage_invalid_field");
  std::size_t start = 0;
  for (;;) {
    const auto end = path.find('/', start);
    const auto part =
        path.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (part.empty() || part == "." || part == "..") throw FleetError(400, "stage_invalid_field");
    if (end == std::string::npos) break;
    start = end + 1;
  }
}

void stage_pull_request(const json& value) {
  if (value.is_null()) return;
  stage_fields(value, {"number", "headRefName", "headRefOid"});
  if (!stage_counter(value.at("number"), 1, 1000000000ULL) ||
      !stage_branch(stage_text(value, "headRefName")) ||
      !stage_hex(stage_text(value, "headRefOid"), 40))
    throw FleetError(400, "stage_invalid_field");
}

void stage_result_pull_request(const json& value) {
  if (value.is_null()) return;
  stage_fields(value, {"number", "url"});
  if (!stage_counter(value.at("number"), 1, 1000000000ULL))
    throw FleetError(400, "stage_invalid_field");
  const auto url = stage_text(value, "url");
  static const std::regex pattern(
      "https://github\\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/pull/[1-9][0-9]{0,9}");
  if (!std::regex_match(url, pattern) ||
      !url.ends_with("/pull/" + std::to_string(value.at("number").get<std::uint64_t>())))
    throw FleetError(400, "stage_invalid_field");
}

json validate_stage_command(const json& command, const std::string& worker_id, const json& worker) {
  if (!command.is_object()) throw FleetError(400, "stage_invalid_field");
  stage_fields(command, {"schema", "commandId", "idempotencyKey", "generation", "repository",
                         "issue", "stage", "planSha256", "baseRevision", "branch", "workspaceKey",
                         "promptRef", "promptSha256", "budgets", "assignment"});
  if (stage_text(command, "schema") != "hi/fleet/stage/v1")
    throw FleetError(400, "stage_invalid_field");
  const auto command_id = stage_text(command, "commandId");
  const auto idempotency_key = stage_text(command, "idempotencyKey");
  const auto repository = stage_text(command, "repository");
  const auto workspace_key = stage_text(command, "workspaceKey");
  const auto stage = stage_text(command, "stage");
  const auto base_revision = stage_text(command, "baseRevision");
  if (!std::regex_match(command_id, identifier) || !std::regex_match(idempotency_key, identifier) ||
      !std::regex_match(workspace_key, std::regex("[a-z0-9][a-z0-9-]{0,127}")) ||
      !std::regex_match(
          repository,
          std::regex("[A-Za-z0-9][A-Za-z0-9_.-]{0,99}/[A-Za-z0-9][A-Za-z0-9_.-]{0,99}")) ||
      !stage_hex(base_revision, 40) ||
      (stage != "planning" && stage != "implementation" && stage != "pr_review"))
    throw FleetError(400, "stage_invalid_field");
  std::uint64_t generation = 0;
  if (!stage_counter(command.at("issue"), 1, std::numeric_limits<std::int64_t>::max()) ||
      !stage_counter(command.at("generation"), 1, std::numeric_limits<std::int64_t>::max(),
                     &generation))
    throw FleetError(400, "stage_invalid_field");
  const auto& plan = command.at("planSha256");
  if (!plan.is_null() && (!plan.is_string() || !stage_hex(plan.get<std::string>(), 64)))
    throw FleetError(400, "stage_invalid_reference");
  const auto& branch = command.at("branch");
  if (!branch.is_null() && (!branch.is_string() || !stage_branch(branch.get<std::string>())))
    throw FleetError(400, "stage_invalid_field");
  if (stage == "implementation" && branch.is_null()) throw FleetError(400, "stage_invalid_field");
  if (!stage_hex(stage_text(command, "promptRef"), 32) ||
      !stage_hex(stage_text(command, "promptSha256"), 64))
    throw FleetError(400, "stage_invalid_reference");
  const auto& budgets = command.at("budgets");
  if (!budgets.is_object()) throw FleetError(400, "stage_invalid_field");
  stage_fields(budgets, {"deadlineSeconds", "testTimeoutSeconds", "maxTurns"});
  if (!stage_counter(budgets.at("deadlineSeconds"), 1, 86400) ||
      !stage_counter(budgets.at("testTimeoutSeconds"), 1, 86400) ||
      !stage_counter(budgets.at("maxTurns"), 1, 1024))
    throw FleetError(400, "stage_invalid_field");
  const auto& assignment = command.at("assignment");
  if (!assignment.is_object()) throw FleetError(400, "stage_invalid_field");
  stage_fields(assignment, {"workerId", "poolId", "host", "allocationId", "generation"});
  const auto assigned_worker = stage_text(assignment, "workerId");
  const auto assigned_pool = stage_text(assignment, "poolId");
  const auto assigned_host = stage_text(assignment, "host");
  if (!std::regex_match(assigned_worker, identifier) ||
      !std::regex_match(assigned_pool, identifier) || !stage_printable(assigned_host, 1024))
    throw FleetError(400, "stage_invalid_field");
  const auto& allocation = assignment.at("allocationId");
  if (!allocation.is_null() &&
      (!allocation.is_string() || !std::regex_match(allocation.get<std::string>(), identifier)))
    throw FleetError(400, "stage_invalid_field");
  std::uint64_t assigned_generation = 0;
  if (!stage_counter(assignment.at("generation"), 1, std::numeric_limits<std::int64_t>::max(),
                     &assigned_generation) ||
      assigned_generation != generation)
    throw FleetError(400, "stage_generation_mismatch");
  if (assigned_worker != worker_id) throw FleetError(409, "stage_assignment_mismatch");
  if (!worker.contains("generation") || worker.at("generation") != command.at("generation"))
    throw FleetError(409, "stage_generation_mismatch");
  const auto record_allocation =
      worker.contains("allocationId") ? worker.at("allocationId") : json(nullptr);
  if (!worker.contains("poolId") || worker.at("poolId") != assignment.at("poolId") ||
      !worker.contains("host") || worker.at("host") != assignment.at("host") ||
      record_allocation != assignment.at("allocationId"))
    throw FleetError(409, "stage_assignment_mismatch");
  return command;
}

json validate_stage_request(const json& body, const std::string& kind, const std::string& id) {
  const bool flat = !body.contains("command") && body.contains("schema") &&
                    body.at("schema").is_string() &&
                    body.at("schema").get<std::string>() == "hi/fleet/stage/v1";
  if (flat) {
    return {{"command", body},
            {"stageRequest",
             {{"operation", "run-stage"},
              {"intentDigest", nullptr},
              {"reservationPaths", json::array()},
              {"pullRequest", nullptr},
              {"targetId", kind == "sessions" ? json(id) : json(nullptr)}}}};
  }
  for (const auto& [key, value] : body.items()) {
    static_cast<void>(value);
    if (key == "prompt" || key == "promptBody" || key == "payload")
      throw FleetError(400, "stage_prompt_body_forbidden");
    static const std::set<std::string> allowed{"operation",        "command",     "intentDigest",
                                               "reservationPaths", "pullRequest", "testsCommand",
                                               "targetId"};
    if (!allowed.contains(key)) throw FleetError(400, "stage_unknown_field");
  }
  if (!body.contains("command") || !body.at("command").is_object())
    throw FleetError(400, "stage_missing_field");
  if (body.contains("operation") &&
      (!body.at("operation").is_string() || body.at("operation") != "run-stage"))
    throw FleetError(400, "stage_invalid_field");
  json request = {{"operation", "run-stage"},
                  {"intentDigest", nullptr},
                  {"reservationPaths", json::array()},
                  {"pullRequest", nullptr},
                  {"targetId", kind == "sessions" ? json(id) : json(nullptr)}};
  if (body.contains("intentDigest") && !body.at("intentDigest").is_null()) {
    if (!body.at("intentDigest").is_string() ||
        !stage_hex(body.at("intentDigest").get<std::string>(), 64))
      throw FleetError(400, "stage_invalid_reference");
    request["intentDigest"] = body.at("intentDigest");
  }
  if (body.contains("reservationPaths")) {
    const auto& paths = body.at("reservationPaths");
    if (!paths.is_array() || paths.size() > 4096) throw FleetError(400, "stage_invalid_field");
    for (const auto& path : paths) stage_repository_path(path);
    request["reservationPaths"] = paths;
  }
  if (body.contains("pullRequest")) {
    stage_pull_request(body.at("pullRequest"));
    request["pullRequest"] = body.at("pullRequest");
  }
  if (body.contains("testsCommand")) {
    const auto& tests = body.at("testsCommand");
    if (!tests.is_string() || tests.get<std::string>().empty() ||
        tests.get<std::string>().size() > 8192 ||
        tests.get<std::string>().find('\0') != std::string::npos)
      throw FleetError(400, "stage_invalid_field");
    request["testsCommand"] = tests;
  }
  if (body.contains("targetId") && !body.at("targetId").is_null()) {
    if (!body.at("targetId").is_string() ||
        !std::regex_match(body.at("targetId").get<std::string>(), identifier))
      throw FleetError(400, "stage_invalid_field");
    request["targetId"] = body.at("targetId");
  }
  return {{"command", body.at("command")}, {"stageRequest", std::move(request)}};
}

json stage_command_view(const json& intent) {
  json view = {{"command", intent.at("command")}, {"status", intent.at("status")}};
  if (intent.contains("stageRequest")) view["stageRequest"] = intent.at("stageRequest");
  if (intent.contains("stageResult")) view["stageResult"] = intent.at("stageResult");
  if (intent.contains("intentDigest") && !intent.at("intentDigest").is_null())
    view["intentDigest"] = intent.at("intentDigest");
  return view;
}

json stage_result_body(const json& command, const json& result, const std::string& status) {
  if (!result.is_object()) throw FleetError(400, "stage_invalid_field");
  stage_fields(result, {"schema", "commandId", "generation", "outcome", "stage", "workspaceKey",
                        "baseRevision", "headRevision", "branch", "pullRequest", "changedPaths",
                        "tests", "reasonCode", "message", "resultRef", "sha256"});
  if (stage_text(result, "schema") != "hi/fleet/stage-result/v1")
    throw FleetError(400, "stage_invalid_field");
  if (stage_text(result, "commandId") != stage_text(command, "commandId") ||
      result.at("generation") != command.at("generation") ||
      stage_text(result, "stage") != stage_text(command, "stage") ||
      stage_text(result, "workspaceKey") != stage_text(command, "workspaceKey") ||
      stage_text(result, "baseRevision") != stage_text(command, "baseRevision"))
    throw FleetError(409, "stage_assignment_mismatch");
  const auto outcome = stage_text(result, "outcome");
  if (outcome != status || (outcome != "completed" && outcome != "failed" && outcome != "blocked"))
    throw FleetError(400, "stage_invalid_field");
  const auto& head = result.at("headRevision");
  if (!head.is_null() && (!head.is_string() || !stage_hex(head.get<std::string>(), 40)))
    throw FleetError(400, "stage_invalid_reference");
  const auto& branch = result.at("branch");
  if (!branch.is_null() && (!branch.is_string() || !stage_branch(branch.get<std::string>())))
    throw FleetError(400, "stage_invalid_field");
  stage_result_pull_request(result.at("pullRequest"));
  const auto& paths = result.at("changedPaths");
  if (!paths.is_array() || paths.size() > 4096) throw FleetError(400, "stage_invalid_field");
  for (const auto& path : paths) stage_repository_path(path);
  const auto& tests = result.at("tests");
  if (!tests.is_null()) {
    stage_fields(tests, {"commandDigest", "exitCode", "durationSeconds", "summaryDigest"});
    if (!stage_hex(stage_text(tests, "commandDigest"), 64) ||
        !stage_counter(tests.at("exitCode"), 0, 255) ||
        !stage_counter(tests.at("durationSeconds"), 0, 86400) ||
        !stage_hex(stage_text(tests, "summaryDigest"), 64))
      throw FleetError(400, "stage_invalid_reference");
  }
  const auto& reason = result.at("reasonCode");
  if (!reason.is_null() &&
      (!reason.is_string() || !std::regex_match(reason.get<std::string>(), identifier)))
    throw FleetError(400, "stage_invalid_field");
  const auto& message = result.at("message");
  if (!message.is_null()) {
    if (!message.is_string() || message.get<std::string>().size() > 65536)
      throw FleetError(400, "stage_invalid_field");
    for (const unsigned char c : message.get<std::string>())
      if ((c < 0x20 && c != '\n' && c != '\t' && c != '\r') || c == 0x7f)
        throw FleetError(400, "stage_invalid_field");
  }
  const auto& result_ref = result.at("resultRef");
  if (!result_ref.is_null() &&
      (!result_ref.is_string() || !stage_hex(result_ref.get<std::string>(), 32)))
    throw FleetError(400, "stage_invalid_reference");
  if (outcome == "completed" && stage_text(command, "stage") == "implementation") {
    if (head.is_null() || branch.is_null() || result.at("pullRequest").is_null() ||
        branch != command.at("branch"))
      throw FleetError(400, "stage_invalid_field");
  }
  if (outcome == "completed" &&
      (stage_text(command, "stage") == "planning" || stage_text(command, "stage") == "pr_review") &&
      result_ref.is_null())
    throw FleetError(400, "stage_invalid_field");
  if (outcome == "failed" && reason.is_null()) throw FleetError(400, "stage_invalid_field");
  const auto result_digest = stage_text(result, "sha256");
  if (!stage_hex(result_digest, 64)) throw FleetError(400, "stage_invalid_reference");
  auto unsigned_result = result;
  unsigned_result.erase("sha256");
  if (fleet_build::digest(unsigned_result) != result_digest)
    throw FleetError(409, "stage_result_digest_mismatch");
  return result;
}

std::uint64_t log_quantity(const httplib::Request& request, const char* name,
                           std::uint64_t fallback) {
  if (!request.has_param(name)) return fallback;
  const auto text = request.get_param_value(name);
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size())
    throw FleetError(400, "invalid build log quantity");
  return value;
}

template <typename Function>
void reply(httplib::Response& response, int status, Function function) {
  json result;
  try {
    result = function();
    response.status = status;
  } catch (const FleetError& error) {
    response.status = error.status;
    result = {{"error", error.what()}};
  } catch (const json::exception&) {
    response.status = 400;
    result = {{"error", "invalid Fleet field type"}};
  } catch (const std::exception&) {
    response.status = 503;
    result = {{"error", "durable Fleet operation unavailable; reconcile before retry"}};
  }
  response.set_header("X-API-Version", std::string(kVersion));
  response.set_content(result.dump(), "application/json");
}
}  // namespace

FleetService::FleetService(Store& store, NatsPublisher& publisher, Orchestrator* orchestrator,
                           std::string resolution_key, std::shared_ptr<ProjectProjection> projects,
                           json build_catalog, json build_authorities, json build_artifacts,
                           std::shared_ptr<FleetDatabase> database)
    : store_(store),
      publisher_(publisher),
      orchestrator_(orchestrator),
      resolution_key_(std::move(resolution_key)),
      github_(store.github_client()),
      projects_(projects ? std::move(projects) : std::make_shared<ProjectProjection>(github_)),
      build_catalog_(std::move(build_catalog)),
      build_authorities_(std::move(build_authorities)),
      build_artifacts_(std::move(build_artifacts)),
      database_(std::move(database)) {
  fleet_build::validate_log_configuration(build_artifacts_);
}

json FleetService::projects_health() const { return projects_->health(); }
json FleetService::reconcile_projects() { return projects_->reconcile(); }

std::string FleetService::body_(const json& document) {
  auto body = "## AgamemnonEntity: fleet\n\n```json\n" + document.dump() + "\n```\n";
  if (body.size() > 60000) throw FleetError(507, "Fleet record history requires archival");
  return body;
}

void FleetService::load_(bool allow_creation_recovery) {
  if (!database_) throw FleetError(503, "Fleet requires database persistence");
  if (loaded_) return;
  std::map<std::string, Entry> hydrated;
  std::uint64_t sequence = 0;
  // Fetch completely before publishing a cache. Errors keep hydration retryable.
  try {
    for (const auto& row : database_->load_records()) {
      auto document = row.document;
      if (document.at("schema") != "hi/fleet/v1")
        throw FleetError(503, "unsupported Fleet record schema");
      auto kind = document.at("kind").get<std::string>();
      auto id = document.at("record").at("id").get<std::string>();
      const auto& intents = document.at("commands");
      const bool build_command =
          std::any_of(intents.begin(), intents.end(), [](const auto& intent) {
            const auto payload = intent.at("command").value("payload", json());
            return payload.is_object() &&
                   payload.value("schema", json()) == "hi/fleet/build-command/v1";
          });
      // Retained commands keep their protocol even if record metadata is lost.
      if (build_command || document.at("record").contains("build") ||
          (kind == "build-jobs" && !document.at("record").contains("workerId"))) {
        try {
          fleet_build::validate_document(document);
        } catch (const FleetError&) {
          throw FleetError(503, "malformed subordinate build; reconciliation required");
        }
      }
      check_kind(kind);
      document["record"]["activity"] = "unknown";
      document["record"]["observationState"] = "reconciliation_required";
      for (const auto& event : document.at("events"))
        sequence = std::max(sequence, event.at("seq").get<std::uint64_t>());
      if (!hydrated.emplace(kind + "/" + id, Entry{row.record_ref, document}).second)
        throw FleetError(503, "duplicate Fleet record; reconcile first");
    }
  } catch (const json::exception&) {
    throw FleetError(503, "malformed Fleet record; reconciliation required");
  }
  entries_ = std::move(hydrated);
  sequence_ = sequence;
  loaded_ = true;
  try {
    if (const auto fence = read_creation_fence_())
      validate_creation_fence_(*fence, allow_creation_recovery);
  } catch (...) {
    loaded_ = false;
    throw;
  }
}

FleetService::Entry& FleetService::find_(const std::string& kind, const std::string& id) {
  check_kind(kind);
  auto found = entries_.find(kind + "/" + id);
  if (found == entries_.end()) throw FleetError(404, "Fleet resource not found");
  return found->second;
}

void FleetService::check_provider_isolation_(const json& worker) const {
  if (const auto fence = read_build_fence_()) {
    const auto& identity = fence->document.at("identity");
    const auto found = entries_.find("build-jobs/" + identity.at("buildId").get<std::string>());
    if (found != entries_.end() &&
        (fleet_build::admission_identity(found->second.document).dump() != identity.dump() ||
         (fence->document.at("phase") == "linked" &&
          fence->document.at("backingIssue") != found->second.ref)))
      throw FleetError(503, "build creation requires exact canonical reconciliation");
    const bool unresolved = fence->document.at("phase") == "creating" || found == entries_.end();
    if (unresolved && shares_build_capacity(worker, identity.at("allocation")))
      throw FleetError(409, "unresolved build creation retains its tool capacity");
  }
  for (const auto& allocation : build_catalog_.value("allocations", json::array()))
    if (shares_build_capacity(worker, allocation))
      throw FleetError(409, "registered tool identity cannot become an issue worker");
  for (const auto& [key, entry] : entries_) {
    const auto& other = entry.document.at("record");
    if (fleet_build::typed(other) && other.at("build").at("reservation") != "released" &&
        shares_build_capacity(worker, other.at("build").at("allocation")))
      throw FleetError(409, "active tool identity cannot become an issue worker");
  }
}

void FleetService::check_tool_isolation_(const json& allocation) const {
  for (const auto& [key, entry] : entries_)
    if (entry.document.at("kind") == "workers" &&
        shares_build_capacity(entry.document.at("record"), allocation))
      throw FleetError(409, "tool allocation cannot use a provider worker");
}

void FleetService::persist_(Entry& entry, json document, const std::string& event) {
  auto& record = document["record"];
  record["updatedAt"] = now_iso8601();
  json transition = {{"seq", sequence_ + 1},
                     {"kind", document["kind"]},
                     {"targetId", record["id"]},
                     {"event", event},
                     {"at", record["updatedAt"]}};
  if (fleet_build::typed(record)) {
    transition["buildTransition"] = {{"status", record.at("status")},
                                     {"reservation", record.at("build").at("reservation")}};
  } else {
    transition["record"] = record;
  }
  document["events"].push_back(std::move(transition));
  auto body = body_(document);
  if (fleet_build::typed(record) && body.size() > 45000 && event != "build.cancel_requested" &&
      event != "build.terminal")
    throw FleetError(507, "build history must retain its cancellation and cleanup reserve");
  try {
    if (entry.ref.empty()) {
      auto ref = database_->create_record(document["kind"].get<std::string>(),
                                          record["id"].get<std::string>(), document);
      if (ref.empty()) throw FleetError(503, "database did not acknowledge Fleet record");
      entry.ref = ref;
    } else {
      database_->update_record(document["kind"].get<std::string>(), entry.ref, document);
    }
  } catch (...) {
    // A response can be lost after the database commits. Reconcile before another
    // admission can inspect ownership or reuse an apparently free slot.
    loaded_ = false;
    throw;
  }
  entry.document = std::move(document);
  ++sequence_;
}

std::optional<FleetFence> FleetService::read_creation_fence_() const {
  return database_->read_fence(creation_fence_key);
}

FleetFence FleetService::write_creation_fence_(const json& document,
                                               const std::optional<std::string>& expected_token) {
  const auto confirmed = database_->write_fence(creation_fence_key, document, expected_token);
  if (!std::regex_match(confirmed.token, std::regex("[a-f0-9]{40}")) ||
      confirmed.document.dump() != document.dump())
    throw FleetError(503, "Fleet creation write is unconfirmed");
  return confirmed;
}

void FleetService::validate_creation_fence_(const FleetFence& fence, bool allow_recovery) {
  const auto& attempt = fence.document;
  const auto phase = creation_phase(attempt);
  if (phase == "creating" && allow_recovery) {
    loaded_ = false;
    return;
  }
  if (phase == "creating")
    throw FleetError(503, "Fleet creation is unresolved; Fleet use is quarantined");
  const auto key =
      attempt.at("kind").get<std::string>() + "/" + attempt.at("id").get<std::string>();
  const auto found = entries_.find(key);
  if (found == entries_.end() || !found->second.document.contains("creationAttemptId") ||
      !found->second.document.at("creationAttemptId").is_string() ||
      found->second.document.at("creationAttemptId") != attempt.at("attemptId") ||
      attempt.at("backingIssue") != found->second.ref)
    throw FleetError(503, "Fleet creation requires exact canonical reconciliation");
}

json FleetService::create(const std::string& kind, const json& body) {
  std::lock_guard lock(mutex_);
  load_(true);
  check_kind(kind);
  const auto id = string_field(body, "id");
  if (!std::regex_match(id, identifier)) throw FleetError(400, "invalid Fleet id");
  const auto key = kind + "/" + id;
  auto fence = read_creation_fence_();
  if (fence) {
    const auto& attempt = fence->document;
    const auto phase = creation_phase(attempt);
    const bool same_identity = attempt.at("kind") == kind && attempt.at("id") == id;
    if (phase == "creating" && !same_identity)
      throw FleetError(503, "Fleet creation is unresolved; Fleet use is quarantined");
    if (same_identity) {
      if (attempt.at("request") != body)
        throw FleetError(409, "Fleet creation identity reused with different intent");
      if (!entries_.contains(key)) {
        // The retained attempt, never an empty issue scan, controls retry safety.
        loaded_ = false;
        load_(true);
      }
      const auto found = entries_.find(key);
      if (found == entries_.end()) {
        loaded_ = false;
        throw FleetError(503, "Fleet creation is unresolved; new admission is blocked");
      }
      if (!found->second.document.contains("creationAttemptId") ||
          !found->second.document.at("creationAttemptId").is_string() ||
          found->second.document.at("creationAttemptId") != attempt.at("attemptId") ||
          (phase == "linked" && attempt.at("backingIssue") != found->second.ref)) {
        loaded_ = false;
        throw FleetError(503, "Fleet creation requires exact canonical reconciliation");
      }
      if (phase == "creating") {
        auto linked = attempt;
        linked["phase"] = "linked";
        linked["backingIssue"] = found->second.ref;
        try {
          fence = write_creation_fence_(linked, fence->token);
          loaded_ = true;
        } catch (...) {
          loaded_ = false;
          throw;
        }
      }
      return found->second.document.at("record");
    }
  }
  if (entries_.contains(key)) throw FleetError(409, "Fleet id already exists");

  auto document = prepare_create_(kind, body);
  const auto attempt_id = generate_uuid();
  document["creationAttemptId"] = attempt_id;
  const json creating{{"schema", "hi/fleet/create-attempt/v1"},
                      {"attemptId", attempt_id},
                      {"phase", "creating"},
                      {"kind", kind},
                      {"id", id},
                      {"request", body},
                      {"backingIssue", nullptr}};
  Entry entry;
  try {
    // Fence acknowledgement uncertainty must invalidate the cache before the
    // first conditional mutation, not only after the issue POST begins.
    loaded_ = false;
    const auto confirmed =
        write_creation_fence_(creating, fence ? std::optional(fence->token) : std::nullopt);
    persist_(entry, std::move(document), "created");
    const auto ref = entry.ref;
    auto result = entry.document.at("record");
    entries_.emplace(key, std::move(entry));
    auto linked = creating;
    linked["phase"] = "linked";
    linked["backingIssue"] = ref;
    (void)write_creation_fence_(linked, confirmed.token);
    loaded_ = true;
    return result;
  } catch (...) {
    loaded_ = false;
    throw;
  }
}

json FleetService::prepare_create_(const std::string& kind, const json& body) {
  const auto id = body.at("id").get<std::string>();
  json record = {{"id", id},
                 {"kind", kind},
                 {"schema", "hi/fleet/v1"},
                 {"status", "created"},
                 {"generation", 1},
                 {"createdAt", now_iso8601()},
                 {"claimStatus", "unclaimed"},
                 {"lastActivityAt", nullptr},
                 {"waitingReason", nullptr}};
  static const std::set<std::string> fields{
      "name", "workerId", "agentId",      "taskId",   "issueUrl",  "executionId", "sessionId",
      "host", "poolId",   "allocationId", "stage",    "workspace", "domain",      "hmasRole",
      "mode", "backend",  "purpose",      "capacity", "resources"};
  for (const auto& [key, value] : body.items()) {
    if (fields.contains(key))
      record[key] = value;
    else if (key != "id")
      throw FleetError(400, "unknown or server-owned Fleet field: " + key);
  }
  if (kind == "workers" && !record.contains("workerId")) record["workerId"] = id;
  if (kind == "pools" || kind == "workers") {
    if (!body.contains("capacity") || !body["capacity"].is_number_integer() ||
        body["capacity"].get<int>() < 1 || body["capacity"].get<int>() > 108)
      throw FleetError(400, "capacity must be between 1 and 108");
  }
  if (kind == "workers") {
    check_provider_isolation_(record);
    auto& pool = find_("pools", string_field(body, "poolId")).document["record"];
    auto capacity = body["capacity"].get<int>();
    for (const auto& [key, entry] : entries_) {
      const auto& other = entry.document["record"];
      if (entry.document["kind"] == "workers" && other["poolId"] == pool["id"])
        capacity += other["capacity"].get<int>();
    }
    if (capacity > pool["capacity"].get<int>()) throw FleetError(409, "pool capacity exceeded");
  }
  if (kind == "sessions" || kind == "executions" || kind == "build-jobs") {
    auto& worker = find_("workers", string_field(body, "workerId")).document["record"];
    record["poolId"] = worker["poolId"];
    record["host"] = worker.value("host", json(nullptr));
    record["allocationId"] = worker.value("allocationId", json(nullptr));
    record["generation"] = worker["generation"];
    record["agentId"] = string_field(body, "agentId");
    record["workspace"] = string_field(body, "workspace");
    if (!record.contains("stage"))
      record["stage"] = body.contains("taskId") ? "implementation" : "interactive";
    if (kind == "sessions") {
      record["sessionId"] = id;
      if (!record.contains("executionId")) record["executionId"] = generate_uuid();
      json issue_refs = json::array();
      const auto issue_ref = issue_ref_from_record(record);
      if (!issue_ref.empty()) issue_refs.push_back(issue_ref);
      record["issueRefs"] = issue_refs;
    }
    if (kind == "executions") record["executionId"] = id;
  }
  return {{"schema", "hi/fleet/v1"},
          {"kind", kind},
          {"record", std::move(record)},
          {"commands", json::array()},
          {"events", json::array()}};
}

json FleetService::build_parent_(const json& requested_parent, const json& workspace) {
  const auto& parent = find_(requested_parent.at("targetKind"), requested_parent.at("targetId"))
                           .document.at("record");
  for (const auto* field : {"generation", "sessionId", "executionId"})
    if (parent.value(field, json(nullptr)) != requested_parent.at(field))
      throw FleetError(409, "build parent execution identity is stale");
  if ((parent.value("claimStatus", "") != "reserved" &&
       parent.value("claimStatus", "") != "claimed") ||
      (parent.value("status", "") != "running" && parent.value("status", "") != "waiting" &&
       parent.value("status", "") != "idle") ||
      parent.value("observationState", "") != "observed" ||
      parent.value("activity", "unknown") == "unknown" ||
      parent.value("activity", "") == "disconnected")
    throw FleetError(409, "build parent requires current eligible observation");
  const auto task = store_.get_hmas_task(string_field(parent, "taskId"));
  if (!task || task->fleet_claim != canonical_claim(parent) ||
      task->state == TaskState::Completed || task->state == TaskState::Failed)
    throw FleetError(409, "build parent does not retain the canonical task claim");
  if (parent.at("workspace") != workspace.at("parentWorkspace") ||
      task->repo != workspace.at("repository").get<std::string>())
    throw FleetError(409, "parent workspace is not the registered build source");
  auto binding = requested_parent;
  binding["taskId"] = parent.at("taskId");
  binding["agentId"] = parent.at("agentId");
  binding["claim"] = canonical_claim(parent);
  return binding;
}

std::optional<FleetFence> FleetService::read_build_fence_() const {
  if (!database_) return std::nullopt;
  const auto fence = database_->read_fence(build_fence_key);
  if (fence) {
    try {
      if (!std::regex_match(fence->token, std::regex("[a-f0-9]{40}")))
        throw FleetError(503, "invalid build creation revision");
      fleet_build::validate_create_attempt(fence->document);
    } catch (const std::exception&) {
      throw FleetError(503, "build creation requires reconciliation");
    }
  }
  return fence;
}

FleetFence FleetService::write_build_fence_(const json& document,
                                            const std::optional<std::string>& expected_token) {
  fleet_build::validate_create_attempt(document);
  const auto confirmed = database_->write_fence(build_fence_key, document, expected_token);
  if (!std::regex_match(confirmed.token, std::regex("[a-f0-9]{40}")) ||
      confirmed.document.dump() != document.dump())
    throw FleetError(503, "build creation write is unconfirmed");
  return confirmed;
}

std::optional<FleetFence> FleetService::reconcile_build_fence_() {
  auto fence = read_build_fence_();
  if (!fence) return std::nullopt;
  const auto key = "build-jobs/" + fence->document.at("identity").at("buildId").get<std::string>();
  if (!entries_.contains(key)) {
    // A prior empty scan cannot resolve a create that can still commit later.
    loaded_ = false;
    load_();
  }
  const auto found = entries_.find(key);
  if (found == entries_.end())
    throw FleetError(503, "build creation is unresolved; new admission is blocked");
  const auto& entry = found->second;
  try {
    fleet_build::validate_document(entry.document);
    if (fleet_build::admission_identity(entry.document).dump() !=
            fence->document.at("identity").dump() ||
        (fence->document.at("phase") == "linked" &&
         fence->document.at("backingIssue") != entry.ref))
      throw FleetError(503, "build creation identity changed");
  } catch (const std::exception&) {
    throw FleetError(503, "build creation requires exact canonical reconciliation");
  }
  if (fence->document.at("phase") == "creating") {
    auto linked = fence->document;
    linked["phase"] = "linked";
    linked["backingIssue"] = entry.ref;
    fence = write_build_fence_(linked, fence->token);
  }
  return fence;
}

json FleetService::submit_build(const json& request) {
  std::lock_guard lock(mutex_);
  fleet_build::validate_submission(request);
  load_();
  const auto id =
      "build-" + fleet_build::digest({{"workspaceId", request.at("workspaceId")},
                                      {"idempotencyKey", request.at("idempotencyKey")}});
  if (auto found = entries_.find("build-jobs/" + id); found != entries_.end()) {
    const auto& document = found->second.document;
    const auto& record = document.at("record");
    if (!fleet_build::typed(record) || record.at("build").at("request").dump() != request.dump())
      throw FleetError(409, "build identity reused with different intent");
    if (const auto fence = read_build_fence_();
        fence && fence->document.at("identity").at("buildId") == id)
      (void)reconcile_build_fence_();
    // A historical replay does not authorize delivery or a run.
    return {{"record", record}, {"command", document.at("commands").at(0).at("command")}};
  }
  if (!database_) throw FleetError(503, "build creation state is not configured");
  const auto prior = reconcile_build_fence_();
  // Reconciliation can discover the original record after an earlier empty scan.
  if (auto found = entries_.find("build-jobs/" + id); found != entries_.end()) {
    const auto& document = found->second.document;
    if (document.at("record").at("build").at("request").dump() != request.dump())
      throw FleetError(409, "build identity reused with different intent");
    return {{"record", document.at("record")},
            {"command", document.at("commands").at(0).at("command")}};
  }
  if (build_catalog_.empty()) throw FleetError(503, "build admission is not configured");
  const auto policies = fleet_build::policies(build_catalog_, build_authorities_, request);
  if (policies.empty()) throw FleetError(503, "no qualified build allocation matches the policy");
  const auto parent_binding = build_parent_(request.at("parent"), policies.at(0).at("workspace"));
  json policy;
  for (const auto& candidate : policies) {
    const auto& allocation = candidate.at("allocation");
    check_tool_isolation_(allocation);
    bool occupied = false;
    for (const auto& [key, entry] : entries_) {
      const auto& peer = entry.document.at("record");
      if (fleet_build::typed(peer) && peer.at("build").at("reservation") != "released") {
        const auto& retained = peer.at("build").at("policy");
        for (const auto* name : {"workspace", "recipe"})
          if (retained.at(name).at("id") == candidate.at(name).at("id") &&
              retained.at(name) != candidate.at(name))
            throw FleetError(409, "active build retains a different policy under this identity");
      }
      if (fleet_build::typed(peer) && peer.at("build").at("reservation") != "released" &&
          (peer.at("build").at("allocation").at("id") == allocation.at("id") ||
           peer.at("build").at("allocation").at("workerId") == allocation.at("workerId")))
        occupied = true;
    }
    if (!occupied && policy.is_null()) policy = candidate;
  }
  if (policy.is_null()) throw FleetError(409, "tool allocation capacity is reserved");
  const auto& allocation = policy.at("allocation");
  const auto policy_digest = fleet_build::digest(policy);
  const auto command_id = id + "-start";
  for (const auto& [key, other] : entries_)
    for (const auto& intent : other.document.at("commands"))
      if (intent.at("command").at("commandId") == command_id)
        throw FleetError(409, "commandId already belongs to another intent");
  json build = {{"schema", "hi/fleet/build/v1"},
                {"request", request},
                {"policy", policy},
                {"policyDigest", policy_digest},
                {"parametersDigest", fleet_build::digest(request.at("parameters"))},
                {"allocation", allocation},
                {"attempt", 1},
                {"reservation", "reserved"},
                {"snapshotWorkspace", id + "-attempt-1"}};
  json record = {{"schema", "hi/fleet/v1"},
                 {"kind", "build-jobs"},
                 {"id", id},
                 {"status", "admitted"},
                 {"claimStatus", "unclaimed"},
                 {"generation", allocation.at("generation")},
                 {"createdAt", now_iso8601()},
                 {"parent", parent_binding},
                 {"build", build},
                 {"collectionVerified", false},
                 {"commandId", command_id}};
  const auto envelope = fleet_build::start_command(record);
  json document = {
      {"schema", "hi/fleet/v1"},
      {"kind", "build-jobs"},
      {"record", record},
      {"commands",
       json::array({{{"command", envelope}, {"status", "pending"}, {"facts", json::array()}}})},
      {"events", json::array()}};
  if (body_(document).size() > 30000)
    throw FleetError(507, "build intent exceeds durable admission budget");
  const json creating{{"schema", "hi/fleet/build-create-attempt/v1"},
                      {"attemptId", generate_uuid()},
                      {"phase", "creating"},
                      {"identity", fleet_build::admission_identity(document)},
                      {"backingIssue", nullptr}};
  // Only this invocation's confirmed conditional write permits one record POST.
  const auto fence =
      write_build_fence_(creating, prior ? std::optional(prior->token) : std::nullopt);
  Entry entry;
  persist_(entry, std::move(document), "build.admitted");
  const auto result = entry.document.at("record");
  auto linked = creating;
  linked["phase"] = "linked";
  linked["backingIssue"] = entry.ref;
  entries_.emplace("build-jobs/" + id, std::move(entry));
  (void)write_build_fence_(linked, fence.token);
  if (!publisher_.publish_durable(
          "hi.fleet.control." + allocation.at("workerId").get<std::string>(), envelope.dump(),
          envelope.at("commandId").get<std::string>()))
    throw FleetError(503, "build persisted; delivery is uncertain");
  return {{"record", result}, {"command", envelope}};
}

json FleetService::deliver_build(const std::string& id, const json& request) {
  std::lock_guard lock(mutex_);
  load_();
  const auto& document = find_("build-jobs", id).document;
  const auto& record = document.at("record");
  if (!fleet_build::typed(record)) throw FleetError(409, "target is not a subordinate build");
  const auto& intent = document.at("commands").at(0);
  const auto& command = intent.at("command");
  fleet_build::validate_delivery(request, record, command);
  const auto& build = record.at("build");
  if (record.at("status") != "admitted" || build.at("reservation") != "reserved" ||
      intent.at("status") != "pending" || build.contains("grant"))
    throw FleetError(409, "build is not awaiting initial delivery");
  if (build_parent_(build.at("request").at("parent"), build.at("policy").at("workspace")) !=
      record.at("parent"))
    throw FleetError(409, "build parent no longer matches the admitted claim");
  check_tool_isolation_(build.at("allocation"));
  if (!publisher_.publish_durable("hi.fleet.control." + command.at("workerId").get<std::string>(),
                                  command.dump(), command.at("commandId").get<std::string>()))
    throw FleetError(503, "build delivery remains uncertain");
  return {{"record", record}, {"command", command}};
}

json FleetService::build_logs(const std::string& id, const std::string& stream, std::uint64_t after,
                              std::uint64_t limit) {
  if ((stream != "stdout" && stream != "stderr") || limit == 0 || limit > 65536 ||
      after > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    throw FleetError(400, "invalid build log cursor, stream or limit");
  const auto record = get("build-jobs", id);
  if (!fleet_build::typed(record)) throw FleetError(409, "target is not a subordinate build");
  const auto page = fleet_build::read_logs(build_artifacts_, record, stream, after, limit);
  // Keep network reads outside the control mutex; recheck a terminal manifest
  // that may have become durable while the bounded local request ran.
  fleet_build::validate_log_page(page, get("build-jobs", id), stream, after, limit);
  return page;
}

json FleetService::claim_build_run(const std::string& id, const json& claim,
                                   const std::string& key) {
  std::lock_guard lock(mutex_);
  load_();
  auto& entry = find_("build-jobs", id);
  auto document = entry.document;
  auto& record = document.at("record");
  fleet_build::authorize(record, build_authorities_, key);
  const auto& command = document.at("commands").at(0).at("command");
  fleet_build::validate_claim(claim, record, command);
  auto& build = record.at("build");
  if (build.contains("grant")) {
    if (build.at("grant").at("claim") != claim)
      throw FleetError(409, "build already has a different durable run grant");
    // Historical replay is deliberately independent of current parent liveness.
    return {{"grant", build.at("grant")}, {"command", command}};
  }
  if (record.at("status") != "admitted" || build.at("reservation") != "reserved")
    throw FleetError(409, "build no longer permits a new run grant");
  if (build_parent_(build.at("request").at("parent"), build.at("policy").at("workspace")) !=
      record.at("parent"))
    throw FleetError(409, "build parent claim has changed");
  check_tool_isolation_(build.at("allocation"));
  const json grant = {{"schema", "hi/fleet/build-grant/v1"},
                      {"claim", claim},
                      {"grantId", fleet_build::digest({{"buildId", id}, {"claim", claim}})},
                      {"authorizedAt", now_iso8601()}};
  build["grant"] = grant;
  record["status"] = "authorized";
  const json result = {{"grant", grant}, {"command", command}};
  // This confirmed durable write is the authorization point ordered with parent
  // stop under mutex_. It is not atomic with the supervisor's later process start.
  persist_(entry, std::move(document), "build.run_authorized");
  return result;
}

json FleetService::cancel_build_(Entry& entry, const json& request) {
  auto document = entry.document;
  auto& record = document.at("record");
  auto& build = record.at("build");
  fleet_build::validate_cancel(request, record);
  if (build.contains("cancellation")) {
    if (build.at("cancellation") != request)
      throw FleetError(409, "build cancellation identity changed");
    const auto& command = document.at("commands").back();
    if (command.at("status") == "pending" &&
        !publisher_.publish_durable(
            "hi.fleet.control." + build.at("allocation").at("workerId").get<std::string>(),
            command.at("command").dump(), command.at("command").at("commandId").get<std::string>()))
      throw FleetError(503, "build cancellation persisted; delivery uncertain");
    return {{"record", record}, {"command", command.at("command")}};
  }
  if (build.at("reservation") == "released") throw FleetError(409, "build is already terminal");
  for (const auto& [id, other] : entries_)
    for (const auto& prior : other.document.at("commands"))
      if (prior.at("command").at("commandId") == request.at("commandId"))
        throw FleetError(409, "commandId already belongs to an intent");
  json envelope = document.at("commands").at(0).at("command");
  envelope["operation"] = "cancel";
  envelope["commandId"] = request.at("commandId");
  envelope["idempotencyKey"] = request.at("idempotencyKey");
  envelope["payload"]["stopStartCommandId"] = record.at("commandId");
  build["cancellation"] = request;
  record["status"] = "cancelling";
  record["commandId"] = request.at("commandId");
  for (auto& prior : document.at("commands")) prior["status"] = "superseded";
  document["commands"].push_back(
      {{"command", envelope}, {"status", "pending"}, {"facts", json::array()}});
  persist_(entry, std::move(document), "build.cancel_requested");
  if (!publisher_.publish_durable("hi.fleet.control." + envelope.at("workerId").get<std::string>(),
                                  envelope.dump(), envelope.at("commandId").get<std::string>()))
    throw FleetError(503, "build cancellation persisted; delivery uncertain");
  return {{"record", entry.document.at("record")}, {"command", envelope}};
}

json FleetService::build_fact(const std::string& id, const json& fact, const std::string& key) {
  std::lock_guard lock(mutex_);
  load_();
  auto& entry = find_("build-jobs", id);
  auto document = entry.document;
  auto& record = document.at("record");
  fleet_build::authorize(record, build_authorities_, key);
  fleet_build::validate_terminal(fact, record);
  auto& build = record.at("build");
  if (build.contains("terminal")) {
    if (build.at("terminal") != fact)
      throw FleetError(409, "build already has a different terminal fact");
    return {{"record", record}, {"eventId", fact.at("eventId")}};
  }
  if (record.at("status") == "cancelling") {
    if (fact.at("outcome") != "cancelled" || !fact.at("startFenced").get<bool>())
      throw FleetError(409, "cancellation requires a retained no-start fence and owned cleanup");
  } else if (record.at("status") != "authorized" || !build.contains("grant") ||
             fact.at("outcome") == "cancelled") {
    throw FleetError(409, "terminal result has no matching durable run authorization");
  }
  build["terminal"] = fact;
  build["reservation"] = "released";
  build["evidenceState"] =
      fact.at("receipt").is_null() || fact.at("logs").is_null() || fact.at("artifacts").is_null()
          ? "incomplete"
          : "unverified";
  record["status"] = fact.at("outcome");
  for (auto& intent : document.at("commands"))
    if (intent.at("command").at("commandId") == fact.at("commandId"))
      intent["status"] = "completed";
  persist_(entry, std::move(document), "build.terminal");
  return {{"record", entry.document.at("record")}, {"eventId", fact.at("eventId")}};
}

json FleetService::list(const std::string& kind) {
  std::lock_guard lock(mutex_);
  load_();
  check_kind(kind);
  json items = json::array();
  for (const auto& [key, entry] : entries_)
    if (entry.document["kind"] == kind) items.push_back(entry.document["record"]);
  return {{"items", items}, {"total", items.size()}};
}

json FleetService::get(const std::string& kind, const std::string& id) {
  std::lock_guard lock(mutex_);
  load_();
  auto record = find_(kind, id).document["record"];
  if (kind == "sessions") {
    if (record.contains("host") && !record.contains("hostId")) record["hostId"] = record["host"];
    const auto claim = record.value("claimStatus", "");
    record["released"] = claim == "released";
    record["admissionReserved"] = claim == "reserved" || claim == "claimed";
  }
  return record;
}

json FleetService::get_command(const std::string& command_id) {
  std::lock_guard lock(mutex_);
  load_();
  for (const auto& [key, entry] : entries_)
    for (const auto& intent : entry.document["commands"])
      if (intent["command"]["commandId"] == command_id) {
        if (intent["command"].value("schema", "") == "hi/fleet/stage/v1") {
          auto view = stage_command_view(intent);
          view["record"] = entry.document["record"];
          return view;
        }
        return {{"command", intent["command"]},
                {"status", intent["status"]},
                {"record", entry.document["record"]}};
      }
  throw FleetError(404, "Fleet command not found");
}

json FleetService::run_stage_(Entry& entry, json document, const std::string& kind,
                              const std::string& id, const json& body) {
  auto& record = document["record"];
  std::string worker_id;
  json worker;
  if (kind == "workers") {
    worker_id = id;
    worker = record;
  } else if (kind == "sessions") {
    worker_id = string_field(record, "workerId");
    worker = find_("workers", worker_id).document.at("record");
  } else {
    throw FleetError(409, "run-stage targets workers or sessions");
  }
  auto parsed = validate_stage_request(body, kind, id);
  auto command = validate_stage_command(parsed.at("command"), worker_id, worker);
  auto stage_request = parsed.at("stageRequest");
  const auto command_id = command.at("commandId").get<std::string>();
  const auto key = command.at("idempotencyKey").get<std::string>();
  if (kind == "sessions") {
    if (record.value("claimStatus", "") != "reserved" &&
        record.value("claimStatus", "") != "claimed")
      throw FleetError(409, "target has no active admission");
  } else {
    if (record.value("status", "") == "draining") throw FleetError(409, "worker is draining");
    if (stage_request.contains("targetId") && !stage_request.at("targetId").is_null()) {
      const auto session_id = stage_request.at("targetId").get<std::string>();
      const auto found = entries_.find("sessions/" + session_id);
      if (found == entries_.end()) throw FleetError(404, "stage target session not found");
      const auto& session = found->second.document.at("record");
      if (session.value("workerId", "") != worker_id || !session.contains("generation") ||
          session.at("generation") != command.at("generation"))
        throw FleetError(409, "stage_assignment_mismatch");
    }
  }
  for (const auto& previous : document["commands"]) {
    const auto& prior = previous.at("command");
    if (prior.value("idempotencyKey", "") == key || prior.value("commandId", "") == command_id) {
      const bool same = prior == command && (!previous.contains("stageRequest") ||
                                             previous.at("stageRequest") == stage_request);
      if (!same) throw FleetError(409, "command identity reused with different intent");
      if (previous.at("status") == "pending") {
        if (!publisher_.publish_durable("hi.fleet.control." + worker_id, command.dump(),
                                        command_id))
          throw FleetError(503, "command persisted; delivery uncertain; retry the same command");
      }
      return stage_command_view(previous);
    }
  }
  for (const auto& [other_key, other] : entries_) {
    static_cast<void>(other_key);
    for (const auto& previous : other.document.at("commands")) {
      const auto& prior = previous.at("command");
      if (prior.value("commandId", "") == command_id || prior.value("idempotencyKey", "") == key)
        throw FleetError(409, "commandId already belongs to another target");
    }
  }
  json intent = {{"command", command}, {"stageRequest", stage_request}, {"status", "pending"}};
  if (!stage_request.at("intentDigest").is_null())
    intent["intentDigest"] = stage_request.at("intentDigest");
  document["commands"].push_back(std::move(intent));
  if (body_(document).size() > 45000)
    throw FleetError(507, "Fleet record requires archival before new work");
  persist_(entry, std::move(document), "run-stage.requested");
  if (!publisher_.publish_durable("hi.fleet.control." + worker_id, command.dump(), command_id))
    throw FleetError(503, "command persisted; delivery uncertain; retry the same command");
  return {{"command", command}, {"status", "pending"}};
}

json FleetService::stage_result_(const std::string& subject, const json& fact) {
  if (fact.value("schema", "") != "hi/fleet/v1") throw FleetError(400, "unsupported Fleet schema");
  if (subject != "hi.fleet.events." + string_field(fact, "workerId"))
    throw FleetError(409, "event subject does not match worker");
  static const std::set<std::string> fields{"schema", "eventId",      "workerId",  "generation",
                                            "kind",   "targetKind",   "targetId",  "commandId",
                                            "status", "resultDigest", "resultRef", "stageResult"};
  for (const auto& [key, value] : fact.items()) {
    static_cast<void>(value);
    if (key == "prompt" || key == "promptBody" || key == "payload" || key == "resultBody")
      throw FleetError(400, "stage_prompt_body_forbidden");
    if (!fields.contains(key)) throw FleetError(400, "stage_unknown_field");
  }
  for (const auto* key : {"eventId", "workerId", "generation", "kind", "targetKind", "targetId",
                          "commandId", "status", "resultDigest", "stageResult"})
    if (!fact.contains(key)) throw FleetError(400, "stage_missing_field");
  if (string_field(fact, "kind") != "stage-result") throw FleetError(400, "stage_invalid_field");
  const auto worker_id = string_field(fact, "workerId");
  const auto target_kind = string_field(fact, "targetKind");
  const auto target_id = string_field(fact, "targetId");
  if (target_kind != "workers" || target_id != worker_id)
    throw FleetError(409, "stage result target mismatch");
  const auto event_id = string_field(fact, "eventId");
  const auto command_id = string_field(fact, "commandId");
  const auto status = string_field(fact, "status");
  if (status != "completed" && status != "failed" && status != "blocked")
    throw FleetError(400, "invalid stage outcome");
  const auto result_digest = string_field(fact, "resultDigest");
  if (!stage_hex(result_digest, 64)) throw FleetError(400, "stage_invalid_reference");
  const auto& result = fact.at("stageResult");
  if (!result.is_object()) throw FleetError(400, "stage_invalid_field");
  std::lock_guard lock(mutex_);
  load_();
  auto& entry = find_(target_kind, target_id);
  auto document = entry.document;
  auto& record = document["record"];
  if (!fact.at("generation").is_number_integer() || !record.contains("generation") ||
      fact.at("generation") != record.at("generation"))
    throw FleetError(409, "stale execution generation");
  json* intent = nullptr;
  for (auto& candidate : document["commands"]) {
    if (candidate.at("command").value("commandId", "") == command_id) {
      intent = &candidate;
      break;
    }
  }
  if (intent == nullptr) throw FleetError(404, "command does not belong to target");
  const auto& command = intent->at("command");
  if (command.value("schema", "") != "hi/fleet/stage/v1")
    throw FleetError(409, "command is not a stage command");
  if (!command.contains("assignment") ||
      command.at("assignment").value("workerId", "") != worker_id ||
      command.at("generation") != fact.at("generation"))
    throw FleetError(409, "stage result owner or generation mismatch");
  const auto checked = stage_result_body(command, result, status);
  if (stage_text(checked, "sha256") != result_digest)
    throw FleetError(409, "stage_result_digest_mismatch");
  if (fact.contains("resultRef")) {
    const auto& reference = fact.at("resultRef");
    if (!reference.is_null() &&
        (!reference.is_string() || !stage_hex(reference.get<std::string>(), 32)))
      throw FleetError(400, "stage_invalid_reference");
    if (reference != checked.at("resultRef"))
      throw FleetError(409, "stage_result_reference_mismatch");
  }
  if (intent->contains("stageResult")) {
    if (intent->at("status") == status && intent->at("stageResult") == checked)
      return {{"record", record}, {"eventId", event_id}, {"acknowledged", true}};
    throw FleetError(409, "stage command already has a different result");
  }
  (*intent)["status"] = status;
  (*intent)["stageResult"] = checked;
  (*intent)["resultDigest"] = result_digest;
  (*intent)["resultRef"] = checked.at("resultRef");
  (*intent)["resultEventId"] = event_id;
  persist_(entry, std::move(document), "stage." + status);
  return {{"record", entry.document["record"]}, {"eventId", event_id}, {"acknowledged", true}};
}

json FleetService::events(std::uint64_t after) {
  std::lock_guard lock(mutex_);
  load_();
  if (after > sequence_) throw FleetError(409, "event cursor is ahead; resynchronize");
  json events = json::array();
  for (const auto& [key, entry] : entries_)
    for (const auto& event : entry.document["events"])
      if (event["seq"].get<std::uint64_t>() > after) events.push_back(event);
  std::sort(events.begin(), events.end(), [](const json& a, const json& b) {
    return a["seq"].get<std::uint64_t>() < b["seq"].get<std::uint64_t>();
  });
  return {{"events", events}, {"cursor", sequence_}};
}

json FleetService::command(const std::string& kind, const std::string& id,
                           const std::string& operation, const json& body) {
  // Serialize admission and command intent under the single-controller boundary.
  // Mutate a copy: only persist_ can commit it to the cache after GitHub confirms.
  std::lock_guard lock(mutex_);
  load_();
  auto& entry = find_(kind, id);
  auto document = entry.document;
  auto& record = document["record"];
  if (fleet_build::typed(record)) {
    if (operation != "cancel") throw FleetError(409, "subordinate build requires typed control");
    return cancel_build_(entry, body);
  }
  if (kind == "pools") throw FleetError(409, "pool control requires an allocation adapter");
  if (operation == "run-stage") return run_stage_(entry, std::move(document), kind, id, body);
  static const std::set<std::string> operations{"start",  "input",  "respond", "interrupt",
                                                "cancel", "resume", "drain"};
  if (!operations.contains(operation)) throw FleetError(400, "unsupported Fleet operation");
  auto command_id = string_field(body, "commandId");
  auto key = string_field(body, "idempotencyKey");
  if (!std::regex_match(command_id, identifier)) throw FleetError(400, "invalid commandId");
  if (!body.contains("generation") || !body["generation"].is_number_integer() ||
      body["generation"] != record["generation"])
    throw FleetError(409, "stale execution generation");
  if (record.contains("taskId") && record["status"] != "created") {
    auto task = store_.get_hmas_task(record["taskId"]);
    if (!task || task->fleet_claim != canonical_claim(record) ||
        task->state == TaskState::Completed || task->state == TaskState::Failed)
      throw FleetError(409, "canonical task does not authorize further execution");
  }
  auto payload = body.value("payload", json::object());
  if (!payload.is_object()) throw FleetError(400, "payload must be an object");
  // Private conversation content is referenced, never persisted in GitHub.
  static const std::set<std::string> payload_fields{"inputRef",  "promptRef",  "responseRef",
                                                    "requestId", "approvalId", "decision",
                                                    "reason",    "recipe",     "snapshotRef"};
  for (const auto& [field, value] : payload.items()) {
    if (!payload_fields.contains(field) || !value.is_string() ||
        value.get_ref<const std::string&>().size() > 1024)
      throw FleetError(400, "control payload must contain bounded metadata references");
  }
  auto worker_id = kind == "workers" ? id : string_field(record, "workerId");
  json envelope = {{"schema", "hi/fleet/v1"}, {"commandId", command_id},
                   {"idempotencyKey", key},   {"generation", record["generation"]},
                   {"operation", operation},  {"targetId", id},
                   {"targetKind", kind},      {"workerId", worker_id},
                   {"payload", payload}};
  for (const auto* field : {"taskId", "agentId", "sessionId", "executionId", "workspace", "stage"})
    if (record.contains(field)) envelope[field] = record[field];
  if (kind == "sessions" && !record.contains("issueRefs")) {
    json refs = json::array();
    const auto issue_ref = issue_ref_from_record(record);
    if (!issue_ref.empty()) refs.push_back(issue_ref);
    record["issueRefs"] = refs;
  }
  if (operation == "start" && kind == "sessions") envelope["issueRefs"] = record["issueRefs"];
  std::string subject = "hi.fleet.control." + worker_id;
  if (operation == "start" && kind != "workers" && record.contains("taskId")) {
    auto task_id = string_field(record, "taskId");
    auto domain = string_field(record, "domain");
    auto role = string_field(record, "hmasRole");
    if (!std::regex_match(task_id, identifier) || !std::regex_match(domain, identifier) ||
        !std::regex_match(role, identifier))
      throw FleetError(400, "invalid task routing fields");
    if (!store_.get_hmas_task(task_id)) throw FleetError(409, "canonical task does not exist");
    subject = "hi.myrmidon." + domain + "." + role + ".task." + task_id;
  }
  for (const auto& previous : document["commands"]) {
    const auto& prior = previous["command"];
    if (prior["idempotencyKey"] == key || prior["commandId"] == command_id) {
      if (prior != envelope) throw FleetError(409, "command identity reused with different intent");
      if (previous["status"] == "pending") {
        if (operation == "start" || operation == "resume")
          check_provider_isolation_(find_("workers", worker_id).document.at("record"));
        if (!publisher_.publish_durable(subject, envelope.dump(), command_id))
          throw FleetError(503, "command persisted; delivery uncertain; retry the same command");
      }
      return {{"command", envelope}, {"status", previous["status"]}};
    }
  }
  for (const auto& [entry_key, other] : entries_)
    for (const auto& previous : other.document["commands"])
      if (previous["command"]["commandId"] == command_id)
        throw FleetError(409, "commandId already belongs to another target");
  const auto status = record["status"].get<std::string>();
  if (status == "cancelling" || status == "interrupting")
    throw FleetError(409, "stop confirmation is pending; new control is fenced");
  if (operation != "cancel" && operation != "interrupt") {
    for (const auto& prior : document["commands"])
      if (prior["status"] == "pending" || prior["status"] == "accepted")
        throw FleetError(409, "prior command acknowledgment is pending");
  }
  const int input_refs = static_cast<int>(payload.contains("inputRef")) +
                         static_cast<int>(payload.contains("promptRef"));
  if (operation == "start" && (input_refs > 0 || payload.contains("responseRef")))
    throw FleetError(400, "start creates a session; submit private input separately");
  if (operation == "input" && (input_refs != 1 || payload.contains("responseRef")))
    throw FleetError(400, "input requires exactly one inputRef or promptRef");
  if (operation == "respond" &&
      (input_refs != 0 || !payload.contains("responseRef") || !payload.contains("requestId")))
    throw FleetError(400, "respond requires responseRef and requestId");
  if (operation == "start" || operation == "resume") {
    if (kind == "workers") throw FleetError(409, "worker start requires an allocation adapter");
    if ((operation == "start" && status != "created") ||
        (operation == "resume" && status != "interrupted"))
      throw FleetError(409, "target is not eligible for this operation");
    auto& worker = find_("workers", worker_id).document["record"];
    check_provider_isolation_(worker);
    if (worker["status"] == "draining") throw FleetError(409, "worker is draining");
    int occupied = 0;
    for (const auto& [entry_key, other] : entries_) {
      const auto& peer = other.document["record"];
      if (entry_key == kind + "/" + id) continue;
      if (peer.value("status", "") == "interrupted" &&
          (peer.value("agentId", "") == record.value("agentId", "") ||
           peer.value("workspace", "") == record.value("workspace", "")))
        throw FleetError(409, "interrupted conversation retains its agent and workspace");
      if (peer.value("claimStatus", "unclaimed") == "unclaimed" ||
          peer.value("claimStatus", "unclaimed") == "released")
        continue;
      if (peer.value("workerId", "") == worker_id) ++occupied;
      if (peer.value("agentId", "") == record.value("agentId", "") ||
          peer.value("workspace", "") == record.value("workspace", "") ||
          (record.contains("taskId") && peer.value("taskId", "") == record.value("taskId", "")))
        throw FleetError(409, "task, agent, or workspace already has an owner");
    }
    if (occupied >= worker["capacity"].get<int>())
      throw FleetError(409, "worker capacity exhausted");
    if (record.contains("taskId")) {
      // This separate durable claim deliberately survives a later intent failure;
      // a retry must retain the same owner instead of making the task available.
      if (!store_.reserve_hmas_fleet_claim(record["taskId"], canonical_claim(record)))
        throw FleetError(409, "canonical task is ineligible or already owned");
    }
    record["status"] = "admitted";
    record["claimStatus"] = "reserved";
  } else if (operation == "drain") {
    if (kind != "workers") throw FleetError(409, "drain operates on a worker");
    record["status"] = "draining";
  } else {
    if (record["claimStatus"] != "reserved" && record["claimStatus"] != "claimed")
      throw FleetError(409, "target has no active admission");
    if (operation == "cancel" || operation == "interrupt") {
      record["status"] = operation == "cancel" ? "cancelling" : "interrupting";
      record["stopCommandId"] = command_id;
      for (auto& previous : document["commands"]) {
        if (previous["status"] == "pending" || previous["status"] == "accepted") {
          previous["status"] = "superseded";
          previous["supersededBy"] = command_id;
        }
      }
    }
  }
  record["commandId"] = command_id;
  if (operation == "input") {
    record["latestInputCommandId"] = command_id;
    record["expectedProviderTurnId"] = nullptr;
  }
  if (operation == "input" || operation == "resume") record["backgroundCleanup"] = nullptr;
  if (operation == "input" || operation == "respond") {
    record["activity"] = "unknown";
    record["observationState"] = "awaiting_activity";
  }
  document["commands"].push_back(
      {{"command", envelope}, {"status", "pending"}, {"facts", json::array()}});
  // Leave room for the current command's terminal confirmation.
  if (body_(document).size() > 45000 && operation != "cancel" && operation != "interrupt")
    throw FleetError(507, "Fleet record requires archival before new work");
  // An uncertain delivery retries this exact persisted identity, never a new task.
  persist_(entry, std::move(document), operation + ".requested");
  if (!publisher_.publish_durable(subject, envelope.dump(), command_id))
    throw FleetError(503, "command persisted; delivery uncertain; retry the same command");
  return {{"command", envelope}, {"status", "pending"}};
}

json FleetService::acknowledge(const std::string& kind, const std::string& id, const json& fact) {
  std::lock_guard lock(mutex_);
  load_();
  if (fact.value("schema", "") != "hi/fleet/v1") throw FleetError(400, "unsupported Fleet schema");
  static const std::set<std::string> fact_fields{"schema",    "eventId",    "workerId",
                                                 "commandId", "generation", "targetKind",
                                                 "targetId",  "status",     "receipt"};
  for (const auto& [field, value] : fact.items())
    if (!fact_fields.contains(field)) throw FleetError(400, "unsupported acknowledgment field");
  auto& entry = find_(kind, id);
  auto document = entry.document;
  auto& record = document["record"];
  auto worker_id = kind == "workers" ? id : string_field(record, "workerId");
  if (string_field(fact, "workerId") != worker_id || !fact.contains("generation") ||
      fact["generation"] != record["generation"])
    throw FleetError(409, "worker identity or generation does not own this target");
  auto event_id = string_field(fact, "eventId");
  auto command_id = string_field(fact, "commandId");
  auto status = string_field(fact, "status");
  static const std::set<std::string> statuses{"accepted", "completed", "failed"};
  static const std::set<std::string> terminal{"completed", "failed"};
  if (!statuses.contains(status)) throw FleetError(400, "invalid worker status");
  auto receipt = fact.value("receipt", json::object());
  if (!receipt.is_object() || receipt.dump().size() > 4096)
    throw FleetError(400, "receipt must contain bounded metadata");
  static const std::set<std::string> receipt_fields{
      "stage",      "waitingReason", "threadId",  "turnId",           "artifactRef",
      "receiptRef", "observedAt",    "sessionId", "providerThreadId", "providerTurnId",
      "requestId",  "draining",      "error"};
  for (const auto& [field, value] : receipt.items())
    if (!receipt_fields.contains(field) ||
        (!value.is_string() && !value.is_null() && !(field == "draining" && value.is_boolean())))
      throw FleetError(400, "unsupported receipt metadata field");
  for (auto& pending : document["commands"]) {
    for (const auto& seen : pending["facts"]) {
      if (seen["eventId"] == event_id) {
        if (seen != fact) throw FleetError(409, "eventId reused with different fact");
        return {{"record", record}, {"eventId", event_id}, {"acknowledged", true}};
      }
    }
    if (pending["command"]["commandId"] != command_id) continue;
    if (terminal.contains(pending["status"].get<std::string>()) && pending["status"] != status)
      throw FleetError(409, "terminal command cannot regress");
    pending["facts"].push_back(fact);
    if (pending["status"] != "superseded") pending["status"] = status;
    // A completed app-server command does not establish model activity, turn
    // completion, process exit, or issue completion.
    record["lastCommandReceipt"] = receipt;
    if (record.value("latestInputCommandId", "") == command_id && status == "completed" &&
        receipt.contains("providerTurnId") && receipt["providerTurnId"].is_string())
      record["expectedProviderTurnId"] = receipt["providerTurnId"];
    persist_(entry, std::move(document), "worker." + status);
    return {{"record", entry.document["record"]}, {"eventId", event_id}, {"acknowledged", true}};
  }
  throw FleetError(404, "command does not belong to target");
}

json FleetService::on_worker_event(const std::string& subject, const json& fact) {
  if (fact.value("schema", "") != "hi/fleet/v1") throw FleetError(400, "unsupported Fleet schema");
  if (subject != "hi.fleet.events." + string_field(fact, "workerId"))
    throw FleetError(409, "event subject does not match worker");
  auto kind = string_field(fact, "targetKind");
  auto id = string_field(fact, "targetId");
  if (fact.contains("kind") && fact.at("kind").is_string() &&
      fact.at("kind").get<std::string>() == "stage-result")
    return stage_result_(subject, fact);
  if (fact.value("kind", "") != "activity") return acknowledge(kind, id, fact);
  std::lock_guard lock(mutex_);
  load_();
  auto& entry = find_(kind, id);
  auto document = entry.document;
  auto& record = document["record"];
  if (fact.at("generation") != record["generation"] ||
      string_field(fact, "workerId") != string_field(record, "workerId"))
    throw FleetError(409, "activity does not belong to this worker generation");
  auto event = fact.at("event");
  if (!event.is_object() || event.dump().size() > 4096)
    throw FleetError(400, "activity must contain bounded metadata");
  for (const auto* field :
       {"taskId", "agentId", "sessionId", "executionId", "workerId", "generation"})
    if (event.contains(field) && event[field] != record.value(field, json(nullptr)))
      throw FleetError(409, "activity linkage does not match the logical execution");
  if (!fact.contains("sourceSequence") || !fact["sourceSequence"].is_number_integer() ||
      fact["sourceSequence"].get<std::int64_t>() < 1)
    throw FleetError(400, "activity requires a positive sourceSequence");
  auto event_id = string_field(fact, "eventId");
  auto sequence = fact["sourceSequence"].get<std::uint64_t>();
  auto previous = record.value("sourceSequence", std::uint64_t{0});
  if (sequence <= previous) {
    if (sequence < previous)
      return {
          {"record", record}, {"eventId", event_id}, {"acknowledged", true}, {"superseded", true}};
    if (sequence == previous && record.value("lastActivityEventId", "") == event_id)
      return {{"record", record}, {"eventId", event_id}, {"acknowledged", true}};
    throw FleetError(409, "stale worker activity; reconcile source cursor");
  }
  auto activity = string_field(event, "activity");
  static const std::set<std::string> activities{"model_working", "tool_running", "waiting_approval",
                                                "waiting_input", "idle",         "disconnected",
                                                "unknown"};
  if (!activities.contains(activity)) throw FleetError(400, "unsupported worker activity");
  if (activity != "unknown" && activity != "disconnected" && record["claimStatus"] != "claimed" &&
      record["claimStatus"] != "reserved")
    throw FleetError(409, "worker activity has no current admission");
  auto observed_at = string_field(event, "observedAt");
  const bool cleaned =
      activity == "idle" && event.value("backgroundCleanup", json(nullptr)) == "confirmed_empty";
  const auto expected_turn = record.value("expectedProviderTurnId", json(nullptr));
  if (cleaned && !expected_turn.is_null() &&
      event.value("providerTurnId", json(nullptr)) != expected_turn)
    throw FleetError(409, "cleanup does not confirm the latest admitted provider turn");
  record["sourceSequence"] = sequence;
  record["lastActivityEventId"] = event_id;
  record["lastActivityAt"] = observed_at;
  record["activity"] = activity;
  record["observationState"] = "observed";
  record["lastActivityReceivedAt"] = now_iso8601();
  record["waitingReason"] = event.value("waitingReason", json(nullptr));
  // Cleanup evidence applies only to this observation. A later turn or unknown
  // observation must not inherit a previous turn's empty process inventory.
  record["backgroundCleanup"] = cleaned ? json("confirmed_empty") : json(nullptr);
  for (const auto* field : {"stage", "providerThreadId", "providerTurnId", "outcome"})
    if (event.contains(field)) record[field] = event[field];
  bool control_transition = false;
  const auto status = record["status"].get<std::string>();
  if ((activity == "model_working" || activity == "tool_running") &&
      (record["claimStatus"] == "reserved" || record["claimStatus"] == "claimed")) {
    if (record.contains("taskId") &&
        !store_.observe_hmas_fleet_start(record["taskId"], canonical_claim(record)))
      throw FleetError(409, "worker does not own the canonical task claim");
    control_transition = record["claimStatus"] == "reserved";
    record["claimStatus"] = "claimed";
    if (status != "cancelling" && status != "interrupting") record["status"] = "running";
  } else if (activity == "idle") {
    const auto outcome = event.value("outcome", "");
    if ((status == "cancelling" && outcome == "cancelled") ||
        (status == "interrupting" && outcome == "interrupted")) {
      if (event.value("commandId", "") != record.value("stopCommandId", ""))
        throw FleetError(409, "stop outcome does not match the current stop command");
      if (record["backgroundCleanup"] != "confirmed_empty")
        throw FleetError(409, "stop requires confirmed empty background process inventory");
      record["status"] = outcome;
      record["claimStatus"] = "released";
      for (auto& command : document["commands"])
        if (command["command"]["commandId"] == record["stopCommandId"])
          command["status"] = "completed";
      control_transition = true;
    } else if (status != "cancelling" && status != "interrupting") {
      record["status"] = "idle";
    }
  } else if (activity == "waiting_input" || activity == "waiting_approval") {
    if (status != "cancelling" && status != "interrupting") record["status"] = "waiting";
  }
  if (control_transition) {
    persist_(entry, std::move(document), "worker.claim");
  } else {
    // Observability is not a GitHub-per-packet write. The next confirmed
    // control transition checkpoints the latest observed metadata.
    entry.document["record"] = std::move(record);
  }
  return {{"record", entry.document["record"]}, {"eventId", event_id}, {"acknowledged", true}};
}

json FleetService::resolve(const std::string& kind, const std::string& id, const json& body,
                           const std::string& resolution_key) {
  if (resolution_key_.empty() || !orchestrator_)
    throw FleetError(503, "manual Fleet resolution is not enabled");
  if (resolution_key.size() != resolution_key_.size() ||
      CRYPTO_memcmp(resolution_key.data(), resolution_key_.data(), resolution_key.size()) != 0)
    throw FleetError(403, "operator resolution credential required");
  std::lock_guard lock(mutex_);
  load_();
  auto& entry = find_(kind, id);
  auto document = entry.document;
  auto& record = document["record"];
  if (!record.contains("taskId")) throw FleetError(409, "resolution requires a canonical task");
  if (!body.contains("generation") || body["generation"] != record["generation"])
    throw FleetError(409, "stale resolution generation");
  json decision = {{"provenance", "manual"}, {"verifiedApproval", false}};
  for (const auto* field : {"decisionId", "outcome", "decision", "reviewerId", "evidenceRef"})
    decision[field] = string_field(body, field);
  decision["generation"] = record["generation"];
  const auto outcome = decision["outcome"].get<std::string>();
  if ((outcome != "completed" && outcome != "failed") ||
      decision["decision"] !=
          (outcome == "completed" ? "approve_completion" : "reject_completion") ||
      decision["reviewerId"] == record["agentId"])
    throw FleetError(400, "an explicit independent manual review decision is required");
  if (record.contains("resolution")) {
    if (record["resolution"] != decision)
      throw FleetError(409, "resolution identity or decision changed");
    return record;
  }
  auto task = store_.get_hmas_task(record["taskId"]);
  if (!task || task->fleet_claim != canonical_claim(record))
    throw FleetError(409, "canonical task claim does not match");
  const bool confirmed = task->fleet_resolution == decision;
  if (!confirmed && (record.value("activity", "unknown") != "idle" ||
                     record.value("observationState", "") != "observed" ||
                     record.value("backgroundCleanup", json(nullptr)) != "confirmed_empty" ||
                     record["status"] == "cancelling" || record["status"] == "interrupting"))
    throw FleetError(409, "resolution requires confirmed inactive execution");
  for (const auto& command : document["commands"])
    if (command["status"] == "pending" || command["status"] == "accepted")
      throw FleetError(409, "resolution cannot overtake an unacknowledged command");
  auto receipt = record.value("lastCommandReceipt", json::object());
  if (!confirmed && receipt.contains("providerTurnId") &&
      record.value("providerTurnId", json(nullptr)) != receipt["providerTurnId"])
    throw FleetError(409, "inactive observation does not match the latest turn");
  if (!orchestrator_->resolve_fleet_task(record["taskId"], canonical_claim(record), decision))
    throw FleetError(409, "canonical task claim or resolution does not match");
  record["resolution"] = decision;
  record["status"] = outcome;
  record["claimStatus"] = "released";
  persist_(entry, std::move(document), "task.resolved");
  return entry.document["record"];
}

void register_fleet_routes(httplib::Server& server, std::shared_ptr<FleetService> fleet) {
  // These handlers parse HTTP inputs and map service results to responses.
  // FleetService checks admission and ownership and applies state changes.
  // Build routes separate submission, delivery, run claims, facts, and log reads.
  server.Get(R"(/v1/fleet/build-jobs/([A-Za-z0-9_-]+)/logs)",
             [fleet](const httplib::Request& request, httplib::Response& response) {
               reply(response, 200, [&] {
                 std::set<std::string> seen;
                 for (const auto& [name, value] : request.params)
                   if ((name != "stream" && name != "after" && name != "limit") ||
                       !seen.insert(name).second)
                     throw FleetError(400, "unknown or repeated build log query");
                 return fleet->build_logs(
                     request.matches[1],
                     request.has_param("stream") ? request.get_param_value("stream") : "stdout",
                     log_quantity(request, "after", 0), log_quantity(request, "limit", 65536));
               });
             });
  server.Post(R"(/v1/fleet/build-jobs/([A-Za-z0-9_-]+)/deliver)",
              [fleet](const httplib::Request& request, httplib::Response& response) {
                reply(response, 202, [&] {
                  return fleet->deliver_build(request.matches[1], request_body(request));
                });
              });
  server.Post(R"(/v1/fleet/build-jobs/([A-Za-z0-9_-]+)/facts)",
              [fleet](const httplib::Request& request, httplib::Response& response) {
                reply(response, 200, [&] {
                  return fleet->build_fact(request.matches[1], request_body(request),
                                           request.get_header_value("X-Fleet-Build-Key"));
                });
              });
  server.Post(R"(/v1/fleet/build-jobs/([A-Za-z0-9_-]+)/claim-run)",
              [fleet](const httplib::Request& request, httplib::Response& response) {
                reply(response, 200, [&] {
                  return fleet->claim_build_run(request.matches[1], request_body(request),
                                                request.get_header_value("X-Fleet-Build-Key"));
                });
              });
  server.Post("/v1/fleet/build-jobs/submit",
              [fleet](const httplib::Request& request, httplib::Response& response) {
                reply(response, 202, [&] { return fleet->submit_build(request_body(request)); });
              });
  // Project routes expose health and explicit reconciliation.
  server.Get("/v1/fleet/projects", [fleet](const httplib::Request&, httplib::Response& response) {
    reply(response, 200, [&] { return fleet->projects_health(); });
  });
  server.Post("/v1/fleet/projects/reconcile",
              [fleet](const httplib::Request&, httplib::Response& response) {
                reply(response, 200, [&] { return fleet->reconcile_projects(); });
              });
  // The service checks the separate operator credential for manual resolution.
  server.Post(R"(/v1/fleet/(sessions|executions|build-jobs)/([A-Za-z0-9_-]+)/resolve)",
              [fleet](const httplib::Request& request, httplib::Response& response) {
                reply(response, 200, [&] {
                  return fleet->resolve(request.matches[1], request.matches[2],
                                        request_body(request),
                                        request.get_header_value("X-Fleet-Resolution-Key"));
                });
              });
  // Command and event routes expose status and pass worker facts to the service.
  server.Get(R"(/v1/fleet/commands/([A-Za-z0-9_-]+))",
             [fleet](const httplib::Request& request, httplib::Response& response) {
               reply(response, 200, [&] { return fleet->get_command(request.matches[1]); });
             });
  server.Post(
      "/v1/fleet/events", [fleet](const httplib::Request& request, httplib::Response& response) {
        reply(response, 200, [&] {
          auto fact = request_body(request);
          return fleet->on_worker_event("hi.fleet.events." + string_field(fact, "workerId"), fact);
        });
      });
  server.Get("/v1/fleet/events",
             [fleet](const httplib::Request& request, httplib::Response& response) {
               reply(response, 200, [&] {
                 auto cursor = request.has_param("after") ? request.get_param_value("after") : "0";
                 if (cursor.empty() || cursor.find_first_not_of("0123456789") != std::string::npos)
                   throw FleetError(400, "invalid event cursor");
                 try {
                   return fleet->events(std::stoull(cursor));
                 } catch (const std::out_of_range&) {
                   throw FleetError(400, "invalid event cursor");
                 }
               });
             });
  // Shared resource routes delegate record access and control to the service.
  server.Get(R"(/v1/fleet/(pools|workers|sessions|executions|build-jobs))",
             [fleet](const httplib::Request& request, httplib::Response& response) {
               reply(response, 200, [&] { return fleet->list(request.matches[1]); });
             });
  server.Get(R"(/v1/fleet/(pools|workers|sessions|executions|build-jobs)/([A-Za-z0-9_-]+))",
             [fleet](const httplib::Request& request, httplib::Response& response) {
               reply(response, 200,
                     [&] { return fleet->get(request.matches[1], request.matches[2]); });
             });
  server.Post(R"(/v1/fleet/(pools|workers|sessions|executions|build-jobs))",
              [fleet](const httplib::Request& request, httplib::Response& response) {
                reply(response, 201,
                      [&] { return fleet->create(request.matches[1], request_body(request)); });
              });
  server.Post(
      R"(/v1/fleet/(pools|workers|sessions|executions|build-jobs)/([A-Za-z0-9_-]+)/(start|input|respond|interrupt|cancel|resume|drain|run-stage|ack))",
      [fleet](const httplib::Request& request, httplib::Response& response) {
        auto operation = request.matches[3].str();
        reply(response, operation == "ack" ? 200 : 202, [&] {
          auto body = request_body(request);
          if (operation == "ack")
            return fleet->acknowledge(request.matches[1], request.matches[2], body);
          return fleet->command(request.matches[1], request.matches[2], operation, body);
        });
      });
}
}  // namespace agamemnon
