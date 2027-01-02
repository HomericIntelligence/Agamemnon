# GitHub-triggered software factory

The factory service gives Agamemnon durable task admission, stage transitions,
work requests, verdicts, clarifications, and merge receipts for the contract in
[Odysseus ADR-027][adr-027]. Agamemnon remains the orchestration authority;
GitHub holds the durable issue, labels, plans, reviews, pull requests, checks,
and merge receipts.

[adr-027]: https://github.com/HomericIntelligence/Odysseus/blob/main/docs/adr/027-github-triggered-factory-contract.md

## Configuration

The factory is enabled when Agamemnon has a GitHub client (`GITHUB_TOKEN` and
`GITHUB_REPO`). The following settings tune it:

| Variable | Default | Description |
| --- | --- | --- |
| `AGAMEMNON_FACTORY_ASSIGNEE` | empty | Factory identity an issue must be assigned to before intake; empty disables intake |
| `AGAMEMNON_FACTORY_REPOS` | empty | Comma-separated allowlist of canonical `owner/repository` values; empty rejects all intake |
| `AGAMEMNON_FACTORY_MERGE_IDENTITY` | empty | Auto-merge actor the merge gate expects; empty denies auto-merge ownership |
| `AGAMEMNON_FACTORY_REMEDIATION_BUDGET` | `3` | Content-remediation rounds per stage before routing to `state:needs-human` |
| `AGAMEMNON_FACTORY_RECONCILE_SEC` | `15` | Background intake/label/clarification/pull-request/admission/outbox reconciliation interval in seconds; `0` disables it |

Factory routes use the existing API authentication (`Authorization: Bearer` or
`X-API-Key`). Malformed or wrong-typed JSON fields are rejected with `400`
instead of reaching persistence or throwing; WorkRequest field type errors
return `400 invalid_request` and other endpoints return their field-specific
validation error (for example `400 invalid_artifact_kind`).

## Labels and routing

An intake issue must have exactly one canonical `state:*` label and be assigned
to the configured factory identity inside an allowlisted repository. The entry
label is `state:needs-research`; `state:needs-plan` bypasses research. The
canonical labels are:

| Label | Meaning |
| --- | --- |
| `state:needs-research` | Research pool work is needed |
| `state:research-no-go` | Research verdict rejected; returns toward research |
| `state:research-go` | Research approved; routes to planning |
| `state:needs-plan` | Planning pool work is needed |
| `state:plan-no-go` | Plan verdict rejected; returns toward planning |
| `state:plan-go` | Plan approved; admits implementation |
| `state:implementation-no-go` | Implementation verdict rejected; returns toward implementation |
| `state:implementation-go` | Implementation approved; admits drive-green |
| `state:needs-human` | Exhausted budget or escalation; no automatic dispatch |
| `state:skip` | Explicitly removed from factory flow |

`attention:clarification` is orthogonal to the state label. Duplicate state
labels, unknown `state:*` labels, or a missing state label reject webhook intake.

Intake polling scans open issues in allowlisted repositories and runs the same
idempotent eligibility and admission handler as webhooks, so lost, duplicate,
or out-of-order webhook events cannot strand eligible work. Scanning is bounded
to open issues, skips pull requests, ignores ineligible or malformed issues,
and reports `503 factory_intake_unavailable` on GitHub enumeration failure.

Pull request head and base changes are detected two ways. Signed
`pull_request` webhooks (`opened`, `reopened`, `synchronize`, `edited`, or
`closed`) trigger the same idempotent change handler, and
`/v1/factory/reconcile-pull-requests` polls the current head, base ref, and
base SHA for tasks bound to a `prNumber`. Tasks bind `prBaseRef` and `prBaseSha`
from artifact-time PR readback when the PR head is recorded, or on first
observation when that readback was unavailable; a retargeted base branch or
advanced base SHA invalidates the same implementation approval as a new head.
A new head updates the task's `headSha` and stage artifact; either a head or
base change releases any active claim and reopens admission for fresh
implementation review, and a task previously in `state:implementation-go`
returns to `state:plan-go` with transition reason `pr_head_changed` or
`pr_base_changed`. Repeated events are no-ops, completed tasks are ignored,
malformed or incomplete head/base readback fails closed, and readback failure
returns `503 factory_pull_request_unavailable`.

Work routes to roles as follows: research states to the research pool, plan
states to the plan pool, `state:plan-go` to implementation, and
`state:implementation-go` to drive-green. Rework routes by finding scope:
`implementation` to `state:implementation-no-go`, `plan` to
`state:plan-no-go`, and `requirements` to `state:research-no-go`. Upstream
rework invalidates affected downstream approvals.

## API routes

| Method and path | Purpose |
| --- | --- |
| `POST /v1/factory/tasks` | Create a durable task record |
| `GET /v1/factory/tasks` | List tasks with bounded `limit` and `offset` |
| `GET /v1/factory/tasks/{id}` | Read one projected task |
| `POST /v1/factory/tasks/{id}/admit` | Admit the next role, generation, and claim |
| `POST /v1/factory/tasks/{id}/claim` | Claim a generation for one worker/agent/session lease |
| `POST /v1/factory/tasks/{id}/heartbeat` | Renew a live lease |
| `POST /v1/factory/tasks/{id}/release` | Release a claim |
| `POST /v1/factory/tasks/{id}/pause` | Operator pause: release the claim and stop admission |
| `POST /v1/factory/tasks/{id}/resume` | Operator resume: reopen admission for the same stage |
| `POST /v1/factory/tasks/{id}/retry` | Reset the exhausted stage budget from needs-human |
| `POST /v1/factory/tasks/{id}/cancel` | Operator cancel: terminate the task in `state:skip` |
| `POST /v1/factory/tasks/{id}/artifacts` | Bind a research/plan digest or PR head to the task |
| `POST /v1/factory/tasks/{id}/work-requests` | Submit a WorkRequest for admission or rework |
| `POST /v1/factory/tasks/{id}/verdicts` | Record an independent review verdict |
| `POST /v1/factory/tasks/{id}/clarifications` | Pause dependent work on one scoped question |
| `POST /v1/factory/tasks/{id}/clarifications/{questionId}/answer` | Answer a pending question |
| `POST /v1/factory/tasks/{id}/merge-receipt` | Record verified merged delivery |
| `POST /v1/factory/reconcile-intake` | Poll open issues for missed or out-of-order intake events |
| `POST /v1/factory/reconcile-labels` | Retry label projection and readback |
| `POST /v1/factory/reconcile-clarifications` | Retry publishing pending clarification questions to their issue |
| `POST /v1/factory/reconcile-pull-requests` | Poll PR heads and invalidate approvals for changed heads |
| `POST /v1/factory/reconcile-admissions` | Admit label-confirmed pending tasks |
| `POST /v1/factory/reconcile-outbox` | Dispatch pending admission and child issue outbox entries |
| `POST /v1/factory/reconcile` | Run intake, labels, clarifications, pull-request, admissions, and outbox reconciliation in order |
| `POST /v1/github/webhook` | Accept signed GitHub issues, pull_request, and issue_comment events |

## Operator controls

`pause` and `resume` are idempotent and separate from clarification pauses.
Pausing rejects completed, canceled, and non-admissible tasks, releases the
active claim, supersedes pending admission outbox entries, records
`operatorPaused` with an optional `reason`, and rejects worker mutations with
`409 task_paused` until resumed. Resuming clears the operator pause, marks
admission pending for the same state, and lets label/admission reconciliation
admit a fresh generation. Resume does not bypass a pending clarification.

`retry` is accepted only in `state:needs-human` after a remediation budget
exhaustion. It resets the exhausted stage's used count, restores that stage's
verdict state, annotates the escalation with `retriedAt`, and reopens
admission; other tasks return `409 retry_not_eligible`.

`cancel` terminates any incomplete task in `state:skip`, releases the claim,
clears and records any pending clarification as `cancelled`, supersedes
pending admissions, and projects the `state:skip` label. Repeated cancel is
idempotent; completed tasks return `409 task_ineligible`.

## WorkRequest contract

A WorkRequest carries a stable idempotency `id`; `repository`, `issue`, and
`parentTask`; `attemptGeneration`; requester `requester`, `requesterRole`,
`requesterSession`, and `requesterWorker`; the active claim `leaseId`; `type`
(`rework`, `split`, `clarification`, `escalation`, or `child`); `requestedStage`
and `requestedRole`; any type-specific `findingsRef`, `clarificationId`, or
`scope`; `requestedBudget`; `artifact`; and `causationId`/`correlationId`.

Admission validates the active claim (`claim_inactive`, `claim_expired`, or
`claim_lease_mismatch`), that the requester role and worker match the claim,
that `requestedStage` routes to `requestedRole`, that rework scope routes to the
requested role, the current generation and artifact, the requested budget
against the configured remediation budget, and equivalent active requests. A
repeated request `id` returns the stored result; a conflicting equivalent
request returns `409 equivalent_request_active`. Successful requests persist the
request, transition, and outbox record before dispatch.

Every WorkRequest must name the task's own `repository`, `issue`, and
`parentTask`; mismatch returns `409 request_identity_mismatch`.

An `escalation` request requires a bounded non-empty `reason` and routes the
task to `state:needs-human`, releases the claim, cancels pending admission
dispatch, and records the requester, role, reason, artifact, and generation.

`split` and `child` requests require `requestedStage` `state:needs-plan` and
`requestedRole` `plan`, plus a bounded `children` array of one to twenty child
specs. Each child spec has a non-empty single-line `title` (at most 256
characters), optional `body` (at most 8000 characters), and optional validated
`baseBranch`. Marker comments are reserved for Agamemnon and are rejected in
child text. Each child issue is created in the parent task's allowlisted
repository, assigned to the configured factory assignee, and labeled
`state:needs-plan` with the `agamemnon-factory-child` provenance label. The
parent task state and claim remain unchanged so its current slice can finish
normally; child issues enter factory intake like any other issue. Creation is
durable and idempotent through a per-child marker in the issue body: GitHub
failures leave the outbox entry `pending` with `lastError`, retried by
`/v1/factory/reconcile-outbox` and on replay of the same request `id` without
duplicating issues. `split` records a `split_requested` transition and `child`
records `child_requested`. Malformed or missing children return
`400 missing_children` or `400 invalid_child_spec`; another child stage returns
`400 invalid_child_stage`; an unconfigured assignee returns
`503 factory_child_unavailable`; and a non-allowlisted repository returns
`409 repository_not_allowed`.

## Verdicts and merge receipts

Recording a `pr-head` artifact requires a positive `prNumber`; the task
persists that binding and rejects a different PR number with
`409 pr_number_mismatch`. A verdict binds to the current research digest, plan
digest, or exact PR head. An external push, rebase, or base change updates the
bound head and invalidates implementation approval so a stale head cannot be
approved or merged. `verdictId` is durable: an identical retry replays the
recorded outcome, a
changed payload with the same id returns `409 verdict_conflict`, and a second
verdict for the same stage/attempt/artifact returns `409 duplicate_verdict`.
Verdict records persist `verdictId`, `kind`, `stage`, `generation`, `attempt`,
`role`, `artifactKind`, `artifact`, reviewer, and author. Author and reviewer
identities must differ. When the current claim carries a worker lease, the
reviewer identity must be bound to that claim's `workerId` as
`<workerId>:<session>` and the author must match the identity recorded when the
current artifact was written; mismatches return `409 reviewer_identity_mismatch`
or `409 author_identity_mismatch`. Legacy claims without a lease retain the
string independence check. A no-go verdict consumes the stage remediation
budget; exhaustion routes to `state:needs-human` with reason
`remediation_budget_exhausted`.

A merge receipt requires valid `mergedSha` and `prHead` commit SHAs,
`generation`, `prNumber`, `changedPaths`, and the active drive-green claim for
the current generation and lease. The task must be in `state:implementation-go`
with implementation approval, the artifact and `headSha` must equal `prHead`,
and deterministic low-risk policy must allow the change; model escalation or
high-risk paths require `humanApproved`. The receipt `prNumber` must match any
PR already bound to the task; mismatch returns `409 pr_number_mismatch`.
Before recording, Agamemnon reads back
the current PR head, base ref, base SHA, required checks, review threads,
approvals, signatures, merge queue use, and auto-merge ownership; readback
failure or denial fails closed. When the task has bound `prBaseRef` or
`prBaseSha`, readback base mismatches deny the receipt with
`pr_base_ref_mismatch` or `pr_base_sha_mismatch`. It also reads back the PR's actual changed files (including prior paths
for renames) and the head `.gitmodules` submodule paths, combines them with the
caller-supplied `changedPaths`, and treats submodule paths as repository-protected
prefixes during low-risk classification. It also reads back the source issue and
requires it to be closed before
completion: an open issue returns `409 merge_issue_not_closed` and a readback
failure returns `503 merge_issue_unavailable`. The receipt persists the PR
number, canonicalized changed paths, model-escalation and human-approval
decisions, issue-closure evidence, and gate evidence. Replaying is idempotent
only when the merged SHA, PR head, generation, PR number, changed paths,
`modelEscalated`, and `humanApproved` all match; a different receipt returns
`409 merge_receipt_conflict`.

## Clarifications

Asking a clarification stores one pending question with a stable `questionId`,
`scopeRevision`, saved stage, and current artifact digest, pauses the task,
releases the claim, projects `attention:clarification`, and publishes the
question as a marker-tagged comment on the source GitHub issue. The question
must be non-empty, non-whitespace, at most 8000 bytes, without NUL, and must
not contain the reserved clarification marker prefix; invalid questions return
`400 invalid_question`. Optional `options` must be an array of at most 20
non-empty bounded strings (at most 1000 bytes) or non-empty bounded objects (at
most 2000 serialized bytes), without the reserved marker prefix in their text
or serialized values; invalid options return `400 invalid_options`. Publication
is tracked durably on the pending question: failures leave the question paused
with publication `pending` and
`lastError`, and `/v1/factory/reconcile-clarifications` retries idempotently by
reusing the existing marker comment instead of posting a duplicate. Replaying
the same pending question retries an unfinished publication without creating a
second question. A pending-question replay must match the stored
`scopeRevision`, question text, `options`, and, when supplied, `questionId`;
conflicting replays return `409 clarification_conflict`. A `questionId` from
an earlier question record cannot be reused and also returns
`409 clarification_conflict`. Before applying a pending answer, Agamemnon reads
the issue back from GitHub and requires the repository to be allowlisted, the
issue to be open, assigned to the configured factory identity, and carrying
exactly one known `state:*` label matching the saved stage. An ineligible issue
returns `409 clarification_issue_ineligible` with the failing reasons; a
readback failure returns `503 factory_issue_unavailable`. The task remains
paused in both cases. Authorization is enforced by the authenticated API
boundary, and answers must include a non-empty `responder` identity that is
validated and persisted with the answer record. `changesRequirements` must be a
boolean when present (`400 invalid_changes_requirements`). Answers may include
an optional bounded non-empty `answer` text (at most 8000 bytes, no NUL); an
empty/whitespace, oversized, NUL-containing, or non-string value returns
`400 invalid_answer`. The answer text and responder are persisted with the
answer record. Repeated matching answers to already-recorded questions are
idempotent, including while a newer question is pending; a replay with a
different responder, `changesRequirements`, scope, or answer text is rejected
with `409 question_not_pending`, as is an ineligible task. A
clarification-only answer resumes the saved stage. An answer with
`changesRequirements: true` reroutes to research, invalidates affected
approvals, marks earlier question records superseded, and retains the task as
paused when ineligible. Late answers to superseded questions return
`409 question_not_pending`.

Clarification answers may also arrive as signed GitHub `issue_comment` webhook
events. Only a newly created comment authored by a repository `OWNER`,
`MEMBER`, or `COLLABORATOR` is considered; comments authored by the configured
factory identity or carrying the factory question marker are ignored. The
published question comment includes the exact reply template. A reply is
recognized only when it contains the `### Factory clarification answer` heading
with `Question ID:` and `Scope revision:` metadata matching the pending
question, optional `Changes requirements:` (`true` or `false`, default
`false`), and non-empty answer text. The comment author login becomes the
validated `responder`, and the answer is applied through the same idempotent
answer admission, issue-eligibility readback, replay, and supersession checks
as the authenticated API route. Unrelated, malformed, unauthorized, or
ineligible answer comments are ignored without resuming paused work; webhook
delivery failures return `503` so GitHub retries.
