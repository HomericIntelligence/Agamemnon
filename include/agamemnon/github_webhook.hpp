#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "nlohmann/json.hpp"

namespace agamemnon {

/// Constant-time HMAC-SHA-256 verification of GitHub's X-Hub-Signature-256 header.
/// header_value example: "sha256=ab12...". Empty secret -> always false.
bool verify_github_signature(std::string_view secret, std::string_view header_value,
                             std::string_view raw_body);

/// Normalized issues-event view consumed by Store::apply_github_event.
struct NormalizedEvent {
  std::string action;          // opened | edited | closed | reopened | labeled | unlabeled
  std::string entity_label;    // agamemnon-agent | -team | -task | -fault
  nlohmann::json issue_shape;  // {"number": N, "body": "..."}  (matches parse_issue_entity_)
  std::string updated_at;      // RFC 3339 from payload.issue.updated_at (may be empty)
};

/// Returns nullopt for ignored actions (assigned, milestoned, etc.) or payloads
/// lacking required fields / an agamemnon-* label.
std::optional<NormalizedEvent> normalize_issues_event(const nlohmann::json& payload);

/// Normalized issue event consumed by factory intake (Odysseus ADR-027).
struct FactoryIssueEvent {
  std::string action;
  std::string repository;
  int issue = 0;
  std::vector<std::string> labels;
  std::vector<std::string> assignees;
  std::string updated_at;
};

/// Extract the factory-relevant view of an issues webhook payload. Returns
/// nullopt when the payload lacks required fields or the action cannot alter
/// factory eligibility.
std::optional<FactoryIssueEvent> normalize_factory_issue_event(const nlohmann::json& payload);

/// Normalized pull_request event consumed to detect a changed PR head or base.
struct FactoryPullRequestEvent {
  std::string action;
  std::string repository;
  int pull_request = 0;
  std::string head_sha;
  std::string base_ref;
  std::string base_sha;
};

/// Extract the factory-relevant view of a pull_request webhook payload.
/// Returns nullopt when the payload lacks identity, head, or base fields.
std::optional<FactoryPullRequestEvent> normalize_factory_pull_request_event(
    const nlohmann::json& payload);

/// Normalized issue_comment event consumed to ingest GitHub clarification
/// answers. Only newly created comments on an issue are supported.
struct FactoryIssueCommentEvent {
  std::string action;
  std::string repository;
  int issue = 0;
  std::string body;
  std::string author_login;
  std::string author_association;
};

/// Extract the factory-relevant view of an issue_comment webhook payload.
/// Returns nullopt when the payload lacks identity, author, body, or is not a
/// created comment.
std::optional<FactoryIssueCommentEvent> normalize_factory_issue_comment_event(
    const nlohmann::json& payload);

/// Structured answer parsed from an explicit GitHub issue comment. The comment
/// must carry the "### Factory clarification answer" heading followed by
/// Question ID, Scope revision, optional Changes requirements metadata, and
/// non-empty answer text.
struct FactoryClarificationAnswerComment {
  std::string question_id;
  std::string scope_revision;
  bool changes_requirements = false;
  std::string answer;
};

/// Parse an explicit factory clarification answer comment. Returns nullopt for
/// unrelated comments and malformed answer blocks.
std::optional<FactoryClarificationAnswerComment> parse_factory_clarification_answer_comment(
    std::string_view body);

}  // namespace agamemnon
