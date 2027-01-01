#include "agamemnon/factory_pipeline.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace agamemnon::test {

namespace {

constexpr std::array<FactoryState, 10> kAllStates = {
    FactoryState::NeedsResearch,      FactoryState::ResearchNoGo,
    FactoryState::ResearchGo,         FactoryState::NeedsPlan,
    FactoryState::PlanNoGo,           FactoryState::PlanGo,
    FactoryState::ImplementationNoGo, FactoryState::ImplementationGo,
    FactoryState::NeedsHuman,         FactoryState::Skip,
};

Verdict make_verdict(VerdictKind kind, std::string artifact) {
  Verdict v;
  v.kind = kind;
  v.artifact_kind = expected_artifact_kind(kind);
  v.artifact = std::move(artifact);
  v.reviewer = "reviewer-agent";
  v.author = "author-agent";
  return v;
}

ClarificationState make_clarification(std::string id, std::string scope, FactoryState saved) {
  ClarificationState q;
  q.question_id = std::move(id);
  q.question_scope_revision = std::move(scope);
  q.saved_state = saved;
  return q;
}

}  // namespace

// ── Label vocabulary ────────────────────────────────────────────────────────

TEST(FactoryPipelineTest, EveryStateHasCanonicalLabelAndRoundTrips) {
  for (FactoryState state : kAllStates) {
    const std::string label = factory_state_label(state);
    ASSERT_TRUE(label.starts_with("state:")) << label;
    const auto parsed = parse_factory_state(label);
    ASSERT_TRUE(parsed.has_value()) << label;
    EXPECT_EQ(*parsed, state) << label;
  }
}

TEST(FactoryPipelineTest, CanonicalLabelStringsMatchContract) {
  EXPECT_EQ(factory_state_label(FactoryState::NeedsResearch), "state:needs-research");
  EXPECT_EQ(factory_state_label(FactoryState::ResearchNoGo), "state:research-no-go");
  EXPECT_EQ(factory_state_label(FactoryState::ResearchGo), "state:research-go");
  EXPECT_EQ(factory_state_label(FactoryState::NeedsPlan), "state:needs-plan");
  EXPECT_EQ(factory_state_label(FactoryState::PlanNoGo), "state:plan-no-go");
  EXPECT_EQ(factory_state_label(FactoryState::PlanGo), "state:plan-go");
  EXPECT_EQ(factory_state_label(FactoryState::ImplementationNoGo), "state:implementation-no-go");
  EXPECT_EQ(factory_state_label(FactoryState::ImplementationGo), "state:implementation-go");
  EXPECT_EQ(factory_state_label(FactoryState::NeedsHuman), "state:needs-human");
  EXPECT_EQ(factory_state_label(FactoryState::Skip), "state:skip");
}

TEST(FactoryPipelineTest, UnknownStateLabelIsRejected) {
  EXPECT_FALSE(parse_factory_state("state:needs-clarification").has_value());
  EXPECT_FALSE(parse_factory_state("state:needs-review").has_value());
  EXPECT_FALSE(parse_factory_state("factory:ready").has_value());
  EXPECT_FALSE(parse_factory_state("").has_value());
}

TEST(FactoryPipelineTest, ParseLabelsRequiresExactlyOneKnownState) {
  LabelSetError error = LabelSetError::None;
  const auto ok = parse_factory_labels({"bug", "state:needs-research"}, &error);
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(ok->state, FactoryState::NeedsResearch);
  EXPECT_FALSE(ok->clarification);
  EXPECT_EQ(error, LabelSetError::None);

  EXPECT_FALSE(parse_factory_labels({"bug"}, &error).has_value());
  EXPECT_EQ(error, LabelSetError::MissingState);

  EXPECT_FALSE(
      parse_factory_labels({"state:needs-research", "state:needs-plan"}, &error).has_value());
  EXPECT_EQ(error, LabelSetError::DuplicateState);

  EXPECT_FALSE(parse_factory_labels({"state:needs-research", "state:bogus"}, &error).has_value());
  EXPECT_EQ(error, LabelSetError::UnknownState);
}

TEST(FactoryPipelineTest, ClarificationAttentionIsOrthogonalToSavedState) {
  LabelSetError error = LabelSetError::None;
  const auto labels = parse_factory_labels({"state:plan-go", "attention:clarification"}, &error);
  ASSERT_TRUE(labels.has_value());
  EXPECT_EQ(error, LabelSetError::None);
  EXPECT_EQ(labels->state, FactoryState::PlanGo);
  EXPECT_TRUE(labels->clarification);
}

// ── Admission routing and rework edges ──────────────────────────────────────

TEST(FactoryPipelineTest, NeedsResearchAdmitsFreshResearch) {
  const auto route = admission_for_state(FactoryState::NeedsResearch);
  ASSERT_TRUE(route.has_value());
  EXPECT_EQ(route->role, FactoryRole::Research);
  EXPECT_EQ(route->work_state, FactoryState::NeedsResearch);
  EXPECT_FALSE(route->is_rework);
}

TEST(FactoryPipelineTest, NeedsPlanAdmitsPlanningWithoutResearch) {
  const auto route = admission_for_state(FactoryState::NeedsPlan);
  ASSERT_TRUE(route.has_value());
  EXPECT_EQ(route->role, FactoryRole::Plan);
  EXPECT_EQ(route->work_state, FactoryState::NeedsPlan);
  EXPECT_FALSE(route->is_rework);
}

TEST(FactoryPipelineTest, ResearchVerdictsRouteToResearchReworkOrPlanning) {
  const auto rework = admission_for_state(FactoryState::ResearchNoGo);
  ASSERT_TRUE(rework.has_value());
  EXPECT_EQ(rework->role, FactoryRole::Research);
  EXPECT_EQ(rework->work_state, FactoryState::NeedsResearch);
  EXPECT_TRUE(rework->is_rework);

  const auto next = admission_for_state(FactoryState::ResearchGo);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(next->role, FactoryRole::Plan);
  EXPECT_EQ(next->work_state, FactoryState::NeedsPlan);
  EXPECT_FALSE(next->is_rework);
}

TEST(FactoryPipelineTest, PlanVerdictsRouteToPlanReworkOrImplementation) {
  const auto rework = admission_for_state(FactoryState::PlanNoGo);
  ASSERT_TRUE(rework.has_value());
  EXPECT_EQ(rework->role, FactoryRole::Plan);
  EXPECT_EQ(rework->work_state, FactoryState::NeedsPlan);
  EXPECT_TRUE(rework->is_rework);

  const auto next = admission_for_state(FactoryState::PlanGo);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(next->role, FactoryRole::Implementation);
  EXPECT_EQ(next->work_state, FactoryState::PlanGo);
  EXPECT_FALSE(next->is_rework);
}

TEST(FactoryPipelineTest, ImplementationReworkReturnsToImplementationPoolUnderPlanGo) {
  const auto rework = admission_for_state(FactoryState::ImplementationNoGo);
  ASSERT_TRUE(rework.has_value());
  EXPECT_EQ(rework->role, FactoryRole::Implementation);
  EXPECT_EQ(rework->work_state, FactoryState::PlanGo);
  EXPECT_TRUE(rework->is_rework);

  const auto green = admission_for_state(FactoryState::ImplementationGo);
  ASSERT_TRUE(green.has_value());
  EXPECT_EQ(green->role, FactoryRole::DriveGreen);
  EXPECT_EQ(green->work_state, FactoryState::ImplementationGo);
  EXPECT_FALSE(green->is_rework);
}

TEST(FactoryPipelineTest, SkipAndNeedsHumanAdmitNoWork) {
  EXPECT_FALSE(admission_for_state(FactoryState::Skip));
  EXPECT_FALSE(admission_for_state(FactoryState::NeedsHuman));
}

TEST(FactoryPipelineTest, GoStatesNeverRouteBackToPlanning) {
  const auto plan_go = admission_for_state(FactoryState::PlanGo);
  ASSERT_TRUE(plan_go.has_value());
  EXPECT_NE(plan_go->role, FactoryRole::Plan);

  const auto green = admission_for_state(FactoryState::ImplementationGo);
  ASSERT_TRUE(green.has_value());
  EXPECT_NE(green->role, FactoryRole::Plan);
  EXPECT_NE(green->role, FactoryRole::Research);
}

TEST(FactoryPipelineTest, VerdictLabelsAreExactVerdictStates) {
  EXPECT_EQ(label_for_verdict(VerdictKind::ResearchGo), FactoryState::ResearchGo);
  EXPECT_EQ(label_for_verdict(VerdictKind::ResearchNoGo), FactoryState::ResearchNoGo);
  EXPECT_EQ(label_for_verdict(VerdictKind::PlanGo), FactoryState::PlanGo);
  EXPECT_EQ(label_for_verdict(VerdictKind::PlanNoGo), FactoryState::PlanNoGo);
  EXPECT_EQ(label_for_verdict(VerdictKind::ImplementationGo), FactoryState::ImplementationGo);
  EXPECT_EQ(label_for_verdict(VerdictKind::ImplementationNoGo), FactoryState::ImplementationNoGo);
}

TEST(FactoryPipelineTest, ActiveWorkStatesAreTheWorkRequestLabels) {
  EXPECT_TRUE(is_active_work_state(FactoryState::NeedsResearch));
  EXPECT_TRUE(is_active_work_state(FactoryState::NeedsPlan));
  EXPECT_TRUE(is_active_work_state(FactoryState::PlanGo));
  EXPECT_TRUE(is_active_work_state(FactoryState::ImplementationGo));
  EXPECT_FALSE(is_active_work_state(FactoryState::ResearchNoGo));
  EXPECT_FALSE(is_active_work_state(FactoryState::ResearchGo));
  EXPECT_FALSE(is_active_work_state(FactoryState::PlanNoGo));
  EXPECT_FALSE(is_active_work_state(FactoryState::ImplementationNoGo));
  EXPECT_FALSE(is_active_work_state(FactoryState::NeedsHuman));
  EXPECT_FALSE(is_active_work_state(FactoryState::Skip));
}

// ── Verdict binding and reviewer independence ───────────────────────────────

TEST(FactoryPipelineTest, VerdictArtifactKindsAreBoundPerStage) {
  EXPECT_EQ(expected_artifact_kind(VerdictKind::ResearchGo), ArtifactKind::ResearchDigest);
  EXPECT_EQ(expected_artifact_kind(VerdictKind::ResearchNoGo), ArtifactKind::ResearchDigest);
  EXPECT_EQ(expected_artifact_kind(VerdictKind::PlanGo), ArtifactKind::PlanDigest);
  EXPECT_EQ(expected_artifact_kind(VerdictKind::PlanNoGo), ArtifactKind::PlanDigest);
  EXPECT_EQ(expected_artifact_kind(VerdictKind::ImplementationGo), ArtifactKind::PullRequestHead);
  EXPECT_EQ(expected_artifact_kind(VerdictKind::ImplementationNoGo), ArtifactKind::PullRequestHead);
}

TEST(FactoryPipelineTest, VerdictOnCurrentArtifactByIndependentReviewerIsAccepted) {
  const auto error = validate_verdict(
      make_verdict(VerdictKind::ImplementationGo, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, VerdictError::None);
}

TEST(FactoryPipelineTest, StaleDigestOrHeadRejectsVerdict) {
  const auto stale = validate_verdict(make_verdict(VerdictKind::PlanGo, "digest-v1"), "digest-v2");
  ASSERT_TRUE(stale.has_value());
  EXPECT_EQ(*stale, VerdictError::StaleArtifact);

  const auto stale_head =
      validate_verdict(make_verdict(VerdictKind::ImplementationGo, "head-old"), "head-new");
  ASSERT_TRUE(stale_head.has_value());
  EXPECT_EQ(*stale_head, VerdictError::StaleArtifact);
}

TEST(FactoryPipelineTest, WrongArtifactKindRejectsVerdict) {
  Verdict v = make_verdict(VerdictKind::ImplementationGo, "head-1");
  v.artifact_kind = ArtifactKind::PlanDigest;
  const auto error = validate_verdict(v, "head-1");
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, VerdictError::WrongArtifactKind);
}

TEST(FactoryPipelineTest, SelfReviewIsRejected) {
  Verdict v = make_verdict(VerdictKind::PlanGo, "digest-1");
  v.reviewer = v.author;
  const auto error = validate_verdict(v, "digest-1");
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, VerdictError::SelfReview);
}

TEST(FactoryPipelineTest, VerdictWithMissingBindingIsRejected) {
  Verdict v = make_verdict(VerdictKind::ResearchGo, "");
  const auto error = validate_verdict(v, "digest-1");
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, VerdictError::MissingBinding);
}

// ── Finding routing and downstream invalidation ─────────────────────────────

TEST(FactoryPipelineTest, FindingScopeDeterminesUpstreamRoute) {
  const auto implementation = route_defect(FindingScope::Implementation);
  EXPECT_EQ(implementation.verdict, VerdictKind::ImplementationNoGo);
  EXPECT_EQ(implementation.verdict_state, FactoryState::ImplementationNoGo);
  EXPECT_EQ(implementation.role, FactoryRole::Implementation);

  const auto plan = route_defect(FindingScope::Plan);
  EXPECT_EQ(plan.verdict, VerdictKind::PlanNoGo);
  EXPECT_EQ(plan.verdict_state, FactoryState::PlanNoGo);
  EXPECT_EQ(plan.role, FactoryRole::Plan);

  const auto requirements = route_defect(FindingScope::Requirements);
  EXPECT_EQ(requirements.verdict, VerdictKind::ResearchNoGo);
  EXPECT_EQ(requirements.verdict_state, FactoryState::ResearchNoGo);
  EXPECT_EQ(requirements.role, FactoryRole::Research);
}

TEST(FactoryPipelineTest, InvalidationOnlyAffectsDownstreamApprovals) {
  const Approvals all{true, true, true};

  const auto impl = invalidate_downstream(FindingScope::Implementation, all);
  EXPECT_TRUE(impl.research);
  EXPECT_TRUE(impl.plan);
  EXPECT_FALSE(impl.implementation);

  const auto plan = invalidate_downstream(FindingScope::Plan, all);
  EXPECT_TRUE(plan.research);
  EXPECT_FALSE(plan.plan);
  EXPECT_FALSE(plan.implementation);

  const auto requirements = invalidate_downstream(FindingScope::Requirements, all);
  EXPECT_FALSE(requirements.research);
  EXPECT_FALSE(requirements.plan);
  EXPECT_FALSE(requirements.implementation);
}

// ── WorkRequest admission ───────────────────────────────────────────────────

namespace {
WorkRequest make_request(WorkRequestType type = WorkRequestType::Rework) {
  WorkRequest r;
  r.id = "req-1";
  r.repository = "HomericIntelligence/Odysseus";
  r.issue = 42;
  r.parent_task = "task-1";
  r.attempt_generation = "gen-3";
  r.requester_agent = "reviewer-agent";
  r.requester_role = "implementation";
  r.requester_session = "session-1";
  r.requester_worker = "worker-1";
  r.type = type;
  r.requested_stage = "state:implementation-no-go";
  r.requested_role = "implementation";
  r.scope = "implementation";
  r.requested_budget = 1;
  r.artifact = "head-abc";
  r.findings_ref = "review-7";
  r.causation_id = "cause-1";
  r.correlation_id = "task-1";
  return r;
}
}  // namespace

TEST(FactoryPipelineTest, ValidWorkRequestIsAdmitted) {
  const ClaimContext claim{"gen-3", "head-abc", true};
  const auto error = validate_work_request(make_request(), claim);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, WorkRequestError::None);
}

TEST(FactoryPipelineTest, StaleGenerationRejectsWorkRequest) {
  const ClaimContext claim{"gen-4", "head-abc", true};
  const auto error = validate_work_request(make_request(), claim);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, WorkRequestError::StaleGeneration);
}

TEST(FactoryPipelineTest, InactiveClaimRejectsWorkRequest) {
  const ClaimContext claim{"gen-3", "head-abc", false};
  const auto error = validate_work_request(make_request(), claim);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, WorkRequestError::ClaimInactive);
}

TEST(FactoryPipelineTest, ChangedArtifactRejectsWorkRequest) {
  const ClaimContext claim{"gen-3", "head-new", true};
  const auto error = validate_work_request(make_request(), claim);
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(*error, WorkRequestError::ArtifactMismatch);
}

TEST(FactoryPipelineTest, StaleLeaseRejectsWorkRequest) {
  ClaimContext claim{"gen-3", "head-abc", true};
  claim.lease_id = "lease-new";

  WorkRequest missing_lease = make_request();
  EXPECT_EQ(validate_work_request(missing_lease, claim), WorkRequestError::LeaseMismatch);

  WorkRequest old_lease = make_request();
  old_lease.lease_id = "lease-old";
  EXPECT_EQ(validate_work_request(old_lease, claim), WorkRequestError::LeaseMismatch);

  WorkRequest current_lease = make_request();
  current_lease.lease_id = "lease-new";
  EXPECT_EQ(validate_work_request(current_lease, claim), WorkRequestError::None);
}

TEST(FactoryPipelineTest, RequestIdentityAndTypeRequirementsAreEnforced) {
  const ClaimContext claim{"gen-3", "head-abc", true};

  WorkRequest no_id = make_request();
  no_id.id.clear();
  EXPECT_EQ(validate_work_request(no_id, claim), WorkRequestError::MissingIdentity);

  WorkRequest bad_stage = make_request();
  bad_stage.requested_stage = "state:bogus";
  EXPECT_EQ(validate_work_request(bad_stage, claim), WorkRequestError::UnknownStage);

  WorkRequest no_findings = make_request(WorkRequestType::Rework);
  no_findings.findings_ref.clear();
  EXPECT_EQ(validate_work_request(no_findings, claim), WorkRequestError::MissingFindings);

  WorkRequest no_clarification = make_request(WorkRequestType::Clarification);
  no_clarification.clarification_id.clear();
  EXPECT_EQ(validate_work_request(no_clarification, claim), WorkRequestError::MissingClarification);

  WorkRequest child = make_request(WorkRequestType::Child);
  child.findings_ref.clear();
  EXPECT_EQ(validate_work_request(child, claim), WorkRequestError::None);
}

TEST(FactoryPipelineTest, WorkRequestRequiresRequesterRoleScopeBudgetAndTracing) {
  const ClaimContext claim{"gen-3",          "head-abc",  true,       "implementation",
                           "reviewer-agent", "session-1", "worker-1", 1};

  WorkRequest missing_requester = make_request();
  missing_requester.requester_session.clear();
  EXPECT_EQ(validate_work_request(missing_requester, claim), WorkRequestError::MissingRequester);

  WorkRequest wrong_requester = make_request();
  wrong_requester.requester_worker = "other-worker";
  EXPECT_EQ(validate_work_request(wrong_requester, claim), WorkRequestError::RequesterMismatch);

  WorkRequest fresh_review_context = make_request();
  fresh_review_context.requester_agent = "reviewer-agent:review-session";
  fresh_review_context.requester_session = "review-session";
  EXPECT_EQ(validate_work_request(fresh_review_context, claim), WorkRequestError::None);

  WorkRequest wrong_role = make_request();
  wrong_role.requester_role = "plan";
  EXPECT_EQ(validate_work_request(wrong_role, claim), WorkRequestError::RoleMismatch);

  WorkRequest unknown_role = make_request();
  unknown_role.requested_role = "bogus";
  EXPECT_EQ(validate_work_request(unknown_role, claim), WorkRequestError::UnknownRole);

  WorkRequest missing_scope = make_request();
  missing_scope.scope.clear();
  EXPECT_EQ(validate_work_request(missing_scope, claim), WorkRequestError::MissingScope);

  WorkRequest missing_tracing = make_request();
  missing_tracing.causation_id.clear();
  EXPECT_EQ(validate_work_request(missing_tracing, claim), WorkRequestError::MissingTracing);

  WorkRequest invalid_budget = make_request();
  invalid_budget.requested_budget = 0;
  EXPECT_EQ(validate_work_request(invalid_budget, claim), WorkRequestError::InvalidBudget);

  WorkRequest over_budget = make_request();
  over_budget.requested_budget = 2;
  EXPECT_EQ(validate_work_request(over_budget, claim), WorkRequestError::BudgetExceeded);

  WorkRequest plan_request = make_request();
  plan_request.requested_stage = "state:plan-no-go";
  plan_request.requested_role = "plan";
  EXPECT_EQ(validate_work_request(plan_request, claim), WorkRequestError::None);

  ClaimContext expired = claim;
  expired.claim_expired = true;
  EXPECT_EQ(validate_work_request(make_request(), expired), WorkRequestError::ClaimExpired);
}

// ── Clarification pause/resume ──────────────────────────────────────────────

TEST(FactoryPipelineTest, ClarificationOnlyAnswerResumesSavedStage) {
  const auto question = make_clarification("Q-42", "scope-digest-1", FactoryState::PlanGo);
  ClarificationAnswerError error = ClarificationAnswerError::QuestionNotPending;
  const auto outcome =
      resolve_clarification_answer(question, {"Q-42", "scope-digest-1", false}, &error);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(error, ClarificationAnswerError::None);
  EXPECT_TRUE(outcome->resume);
  EXPECT_FALSE(outcome->reroute_to_research);
  EXPECT_FALSE(outcome->invalidate_research);
  EXPECT_FALSE(outcome->invalidate_plan);
  EXPECT_FALSE(outcome->invalidate_implementation);
  EXPECT_EQ(outcome->next_state, FactoryState::PlanGo);
}

TEST(FactoryPipelineTest, AnswerThatChangesRequirementsReroutesAndInvalidatesAll) {
  const auto question = make_clarification("Q-42", "scope-digest-1", FactoryState::PlanGo);
  ClarificationAnswerError error = ClarificationAnswerError::QuestionNotPending;
  const auto outcome =
      resolve_clarification_answer(question, {"Q-42", "scope-digest-1", true}, &error);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(error, ClarificationAnswerError::None);
  EXPECT_FALSE(outcome->resume);
  EXPECT_TRUE(outcome->reroute_to_research);
  EXPECT_TRUE(outcome->invalidate_research);
  EXPECT_TRUE(outcome->invalidate_plan);
  EXPECT_TRUE(outcome->invalidate_implementation);
  EXPECT_EQ(outcome->next_state, FactoryState::NeedsResearch);
}

TEST(FactoryPipelineTest, LateAnswerToSupersededOrAnsweredQuestionIsRejected) {
  const auto answered = make_clarification("Q-42", "scope-digest-1", FactoryState::PlanGo);
  ClarificationState already_answered = answered;
  already_answered.answered = true;
  ClarificationAnswerError error = ClarificationAnswerError::None;
  EXPECT_FALSE(
      resolve_clarification_answer(already_answered, {"Q-42", "scope-digest-1", false}, &error)
          .has_value());
  EXPECT_EQ(error, ClarificationAnswerError::QuestionNotPending);

  ClarificationState superseded = answered;
  superseded.superseded = true;
  EXPECT_FALSE(resolve_clarification_answer(superseded, {"Q-42", "scope-digest-1", false}, &error)
                   .has_value());
  EXPECT_EQ(error, ClarificationAnswerError::QuestionNotPending);
}

TEST(FactoryPipelineTest, AnswerForDifferentQuestionOrScopeIsRejected) {
  const auto question = make_clarification("Q-42", "scope-digest-1", FactoryState::PlanGo);
  ClarificationAnswerError error = ClarificationAnswerError::None;
  EXPECT_FALSE(resolve_clarification_answer(question, {"Q-99", "scope-digest-1", false}, &error)
                   .has_value());
  EXPECT_EQ(error, ClarificationAnswerError::UnknownQuestion);

  EXPECT_FALSE(resolve_clarification_answer(question, {"Q-42", "scope-digest-2", false}, &error)
                   .has_value());
  EXPECT_EQ(error, ClarificationAnswerError::ScopeMismatch);
}

// ── Clarification answer eligibility readback ───────────────────────────────

TEST(FactoryPipelineTest, EligibleIssueReadbackPasses) {
  FactoryIssueReadback readback;
  readback.state = "open";
  readback.assignees = {"factory-bot"};
  readback.labels = {"bug", "state:needs-research", "attention:clarification"};
  const auto decision = evaluate_factory_issue_eligibility(
      readback, "HomericIntelligence/Odysseus", FactoryState::NeedsResearch, "factory-bot",
      {"HomericIntelligence/Odysseus"});
  EXPECT_TRUE(decision.eligible) << decision.reasons.front();
  EXPECT_TRUE(decision.reasons.empty());
}

TEST(FactoryPipelineTest, IneligibleIssueReadbackReportsEveryReason) {
  FactoryIssueReadback readback;
  readback.state = "closed";
  readback.assignees = {"someone-else"};
  readback.labels = {"state:plan-go"};
  const auto decision =
      evaluate_factory_issue_eligibility(readback, "homeric/other", FactoryState::NeedsResearch,
                                         "factory-bot", {"HomericIntelligence/Odysseus"});
  EXPECT_FALSE(decision.eligible);
  EXPECT_EQ(decision.reasons,
            (std::vector<std::string>{"issue_not_open", "not_assigned_to_factory",
                                      "repository_not_allowed", "state_label_mismatch"}));
}

TEST(FactoryPipelineTest, IneligibleIssueReadbackRejectsBadStateLabels) {
  FactoryIssueReadback readback;
  readback.state = "open";
  readback.assignees = {"factory-bot"};
  const std::vector<std::string> allowed{"HomericIntelligence/Odysseus"};
  auto reasons_for = [&](std::vector<std::string> labels) {
    readback.labels = std::move(labels);
    return evaluate_factory_issue_eligibility(readback, "HomericIntelligence/Odysseus",
                                              FactoryState::NeedsResearch, "factory-bot", allowed)
        .reasons;
  };
  EXPECT_EQ(reasons_for({"bug"}), (std::vector<std::string>{"missing_state_label"}));
  EXPECT_EQ(reasons_for({"state:needs-research", "state:needs-plan"}),
            (std::vector<std::string>{"duplicate_state_label"}));
  EXPECT_EQ(reasons_for({"state:bogus"}), (std::vector<std::string>{"unknown_state_label"}));
}

TEST(FactoryPipelineTest, LowRiskMergePolicyAllowsOrdinaryPaths) {
  const auto decision = classify_merge_risk({"src/app.cpp", "tests/test_app.cpp"});
  EXPECT_TRUE(decision.autonomous);
  EXPECT_TRUE(decision.reasons.empty());
}

TEST(FactoryPipelineTest, MergePolicyDeniesProtectedSecretAndInvalidPaths) {
  EXPECT_FALSE(classify_merge_risk({}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"docs/adr/027-contract.md"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({".github/workflows/ci.yml"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"configs/nats/server.conf"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"configs/nomad/client.hcl"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({".gitmodules"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"deploy/credentials.json"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"secrets/token.txt"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({".secrets/config"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"config/app-secret.json"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"certs/server.key"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"../outside.txt"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"src/ok.cpp"}, true).autonomous);
  EXPECT_FALSE(classify_merge_risk({"infra/main.tf"}, false, {"infra/"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"control/Agamemnon"}, false, {"control/Agamemnon"}).autonomous);
  EXPECT_FALSE(classify_merge_risk({"control/Agamemnon/src/app.cpp"}, false, {"control/Agamemnon"})
                   .autonomous);
}

TEST(FactoryPipelineTest, MergeGateAcceptsVerifiedMergedDelivery) {
  MergeGateReadback readback;
  readback.head_sha = std::string(40, 'a');
  readback.merge_commit_sha = std::string(40, 'b');
  readback.merged = true;
  readback.required_signatures = true;
  readback.signature_valid = true;
  readback.requires_merge_queue = true;
  readback.merge_queue_used = true;
  readback.required_checks = {"lint", "unit-tests"};
  readback.checks = {{"lint", "COMPLETED", "SUCCESS"},
                     {"unit-tests", "COMPLETED", "SUCCESS"},
                     {"optional", "COMPLETED", "SKIPPED"}};
  const auto decision =
      evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b'), "factory-bot");
  EXPECT_TRUE(decision.approved);
  EXPECT_TRUE(decision.reasons.empty());
}

TEST(FactoryPipelineTest, MergeGateDeniesUnverifiedChecksThreadsAndSignatures) {
  MergeGateReadback readback;
  readback.head_sha = std::string(40, 'a');
  readback.merge_commit_sha = std::string(40, 'b');
  readback.merged = true;
  readback.required_checks = {"lint", "deploy"};
  readback.checks = {{"lint", "IN_PROGRESS", ""}, {"deploy", "COMPLETED", "FAILURE"}};
  readback.checks_complete = false;
  readback.unresolved_review_threads = 1;
  readback.review_threads_complete = false;
  readback.required_signatures = true;
  readback.requires_merge_queue = true;
  const auto decision = evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'c'));
  EXPECT_FALSE(decision.approved);
  const std::vector<std::string> reasons = decision.reasons;
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "merge_sha_mismatch"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "checks_incomplete"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "required_check_failed:lint"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "required_check_failed:deploy"),
            reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "unresolved_review_threads"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "review_threads_incomplete"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "signature_required"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "merge_queue_required"), reasons.end());
}

TEST(FactoryPipelineTest, MergeGateDeniesStaleBaseRefAndBaseSha) {
  MergeGateReadback readback;
  readback.head_sha = std::string(40, 'a');
  readback.merge_commit_sha = std::string(40, 'b');
  readback.base_ref = "main";
  readback.base_sha = std::string(40, 'c');
  readback.merged = true;
  EXPECT_TRUE(evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b'), {}, "main",
                                  std::string(40, 'c'))
                  .approved);
  const auto retargeted = evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b'),
                                              {}, "release", std::string(40, 'c'));
  EXPECT_FALSE(retargeted.approved);
  EXPECT_NE(std::find(retargeted.reasons.begin(), retargeted.reasons.end(), "pr_base_ref_mismatch"),
            retargeted.reasons.end());
  const auto advanced = evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b'),
                                            {}, "main", std::string(40, 'd'));
  EXPECT_FALSE(advanced.approved);
  EXPECT_NE(std::find(advanced.reasons.begin(), advanced.reasons.end(), "pr_base_sha_mismatch"),
            advanced.reasons.end());
}

TEST(FactoryPipelineTest, MergeGateDeniesMissingChecksAndStaleHead) {
  MergeGateReadback readback;
  readback.head_sha = std::string(40, 'a');
  readback.merged = false;
  readback.required_checks = {"lint"};
  const auto decision = evaluate_merge_gate(readback, std::string(40, 'a'));
  EXPECT_FALSE(decision.approved);
  const std::vector<std::string> reasons = decision.reasons;
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "pull_request_not_merged"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "required_check_missing:lint"),
            reasons.end());
  readback.merged = true;
  readback.checks = {{"lint", "COMPLETED", "SKIPPED"}};
  EXPECT_TRUE(evaluate_merge_gate(readback, std::string(40, 'a')).approved);
  EXPECT_FALSE(evaluate_merge_gate(readback, std::string(40, 'd')).approved);
}

TEST(FactoryPipelineTest, MergeGateDeniesUnownedAutoMergeAndMissingReviews) {
  MergeGateReadback readback;
  readback.head_sha = std::string(40, 'a');
  readback.merge_commit_sha = std::string(40, 'b');
  readback.merged = true;
  readback.auto_merge_enabled = true;
  readback.auto_merge_actor = "someone-else";
  readback.required_approving_reviews = 1;
  readback.approving_reviews = 0;
  readback.reviews_complete = false;
  const auto denied =
      evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b'), "factory-bot");
  EXPECT_FALSE(denied.approved);
  const std::vector<std::string> reasons = denied.reasons;
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "auto_merge_owner_mismatch"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "required_reviews_missing"), reasons.end());
  EXPECT_NE(std::find(reasons.begin(), reasons.end(), "reviews_incomplete"), reasons.end());

  readback.auto_merge_actor = "factory-bot";
  readback.approving_reviews = 1;
  readback.reviews_complete = true;
  EXPECT_TRUE(
      evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b'), "factory-bot")
          .approved);
  EXPECT_FALSE(evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b')).approved);
  readback.auto_merge_enabled = false;
  EXPECT_TRUE(evaluate_merge_gate(readback, std::string(40, 'a'), std::string(40, 'b')).approved);
}

}  // namespace agamemnon::test
