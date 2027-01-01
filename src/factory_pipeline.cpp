#include "agamemnon/factory_pipeline.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <utility>

namespace agamemnon {

namespace {

constexpr std::string_view kClarificationLabel = "attention:clarification";

struct StateLabel {
  FactoryState state;
  std::string_view label;
};

constexpr std::array<StateLabel, 10> kStateLabels = {{
    {FactoryState::NeedsResearch, "state:needs-research"},
    {FactoryState::ResearchNoGo, "state:research-no-go"},
    {FactoryState::ResearchGo, "state:research-go"},
    {FactoryState::NeedsPlan, "state:needs-plan"},
    {FactoryState::PlanNoGo, "state:plan-no-go"},
    {FactoryState::PlanGo, "state:plan-go"},
    {FactoryState::ImplementationNoGo, "state:implementation-no-go"},
    {FactoryState::ImplementationGo, "state:implementation-go"},
    {FactoryState::NeedsHuman, "state:needs-human"},
    {FactoryState::Skip, "state:skip"},
}};

void set_error(LabelSetError* error, LabelSetError value) {
  if (error) *error = value;
}

void set_error(ClarificationAnswerError* error, ClarificationAnswerError value) {
  if (error) *error = value;
}

}  // namespace

std::string factory_state_label(FactoryState state) {
  for (const auto& entry : kStateLabels)
    if (entry.state == state) return std::string(entry.label);
  return {};
}

std::optional<FactoryState> parse_factory_state(std::string_view label) {
  for (const auto& entry : kStateLabels)
    if (entry.label == label) return entry.state;
  return std::nullopt;
}

std::optional<FactoryLabels> parse_factory_labels(const std::vector<std::string>& labels,
                                                  LabelSetError* error) {
  std::optional<FactoryState> found;
  bool clarification = false;
  for (const auto& label : labels) {
    if (label == kClarificationLabel) clarification = true;
    if (!std::string_view(label).starts_with("state:")) continue;
    const auto parsed = parse_factory_state(label);
    if (!parsed) {
      set_error(error, LabelSetError::UnknownState);
      return std::nullopt;
    }
    if (found) {
      set_error(error, LabelSetError::DuplicateState);
      return std::nullopt;
    }
    found = parsed;
  }
  if (!found) {
    set_error(error, LabelSetError::MissingState);
    return std::nullopt;
  }
  set_error(error, LabelSetError::None);
  return FactoryLabels{*found, clarification};
}

std::optional<WorkRoute> admission_for_state(FactoryState state) {
  switch (state) {
    case FactoryState::NeedsResearch:
      return WorkRoute{FactoryRole::Research, FactoryState::NeedsResearch, false};
    case FactoryState::ResearchNoGo:
      return WorkRoute{FactoryRole::Research, FactoryState::NeedsResearch, true};
    case FactoryState::ResearchGo:
      return WorkRoute{FactoryRole::Plan, FactoryState::NeedsPlan, false};
    case FactoryState::NeedsPlan:
      return WorkRoute{FactoryRole::Plan, FactoryState::NeedsPlan, false};
    case FactoryState::PlanNoGo:
      return WorkRoute{FactoryRole::Plan, FactoryState::NeedsPlan, true};
    case FactoryState::PlanGo:
      return WorkRoute{FactoryRole::Implementation, FactoryState::PlanGo, false};
    case FactoryState::ImplementationNoGo:
      return WorkRoute{FactoryRole::Implementation, FactoryState::PlanGo, true};
    case FactoryState::ImplementationGo:
      return WorkRoute{FactoryRole::DriveGreen, FactoryState::ImplementationGo, false};
    case FactoryState::NeedsHuman:
    case FactoryState::Skip:
      return std::nullopt;
  }
  return std::nullopt;
}

bool is_active_work_state(FactoryState state) {
  switch (state) {
    case FactoryState::NeedsResearch:
    case FactoryState::NeedsPlan:
    case FactoryState::PlanGo:
    case FactoryState::ImplementationGo:
      return true;
    default:
      return false;
  }
}

FactoryState label_for_verdict(VerdictKind kind) {
  switch (kind) {
    case VerdictKind::ResearchGo:
      return FactoryState::ResearchGo;
    case VerdictKind::ResearchNoGo:
      return FactoryState::ResearchNoGo;
    case VerdictKind::PlanGo:
      return FactoryState::PlanGo;
    case VerdictKind::PlanNoGo:
      return FactoryState::PlanNoGo;
    case VerdictKind::ImplementationGo:
      return FactoryState::ImplementationGo;
    case VerdictKind::ImplementationNoGo:
      return FactoryState::ImplementationNoGo;
  }
  return FactoryState::Skip;
}

ArtifactKind expected_artifact_kind(VerdictKind kind) {
  switch (kind) {
    case VerdictKind::ResearchGo:
    case VerdictKind::ResearchNoGo:
      return ArtifactKind::ResearchDigest;
    case VerdictKind::PlanGo:
    case VerdictKind::PlanNoGo:
      return ArtifactKind::PlanDigest;
    case VerdictKind::ImplementationGo:
    case VerdictKind::ImplementationNoGo:
      return ArtifactKind::PullRequestHead;
  }
  return ArtifactKind::ResearchDigest;
}

std::optional<VerdictError> validate_verdict(const Verdict& verdict,
                                             std::string_view current_artifact) {
  if (verdict.artifact.empty()) return VerdictError::MissingBinding;
  if (verdict.artifact_kind != expected_artifact_kind(verdict.kind))
    return VerdictError::WrongArtifactKind;
  if (verdict.reviewer.empty() || verdict.reviewer == verdict.author)
    return VerdictError::SelfReview;
  if (verdict.artifact != current_artifact) return VerdictError::StaleArtifact;
  return VerdictError::None;
}

DefectRoute route_defect(FindingScope scope) {
  switch (scope) {
    case FindingScope::Implementation:
      return DefectRoute{VerdictKind::ImplementationNoGo, FactoryState::ImplementationNoGo,
                         FactoryRole::Implementation};
    case FindingScope::Plan:
      return DefectRoute{VerdictKind::PlanNoGo, FactoryState::PlanNoGo, FactoryRole::Plan};
    case FindingScope::Requirements:
      return DefectRoute{VerdictKind::ResearchNoGo, FactoryState::ResearchNoGo,
                         FactoryRole::Research};
  }
  return {};
}

Approvals invalidate_downstream(FindingScope scope, Approvals current) {
  switch (scope) {
    case FindingScope::Implementation:
      current.implementation = false;
      break;
    case FindingScope::Plan:
      current.plan = false;
      current.implementation = false;
      break;
    case FindingScope::Requirements:
      current.research = false;
      current.plan = false;
      current.implementation = false;
      break;
  }
  return current;
}

std::optional<WorkRequestError> validate_work_request(const WorkRequest& request,
                                                      const ClaimContext& claim) {
  if (request.id.empty() || request.repository.empty() || request.issue <= 0 ||
      request.parent_task.empty())
    return WorkRequestError::MissingIdentity;
  if (request.requester_agent.empty() || request.requester_role.empty() ||
      request.requester_session.empty() || request.requester_worker.empty())
    return WorkRequestError::MissingRequester;
  const auto stage = parse_factory_state(request.requested_stage);
  if (!stage.has_value()) return WorkRequestError::UnknownStage;
  const auto route = admission_for_state(*stage);
  if (!route.has_value()) return WorkRequestError::UnknownStage;
  std::string expected_role;
  switch (route->role) {
    case FactoryRole::Research:
      expected_role = "research";
      break;
    case FactoryRole::Plan:
      expected_role = "plan";
      break;
    case FactoryRole::Implementation:
      expected_role = "implementation";
      break;
    case FactoryRole::DriveGreen:
      expected_role = "drive-green";
      break;
  }
  if (request.requested_role.empty()) return WorkRequestError::UnknownRole;
  if (request.requested_role != "research" && request.requested_role != "plan" &&
      request.requested_role != "implementation" && request.requested_role != "drive-green")
    return WorkRequestError::UnknownRole;
  if (request.requested_role != expected_role) return WorkRequestError::RoleMismatch;
  if (!claim.role.empty() && request.requester_role != claim.role)
    return WorkRequestError::RoleMismatch;
  // A review runs in a fresh agent session under the same worker claim, so
  // bind the requester worker (and role above) rather than the stage session.
  if (!claim.worker_id.empty() && request.requester_worker != claim.worker_id)
    return WorkRequestError::RequesterMismatch;
  if (request.requested_budget < 1) return WorkRequestError::InvalidBudget;
  if (request.requested_budget > claim.max_budget) return WorkRequestError::BudgetExceeded;
  if (request.type == WorkRequestType::Rework && request.findings_ref.empty())
    return WorkRequestError::MissingFindings;
  if (request.type == WorkRequestType::Rework && request.scope.empty())
    return WorkRequestError::MissingScope;
  if (request.type == WorkRequestType::Clarification && request.clarification_id.empty())
    return WorkRequestError::MissingClarification;
  if (request.causation_id.empty() || request.correlation_id.empty())
    return WorkRequestError::MissingTracing;
  if (claim.claim_expired) return WorkRequestError::ClaimExpired;
  if (!claim.claim_active) return WorkRequestError::ClaimInactive;
  if (request.lease_id != claim.lease_id) return WorkRequestError::LeaseMismatch;
  if (request.attempt_generation != claim.generation) return WorkRequestError::StaleGeneration;
  if (request.artifact != claim.artifact) return WorkRequestError::ArtifactMismatch;
  return WorkRequestError::None;
}

MergePolicyDecision classify_merge_risk(const std::vector<std::string>& paths, bool model_escalated,
                                        const std::vector<std::string>& protected_paths) {
  std::set<std::string> reasons;
  if (model_escalated) reasons.insert("model_escalated");
  if (paths.empty()) reasons.insert("no_changed_paths");
  if (paths.size() > 4096) reasons.insert("file_limit");
  auto add_if_matches = [&](const std::string& path, const std::string& prefix) {
    if (path == prefix) return true;
    if (!prefix.empty() && prefix.back() == '/') return path.starts_with(prefix);
    return path.starts_with(prefix + "/");
  };
  auto secret_path = [](const std::string& path) {
    for (size_t start = 0; start <= path.size();) {
      const auto next = path.find('/', start);
      auto segment =
          path.substr(start, next == std::string::npos ? std::string::npos : next - start);
      for (auto& c : segment) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (segment == "secrets" || segment == ".secrets") return true;
      if (next == std::string::npos) break;
      start = next + 1;
    }
    const auto slash = path.rfind('/');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    std::string lower = name;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto ends_with = [&](std::string_view suffix) {
      return lower.size() >= suffix.size() &&
             lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    auto starts_with = [&](std::string_view prefix) {
      return lower.size() >= prefix.size() && lower.compare(0, prefix.size(), prefix) == 0;
    };
    if (lower == ".env" || starts_with(".env.") || ends_with(".env") ||
        starts_with("credentials.") || starts_with("secrets.") ||
        (lower.find("secret") != std::string::npos && lower.find('.') != std::string::npos))
      return true;
    for (std::string_view ext :
         {".pem", ".key", ".p12", ".pfx", ".jks", ".keystore", ".truststore"})
      if (ends_with(ext)) return true;
    return false;
  };
  for (const auto& raw : paths) {
    const bool valid = !raw.empty() && raw.size() <= 4096 && raw.front() != '/' &&
                       raw.find('\\') == std::string::npos && raw.find('\0') == std::string::npos;
    bool segments_ok = valid;
    size_t start = 0;
    while (segments_ok) {
      const auto next = raw.find('/', start);
      const auto segment =
          raw.substr(start, next == std::string::npos ? std::string::npos : next - start);
      if (segment.empty() || segment == "." || segment == "..") segments_ok = false;
      if (next == std::string::npos) break;
      start = next + 1;
    }
    if (!segments_ok) {
      reasons.insert("invalid_path");
      continue;
    }
    if (raw == ".gitmodules" || raw.starts_with("docs/adr/") ||
        raw.starts_with(".github/workflows/") || raw.starts_with("configs/nats/") ||
        raw.starts_with("configs/nomad/") ||
        std::any_of(protected_paths.begin(), protected_paths.end(),
                    [&](const std::string& prefix) { return add_if_matches(raw, prefix); })) {
      reasons.insert("protected_path");
    } else if (secret_path(raw)) {
      reasons.insert("secret_path");
    }
  }
  MergePolicyDecision decision;
  decision.reasons.assign(reasons.begin(), reasons.end());
  decision.autonomous = decision.reasons.empty();
  return decision;
}

MergeGateDecision evaluate_merge_gate(const MergeGateReadback& readback,
                                      const std::string& expected_head,
                                      const std::string& expected_merged_sha,
                                      const std::string& expected_auto_merge_actor,
                                      const std::string& expected_base_ref,
                                      const std::string& expected_base_sha) {
  std::set<std::string> reasons;
  if (!readback.merged) reasons.insert("pull_request_not_merged");
  if (readback.head_sha != expected_head) reasons.insert("stale_pr_head");
  if (!expected_merged_sha.empty() && readback.merge_commit_sha != expected_merged_sha)
    reasons.insert("merge_sha_mismatch");
  if (!expected_base_ref.empty() && readback.base_ref != expected_base_ref)
    reasons.insert("pr_base_ref_mismatch");
  if (!expected_base_sha.empty() && readback.base_sha != expected_base_sha)
    reasons.insert("pr_base_sha_mismatch");
  if (!readback.checks_complete) reasons.insert("checks_incomplete");
  auto check_passes = [](const MergeGateCheck& check) {
    return check.status == "COMPLETED" &&
           (check.conclusion == "SUCCESS" || check.conclusion == "SKIPPED" ||
            check.conclusion == "NEUTRAL");
  };
  for (const auto& required : readback.required_checks) {
    bool found = false;
    bool failed = false;
    for (const auto& check : readback.checks) {
      if (check.name != required) continue;
      found = true;
      if (!check_passes(check)) failed = true;
    }
    if (!found)
      reasons.insert("required_check_missing:" + required);
    else if (failed)
      reasons.insert("required_check_failed:" + required);
  }
  if (!readback.review_threads_complete) reasons.insert("review_threads_incomplete");
  if (readback.unresolved_review_threads > 0) reasons.insert("unresolved_review_threads");
  if (readback.required_approving_reviews > 0) {
    if (!readback.reviews_complete) reasons.insert("reviews_incomplete");
    if (readback.approving_reviews < readback.required_approving_reviews)
      reasons.insert("required_reviews_missing");
  }
  if (readback.required_signatures && !readback.signature_valid)
    reasons.insert("signature_required");
  if (readback.requires_merge_queue && !readback.merge_queue_used)
    reasons.insert("merge_queue_required");
  if (readback.auto_merge_enabled &&
      (expected_auto_merge_actor.empty() || readback.auto_merge_actor != expected_auto_merge_actor))
    reasons.insert("auto_merge_owner_mismatch");
  MergeGateDecision decision;
  decision.reasons.assign(reasons.begin(), reasons.end());
  decision.approved = decision.reasons.empty();
  return decision;
}

FactoryIssueEligibilityDecision evaluate_factory_issue_eligibility(
    const FactoryIssueReadback& readback, const std::string& repository,
    FactoryState expected_state, const std::string& factory_assignee,
    const std::vector<std::string>& allowed_repositories) {
  std::set<std::string> reasons;
  if (allowed_repositories.empty() ||
      std::find(allowed_repositories.begin(), allowed_repositories.end(), repository) ==
          allowed_repositories.end())
    reasons.insert("repository_not_allowed");
  if (factory_assignee.empty() || std::find(readback.assignees.begin(), readback.assignees.end(),
                                            factory_assignee) == readback.assignees.end())
    reasons.insert("not_assigned_to_factory");
  if (readback.state != "open") reasons.insert("issue_not_open");
  LabelSetError label_error = LabelSetError::None;
  const auto parsed = parse_factory_labels(readback.labels, &label_error);
  if (!parsed) {
    switch (label_error) {
      case LabelSetError::MissingState:
        reasons.insert("missing_state_label");
        break;
      case LabelSetError::DuplicateState:
        reasons.insert("duplicate_state_label");
        break;
      case LabelSetError::UnknownState:
        reasons.insert("unknown_state_label");
        break;
      case LabelSetError::None:
        reasons.insert("invalid_labels");
        break;
    }
  } else if (parsed->state != expected_state) {
    reasons.insert("state_label_mismatch");
  }
  FactoryIssueEligibilityDecision decision;
  decision.reasons.assign(reasons.begin(), reasons.end());
  decision.eligible = decision.reasons.empty();
  return decision;
}

std::optional<ClarificationOutcome> resolve_clarification_answer(const ClarificationState& question,
                                                                 const ClarificationAnswer& answer,
                                                                 ClarificationAnswerError* error) {
  if (answer.question_id != question.question_id) {
    set_error(error, ClarificationAnswerError::UnknownQuestion);
    return std::nullopt;
  }
  if (question.answered || question.superseded) {
    set_error(error, ClarificationAnswerError::QuestionNotPending);
    return std::nullopt;
  }
  if (answer.question_scope_revision != question.question_scope_revision) {
    set_error(error, ClarificationAnswerError::ScopeMismatch);
    return std::nullopt;
  }
  set_error(error, ClarificationAnswerError::None);
  ClarificationOutcome outcome;
  if (answer.changes_requirements) {
    outcome.resume = false;
    outcome.reroute_to_research = true;
    outcome.invalidate_research = true;
    outcome.invalidate_plan = true;
    outcome.invalidate_implementation = true;
    outcome.next_state = FactoryState::NeedsResearch;
    return outcome;
  }
  outcome.resume = true;
  outcome.next_state = question.saved_state;
  return outcome;
}

}  // namespace agamemnon
