#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agamemnon {

// Canonical GitHub state labels for the GitHub-triggered software factory
// (Odysseus ADR-027). Exactly one state label is authoritative on an issue.
enum class FactoryState : int {
  NeedsResearch,
  ResearchNoGo,
  ResearchGo,
  NeedsPlan,
  PlanNoGo,
  PlanGo,
  ImplementationNoGo,
  ImplementationGo,
  NeedsHuman,
  Skip,
};

// Worker pool that consumes admitted work for a state.
enum class FactoryRole : int {
  Research,
  Plan,
  Implementation,
  DriveGreen,
};

// Independent review verdicts bound to an immutable artifact.
enum class VerdictKind : int {
  ResearchGo,
  ResearchNoGo,
  PlanGo,
  PlanNoGo,
  ImplementationGo,
  ImplementationNoGo,
};

// What a verdict binds to. Research and plan verdicts bind to artifact
// digests; implementation verdicts bind to the exact PR head SHA.
enum class ArtifactKind : int {
  ResearchDigest,
  PlanDigest,
  PullRequestHead,
};

// Scope of a review finding. Determines the upstream rework route and which
// downstream approvals are invalidated.
enum class FindingScope : int {
  Implementation,
  Plan,
  Requirements,
};

enum class WorkRequestType : int {
  Rework,
  Split,
  Clarification,
  Escalation,
  Child,
};

// ── Label vocabulary ────────────────────────────────────────────────────────

std::string factory_state_label(FactoryState state);
std::optional<FactoryState> parse_factory_state(std::string_view label);

enum class LabelSetError : int {
  None,
  MissingState,
  DuplicateState,
  UnknownState,
};

struct FactoryLabels {
  FactoryState state = FactoryState::NeedsResearch;
  bool clarification = false;
};

// Parse an issue's label list. Requires exactly one known state:* label and
// rejects zero, duplicate, or unknown state labels. attention:clarification is
// orthogonal and never replaces the saved state.
std::optional<FactoryLabels> parse_factory_labels(const std::vector<std::string>& labels,
                                                  LabelSetError* error = nullptr);

// ── Admission routing ───────────────────────────────────────────────────────

struct WorkRoute {
  FactoryRole role = FactoryRole::Research;
  // State label after admission consumes the verdict label.
  FactoryState work_state = FactoryState::NeedsResearch;
  bool is_rework = false;
};

// Returns the role and work-request state admitted for a label, or nullopt
// when no work is admitted (Skip).
std::optional<WorkRoute> admission_for_state(FactoryState state);

// True while work is in flight without a new verdict label.
bool is_active_work_state(FactoryState state);

// ── Verdicts ────────────────────────────────────────────────────────────────

FactoryState label_for_verdict(VerdictKind kind);
ArtifactKind expected_artifact_kind(VerdictKind kind);

struct Verdict {
  VerdictKind kind = VerdictKind::ResearchGo;
  ArtifactKind artifact_kind = ArtifactKind::ResearchDigest;
  std::string artifact;
  std::string reviewer;
  std::string author;
};

enum class VerdictError : int {
  None,
  MissingBinding,
  WrongArtifactKind,
  StaleArtifact,
  SelfReview,
};

// Validate a verdict against the current artifact binding (digest or PR head
// SHA) and reviewer independence. A missing binding, mismatched artifact kind,
// changed artifact, or self-review is rejected.
std::optional<VerdictError> validate_verdict(const Verdict& verdict,
                                             std::string_view current_artifact);

// ── Finding routing and downstream invalidation ─────────────────────────────

struct DefectRoute {
  VerdictKind verdict = VerdictKind::ImplementationNoGo;
  FactoryState verdict_state = FactoryState::ImplementationNoGo;
  FactoryRole role = FactoryRole::Implementation;
};

// Map a finding scope to its verdict, state label, and rework pool. A worker
// cannot choose an arbitrary upstream transition: the scope determines it.
DefectRoute route_defect(FindingScope scope);

struct Approvals {
  bool research = false;
  bool plan = false;
  bool implementation = false;
};

// Invalidate every downstream approval affected by a finding scope.
// Implementation findings keep research and plan approvals.
// Plan findings keep research approval and invalidate plan and implementation.
// Requirement findings invalidate all three.
Approvals invalidate_downstream(FindingScope scope, Approvals current);

// ── Worker-submitted WorkRequest admission (pure validation) ────────────────

struct ClaimContext {
  std::string generation;
  std::string artifact;
  bool claim_active = true;
  std::string role;
  std::string agent_id;
  std::string session_id;
  std::string worker_id;
  int max_budget = 1;
  bool claim_expired = false;
  std::string lease_id;
};

struct WorkRequest {
  std::string id;
  std::string repository;
  int issue = 0;
  std::string parent_task;
  std::string attempt_generation;
  std::string requester_agent;
  std::string requester_role;
  std::string requester_session;
  std::string requester_worker;
  std::string lease_id;
  WorkRequestType type = WorkRequestType::Rework;
  std::string requested_stage;
  std::string requested_role;
  std::string scope;
  int requested_budget = 0;
  std::string artifact;
  std::string findings_ref;
  std::string clarification_id;
  std::string causation_id;
  std::string correlation_id;
};

enum class WorkRequestError : int {
  None,
  MissingIdentity,
  MissingRequester,
  ClaimInactive,
  ClaimExpired,
  StaleGeneration,
  ArtifactMismatch,
  UnknownStage,
  UnknownRole,
  RoleMismatch,
  RequesterMismatch,
  MissingFindings,
  MissingClarification,
  MissingScope,
  MissingTracing,
  InvalidBudget,
  BudgetExceeded,
  LeaseMismatch,
};

// Validate that a worker may submit this WorkRequest against the current
// claim. A stale lease or generation, inactive claim, or changed artifact is
// rejected.
std::optional<WorkRequestError> validate_work_request(const WorkRequest& request,
                                                      const ClaimContext& claim);

// ── Deterministic low-risk merge policy ─────────────────────────────────────

struct MergePolicyDecision {
  bool autonomous = true;
  std::vector<std::string> reasons;
};

// Classify changed paths under the deterministic autonomous-merge policy.
// Accepted ADRs, workflows, submodule pins, canonical NATS/Nomad configs,
// secret-bearing paths, invalid paths, and repository-defined protected paths
// deny autonomous merge. A model escalation may only add a denial.
MergePolicyDecision classify_merge_risk(const std::vector<std::string>& paths,
                                        bool model_escalated = false,
                                        const std::vector<std::string>& protected_paths = {});

// ── Current-head merge gate readback ────────────────────────────────────────

struct MergeGateCheck {
  std::string name;
  std::string status;
  std::string conclusion;
};

// GitHub facts read back immediately before accepting a merge receipt.
struct MergeGateReadback {
  std::string head_sha;
  std::string state;
  std::string merge_commit_sha;
  std::string base_ref;
  std::string base_sha;
  bool merged = false;
  bool required_signatures = false;
  bool signature_valid = false;
  bool review_threads_complete = true;
  int unresolved_review_threads = 0;
  bool requires_merge_queue = false;
  bool merge_queue_used = false;
  bool auto_merge_enabled = false;
  std::string auto_merge_actor;
  int required_approving_reviews = 0;
  int approving_reviews = 0;
  bool reviews_complete = true;
  std::vector<MergeGateCheck> checks;
  bool checks_complete = true;
  std::vector<std::string> required_checks;
  /// PR file paths read back from GitHub, including prior paths for renames.
  std::vector<std::string> changed_paths;
  /// Repository-defined protected prefixes derived from head .gitmodules paths.
  std::vector<std::string> protected_paths;
};

struct MergeGateDecision {
  bool approved = false;
  std::vector<std::string> reasons;
};

// Evaluate current-head required checks, review threads, approvals,
// signatures, merge queue use, auto-merge ownership, and optional bound PR base
// identity. The expected auto merge actor is empty when no factory actor is
// configured, which denies any auto-merge owned by an unknown actor. Direct
// merges without auto-merge pass. Empty expected base fields skip base
// comparison for tasks without a bound base.
MergeGateDecision evaluate_merge_gate(const MergeGateReadback& readback,
                                      const std::string& expected_head,
                                      const std::string& expected_merged_sha = {},
                                      const std::string& expected_auto_merge_actor = {},
                                      const std::string& expected_base_ref = {},
                                      const std::string& expected_base_sha = {});

// ── Clarification answer eligibility readback ───────────────────────────────

// GitHub issue facts read back before applying a clarification answer.
struct FactoryIssueReadback {
  std::string state;
  std::vector<std::string> assignees;
  std::vector<std::string> labels;
};

struct FactoryIntakeIssue {
  int issue = 0;
  std::string state;
  std::vector<std::string> labels;
  std::vector<std::string> assignees;
};

// Current head and base read back from an open pull request to detect external
// pushes, rebases, retargets, or base advances that invalidate a recorded
// implementation approval.
struct FactoryPullRequestHead {
  int number = 0;
  std::string head_sha;
  std::string state;
  std::string base_ref;
  std::string base_sha;
};

struct FactoryIssueEligibilityDecision {
  bool eligible = false;
  std::vector<std::string> reasons;
};

// Verify the issue remains eligible for execution: allowlisted repository,
// open, assigned to the configured factory identity, and carrying exactly one
// known state:* label matching the task's saved stage.
FactoryIssueEligibilityDecision evaluate_factory_issue_eligibility(
    const FactoryIssueReadback& readback, const std::string& repository,
    FactoryState expected_state, const std::string& factory_assignee,
    const std::vector<std::string>& allowed_repositories);

// ── Clarification pause/resume ──────────────────────────────────────────────

struct ClarificationState {
  std::string question_id;
  std::string question_scope_revision;
  FactoryState saved_state = FactoryState::NeedsResearch;
  bool answered = false;
  bool superseded = false;
};

struct ClarificationAnswer {
  std::string question_id;
  std::string question_scope_revision;
  bool changes_requirements = false;
};

enum class ClarificationAnswerError : int {
  None,
  UnknownQuestion,
  QuestionNotPending,
  ScopeMismatch,
};

struct ClarificationOutcome {
  bool resume = false;
  bool reroute_to_research = false;
  bool invalidate_research = false;
  bool invalidate_plan = false;
  bool invalidate_implementation = false;
  FactoryState next_state = FactoryState::NeedsResearch;
};

// Resolve an answer against a pending clarification. Only an answer bound to
// the same question ID and scope revision can resume work. An answered or
// superseded question rejects late answers. A requirements change reroutes to
// research and invalidates all approvals.
std::optional<ClarificationOutcome> resolve_clarification_answer(
    const ClarificationState& question, const ClarificationAnswer& answer,
    ClarificationAnswerError* error = nullptr);

}  // namespace agamemnon
