#include "agamemnon/factory_pipeline.hpp"

#include <array>
#include <utility>

namespace agamemnon {

namespace {

constexpr std::string_view kClarificationLabel = "attention:clarification";

struct StateLabel {
  FactoryState state;
  std::string_view label;
};

constexpr std::array<StateLabel, 9> kStateLabels = {{
    {FactoryState::NeedsResearch, "state:needs-research"},
    {FactoryState::ResearchNoGo, "state:research-no-go"},
    {FactoryState::ResearchGo, "state:research-go"},
    {FactoryState::NeedsPlan, "state:needs-plan"},
    {FactoryState::PlanNoGo, "state:plan-no-go"},
    {FactoryState::PlanGo, "state:plan-go"},
    {FactoryState::ImplementationNoGo, "state:implementation-no-go"},
    {FactoryState::ImplementationGo, "state:implementation-go"},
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
  if (!parse_factory_state(request.requested_stage).has_value())
    return WorkRequestError::UnknownStage;
  if (request.type == WorkRequestType::Rework && request.findings_ref.empty())
    return WorkRequestError::MissingFindings;
  if (request.type == WorkRequestType::Clarification && request.clarification_id.empty())
    return WorkRequestError::MissingClarification;
  if (!claim.claim_active) return WorkRequestError::ClaimInactive;
  if (request.attempt_generation != claim.generation) return WorkRequestError::StaleGeneration;
  if (request.artifact != claim.artifact) return WorkRequestError::ArtifactMismatch;
  return WorkRequestError::None;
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
