"""Validate durable admission, deliver private commands, and return worker facts."""

from __future__ import annotations

import hashlib
import json
import re
from concurrent.futures import ThreadPoolExecutor
from concurrent.futures import TimeoutError as FutureTimeout
from datetime import datetime
from typing import Protocol

from .common import (
    ASSIGNMENT,
    MAX_DEADLINE_SECONDS,
    BridgeError,
    Deadline,
    Json,
    decode,
    digest,
    encode,
    identifier,
    require,
)
from .journal import DeliveryJournal
from .spool import PrivateSpool
from .transport import GatewayProcess, UnixWorker


def _stream_message_id(subject: str, raw_id: str) -> str:
    return hashlib.sha256(subject.encode() + b"\0" + raw_id.encode()).hexdigest()


class Authority(Protocol):
    def get_command(self, command_id: str, timeout: float) -> Json: ...

    def get_record(self, kind: str, target_id: str, timeout: float) -> Json: ...

    def confirm_fact(self, fact: Json, timeout: float) -> Json: ...


_OPERATIONS = {"start", "input", "respond", "interrupt", "cancel", "resume", "drain"}
_STAGE_SCHEMA = "hi/fleet/stage/v1"
_STAGE_RESULT_SCHEMA = "hi/fleet/stage-result/v1"
_STAGE_RECEIPT_SCHEMA = "hi/fleet/stage-receipt/v1"
_STAGE_FIELDS = frozenset(
    {
        "schema",
        "commandId",
        "idempotencyKey",
        "generation",
        "repository",
        "issue",
        "stage",
        "planSha256",
        "baseRevision",
        "branch",
        "workspaceKey",
        "promptRef",
        "promptSha256",
        "budgets",
        "assignment",
    }
)
_STAGE_RESULT_FIELDS = frozenset(
    {
        "schema",
        "commandId",
        "generation",
        "outcome",
        "stage",
        "workspaceKey",
        "baseRevision",
        "headRevision",
        "branch",
        "pullRequest",
        "changedPaths",
        "tests",
        "reasonCode",
        "message",
        "resultRef",
        "sha256",
    }
)
_STAGE_OUTCOMES = {"completed", "failed", "blocked"}
_STAGE_NAMES = {"planning", "implementation", "pr_review"}
_STAGE_REQUEST_FIELDS = frozenset(
    {"operation", "intentDigest", "reservationPaths", "pullRequest", "testsCommand", "targetId"}
)
_STAGE_IDENTIFIER = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,127}\Z")
_STAGE_WORKSPACE = re.compile(r"[a-z0-9][a-z0-9-]{0,127}\Z")
_STAGE_REPOSITORY = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,99}/[A-Za-z0-9][A-Za-z0-9_.-]{0,99}\Z")
_STAGE_HEX = {
    32: re.compile(r"[0-9a-f]{32}\Z"),
    40: re.compile(r"[0-9a-f]{40}\Z"),
    64: re.compile(r"[0-9a-f]{64}\Z"),
}
_STAGE_PR_URL = re.compile(
    r"https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/pull/[1-9][0-9]{0,9}\Z"
)
_STAGE_MAX_FACT = 16 * 1024


def _stage_digest(value: Json) -> str:
    data = json.dumps(
        value, sort_keys=True, separators=(",", ":"), ensure_ascii=False, allow_nan=False
    ).encode()
    return hashlib.sha256(data).hexdigest()


def _stage_hex(value: object, length: int) -> bool:
    return isinstance(value, str) and _STAGE_HEX[length].fullmatch(value) is not None


def _stage_branch(value: object) -> bool:
    if (
        not isinstance(value, str)
        or not 1 <= len(value.encode()) <= 200
        or value == "HEAD"
        or value[0] in "/-."
        or value[-1] in "-./"
        or ".." in value
        or "@{" in value
        or "\\" in value
    ):
        return False
    if any(not (c.isascii() and (c.isalnum() or c in "_.-/")) for c in value):
        return False
    return all(
        part and not part.startswith(".") and not part.endswith(".lock")
        for part in value.split("/")
    )


def _stage_path(value: object) -> bool:
    if not isinstance(value, str) or not 1 <= len(value.encode()) <= 4096:
        return False
    return not (
        value.startswith("/")
        or "\\" in value
        or "\0" in value
        or any(part in {"", ".", ".."} for part in value.split("/"))
    )


def _stage_command(value: Json) -> Json:
    if not isinstance(value, dict):
        raise BridgeError("stage_invalid_field")
    for key in value:
        if key in {"prompt", "promptBody", "payload"}:
            raise BridgeError("stage_prompt_body_forbidden")
        if key not in _STAGE_FIELDS:
            raise BridgeError("stage_unknown_field")
    if set(value) != _STAGE_FIELDS:
        raise BridgeError("stage_missing_field")
    if value.get("schema") != _STAGE_SCHEMA:
        raise BridgeError("stage_invalid_field")
    if not (
        isinstance(value.get("commandId"), str)
        and _STAGE_IDENTIFIER.fullmatch(value["commandId"])
        and isinstance(value.get("idempotencyKey"), str)
        and _STAGE_IDENTIFIER.fullmatch(value["idempotencyKey"])
        and type(value.get("generation")) is int
        and 1 <= value["generation"] <= 2**63 - 1
        and isinstance(value.get("repository"), str)
        and _STAGE_REPOSITORY.fullmatch(value["repository"])
        and type(value.get("issue")) is int
        and 1 <= value["issue"] <= 2**63 - 1
        and value.get("stage") in _STAGE_NAMES
        and _stage_hex(value.get("baseRevision"), 40)
        and isinstance(value.get("workspaceKey"), str)
        and _STAGE_WORKSPACE.fullmatch(value["workspaceKey"])
        and _stage_hex(value.get("promptRef"), 32)
        and _stage_hex(value.get("promptSha256"), 64)
    ):
        raise BridgeError("stage_invalid_field")
    plan = value.get("planSha256")
    if plan is not None and not _stage_hex(plan, 64):
        raise BridgeError("stage_invalid_reference")
    branch = value.get("branch")
    if branch is not None and not _stage_branch(branch):
        raise BridgeError("stage_invalid_field")
    if value["stage"] == "implementation" and branch is None:
        raise BridgeError("stage_invalid_field")
    budgets = value.get("budgets")
    if (
        not isinstance(budgets, dict)
        or set(budgets) != {"deadlineSeconds", "testTimeoutSeconds", "maxTurns"}
        or any(type(budgets[key]) is not int for key in budgets)
        or not 1 <= budgets["deadlineSeconds"] <= 86400
        or not 1 <= budgets["testTimeoutSeconds"] <= 86400
        or not 1 <= budgets["maxTurns"] <= 1024
    ):
        raise BridgeError("stage_invalid_field")
    assignment = value.get("assignment")
    if (
        not isinstance(assignment, dict)
        or set(assignment) != {"workerId", "poolId", "host", "allocationId", "generation"}
        or not isinstance(assignment.get("workerId"), str)
        or _STAGE_IDENTIFIER.fullmatch(assignment["workerId"]) is None
        or not isinstance(assignment.get("poolId"), str)
        or _STAGE_IDENTIFIER.fullmatch(assignment["poolId"]) is None
        or not isinstance(assignment.get("host"), str)
        or not 1 <= len(assignment["host"].encode()) <= 1024
        or any(ord(c) < 0x20 or ord(c) == 0x7F for c in assignment["host"])
        or (
            assignment.get("allocationId") is not None
            and not (
                isinstance(assignment["allocationId"], str)
                and _STAGE_IDENTIFIER.fullmatch(assignment["allocationId"])
            )
        )
        or type(assignment.get("generation")) is not int
        or assignment["generation"] != value["generation"]
    ):
        raise BridgeError("stage_invalid_field")
    return value


def _stage_request(value: Json) -> Json:
    if not isinstance(value, dict):
        raise BridgeError("stage_request_invalid")
    for key in value:
        if key in {"prompt", "promptBody", "payload"}:
            raise BridgeError("stage_prompt_body_forbidden")
        if key not in _STAGE_REQUEST_FIELDS:
            raise BridgeError("stage_unknown_field")
    if value.get("operation", "run-stage") != "run-stage":
        raise BridgeError("stage_invalid_field")
    intent = value.get("intentDigest")
    if intent is not None and not _stage_hex(intent, 64):
        raise BridgeError("stage_invalid_reference")
    paths = value.get("reservationPaths", [])
    if not isinstance(paths, list) or len(paths) > 4096 or not all(_stage_path(p) for p in paths):
        raise BridgeError("stage_invalid_field")
    pull_request = value.get("pullRequest")
    if pull_request is not None:
        if (
            not isinstance(pull_request, dict)
            or set(pull_request) != {"number", "headRefName", "headRefOid"}
            or type(pull_request.get("number")) is not int
            or not 1 <= pull_request["number"] <= 10**9
            or not _stage_branch(pull_request.get("headRefName"))
            or not _stage_hex(pull_request.get("headRefOid"), 40)
        ):
            raise BridgeError("stage_invalid_field")
    tests = value.get("testsCommand")
    if tests is not None and (
        not isinstance(tests, str) or not tests or len(tests.encode()) > 8192 or "\0" in tests
    ):
        raise BridgeError("stage_invalid_field")
    target = value.get("targetId")
    if target is not None and (
        not isinstance(target, str) or _STAGE_IDENTIFIER.fullmatch(target) is None
    ):
        raise BridgeError("stage_invalid_field")
    return dict(value)


def _stage_result(command: Json, value: Json, status: str) -> Json:
    if not isinstance(value, dict):
        raise BridgeError("stage_invalid_field")
    for key in value:
        if key in {"prompt", "promptBody", "payload", "resultBody"}:
            raise BridgeError("stage_prompt_body_forbidden")
        if key not in _STAGE_RESULT_FIELDS:
            raise BridgeError("stage_unknown_field")
    if set(value) != _STAGE_RESULT_FIELDS:
        raise BridgeError("stage_missing_field")
    require(value.get("schema") == _STAGE_RESULT_SCHEMA, "stage_invalid_field")
    for key in ("commandId", "generation", "stage", "workspaceKey", "baseRevision"):
        require(value.get(key) == command.get(key), "stage_result_binding_mismatch")
    outcome = value.get("outcome")
    require(outcome in _STAGE_OUTCOMES and outcome == status, "stage_invalid_field")
    require(_stage_hex(value.get("sha256"), 64), "stage_invalid_reference")
    body = {key: item for key, item in value.items() if key != "sha256"}
    require(_stage_digest(body) == value["sha256"], "stage_result_digest_mismatch")
    head = value.get("headRevision")
    require(head is None or _stage_hex(head, 40), "stage_invalid_reference")
    require(
        value.get("branch") is None or _stage_branch(value.get("branch")), "stage_invalid_field"
    )
    pull_request = value.get("pullRequest")
    if pull_request is not None:
        require(
            isinstance(pull_request, dict)
            and set(pull_request) == {"number", "url"}
            and type(pull_request.get("number")) is int
            and 1 <= pull_request["number"] <= 10**9
            and isinstance(pull_request.get("url"), str)
            and _STAGE_PR_URL.fullmatch(pull_request["url"]) is not None
            and pull_request["url"].endswith(f"/pull/{pull_request['number']}"),
            "stage_invalid_field",
        )
    changed = value.get("changedPaths")
    require(
        isinstance(changed, list) and len(changed) <= 4096 and all(_stage_path(p) for p in changed),
        "stage_invalid_field",
    )
    tests = value.get("tests")
    if tests is not None:
        require(
            isinstance(tests, dict)
            and set(tests) == {"commandDigest", "exitCode", "durationSeconds", "summaryDigest"}
            and _stage_hex(tests.get("commandDigest"), 64)
            and type(tests.get("exitCode")) is int
            and 0 <= tests["exitCode"] <= 255
            and type(tests.get("durationSeconds")) is int
            and 0 <= tests["durationSeconds"] <= 86400
            and _stage_hex(tests.get("summaryDigest"), 64),
            "stage_invalid_reference",
        )
    reason = value.get("reasonCode")
    if reason is not None:
        require(
            isinstance(reason, str) and _STAGE_IDENTIFIER.fullmatch(reason) is not None,
            "stage_invalid_field",
        )
    message = value.get("message")
    if message is not None:
        require(
            isinstance(message, str)
            and len(message.encode()) <= 65536
            and all(c in "\n\t\r" or (ord(c) >= 0x20 and ord(c) != 0x7F) for c in message),
            "stage_invalid_field",
        )
    result_ref = value.get("resultRef")
    require(result_ref is None or _stage_hex(result_ref, 32), "stage_invalid_reference")
    if outcome == "completed" and command["stage"] == "implementation":
        require(
            head is not None
            and value.get("branch") is not None
            and value.get("branch") == command.get("branch")
            and pull_request is not None,
            "stage_invalid_field",
        )
    if outcome == "completed" and command["stage"] in {"planning", "pr_review"}:
        require(result_ref is not None, "stage_invalid_field")
    if outcome == "failed":
        require(reason is not None, "stage_invalid_field")
    return value


_RECEIPT_FIELDS = {
    "sessionId",
    "providerThreadId",
    "providerTurnId",
    "requestId",
    "draining",
    "stage",
    "waitingReason",
    "error",
}
_ERROR_CODES = {
    "idempotency_conflict",
    "outcome_unknown",
    "command_id_conflict",
    "provider_uncertain",
    "session_not_found",
    "session_exists",
    "session_not_ready",
    "session_not_resumable",
    "worker_draining",
    "worker_capacity",
    "workspace_owned",
    "workspace_outside_root",
    "workspace_not_found",
    "workspace_not_directory",
    "request_not_owned",
    "no_active_turn",
    "invalid_input",
    "invalid_response",
    "invalid_request_id",
    "thread_identity_unknown",
    "unsupported_approval_decision",
    "invalid_answers",
    "invalid_request",
    "worker_failure",
}
_ACTIVITIES = {
    "model_working",
    "tool_running",
    "waiting_approval",
    "waiting_input",
    "idle",
    "disconnected",
    "unknown",
}
_WAITING = {
    None,
    "background_cleanup_unconfirmed",
    "provider_stop_confirmation",
    "provider_uncertain",
    "provider_error",
    "provider_disconnected",
    "restart_requires_resume",
    "item/commandExecution/requestApproval",
    "item/fileChange/requestApproval",
    "item/tool/requestUserInput",
}


class AttachmentBridge:
    """Drive one admitted binding; the controller remains the only task authority."""

    def __init__(
        self,
        *,
        gateway: GatewayProcess,
        worker: UnixWorker,
        authority: Authority,
        spool: PrivateSpool,
        journal: DeliveryJournal,
        worker_id: str,
        generation: int,
        timeout: float = 60,
        heartbeat_interval: float = 5,
    ) -> None:
        self.worker_id = identifier(worker_id, route=True)
        require(type(generation) is int and generation > 0, "invalid_generation")
        require(0 < heartbeat_interval < timeout <= MAX_DEADLINE_SECONDS, "invalid_deadline")
        self.generation, self.timeout, self.heartbeat_interval = (
            generation,
            timeout,
            heartbeat_interval,
        )
        self.gateway, self.worker, self.authority = gateway, worker, authority
        self.spool, self.journal = spool, journal
        journal.bind(worker_id, generation)

    def _command(self, delivery: Json, command: Json | None = None) -> Json:
        if command is None:
            require(isinstance(delivery.get("payload"), str), "invalid_delivery")
            command = decode(delivery["payload"].encode(), 128 * 1024)
        fields = {
            "schema",
            "commandId",
            "idempotencyKey",
            "workerId",
            "generation",
            "targetKind",
            "targetId",
            "operation",
            "payload",
            "correlationId",
            *ASSIGNMENT,
        }
        require(set(command) <= fields and command.get("schema") == "hi/fleet/v1", "command_schema")
        for key in ("commandId", "workerId", "targetId"):
            identifier(command.get(key), route=True)
        identifier(command.get("idempotencyKey"))
        require(
            command["workerId"] == self.worker_id
            and type(command.get("generation")) is int
            and command["generation"] == self.generation,
            "command_owner_or_generation",
        )
        require(
            command.get("targetKind") in {"sessions", "workers"}
            and command.get("operation") in _OPERATIONS
            and isinstance(command.get("payload"), dict),
            "command_contract",
        )
        require(
            (command["targetKind"] == "workers") == (command["operation"] == "drain"),
            "unsupported_target_operation",
        )
        if command["targetKind"] == "workers":
            require(command["targetId"] == self.worker_id, "wrong_worker_target")
        else:
            require(
                command.get("sessionId", command["targetId"]) == command["targetId"],
                "session_identity_conflict",
            )
        return command

    def _authorize(self, command: Json, delivery: Json, deadline: Deadline, replay: bool) -> None:
        state = self.authority.get_command(command["commandId"], deadline.remaining())
        require(state.get("command") == command, "durable_intent_mismatch")
        record = state.get("record")
        if not isinstance(record, dict):
            raise BridgeError("durable_record_invalid")
        self._record_owner(record, command["targetKind"], command["targetId"])
        for key in ASSIGNMENT:
            if key in command:
                require(record.get(key) == command[key], "durable_assignment_mismatch")
        if command["targetKind"] == "sessions" and not replay:
            require(record.get("claimStatus") in {"reserved", "claimed"}, "durable_claim_inactive")
        elif command["targetKind"] == "workers" and not replay:
            require(record.get("status") == "draining", "durable_worker_not_draining")
        require(
            state.get("status") in {"pending", "accepted", "completed", "failed"},
            "durable_command_status",
        )
        if not replay:
            require(
                state["status"] == "pending" and record.get("commandId") == command["commandId"],
                "durable_command_requires_reconcile",
            )
        subject = "hi.fleet.control." + self.worker_id
        if command["operation"] == "start" and command.get("taskId"):
            # A task-bearing start must arrive on the canonical role-task subject.
            subject = "hi.myrmidon.{}.{}.task.{}".format(
                identifier(record.get("domain"), route=True),
                identifier(record.get("hmasRole"), route=True),
                identifier(command["taskId"], route=True),
            )
        require(delivery.get("subject") == subject, "delivery_subject_mismatch")

    def _record_owner(self, record: Json, kind: str, target_id: str) -> None:
        worker = record.get("id") if kind == "workers" else record.get("workerId")
        require(
            record.get("schema") == "hi/fleet/v1"
            and record.get("id") == target_id
            and record.get("kind") == kind
            and worker == self.worker_id
            and type(record.get("generation")) is int
            and record["generation"] == self.generation,
            "durable_owner_or_generation",
        )

    def _authorize_stage(
        self, command: Json, delivery: Json, deadline: Deadline, replay: bool
    ) -> Json:
        assignment = command["assignment"]
        require(
            assignment["workerId"] == self.worker_id and command["generation"] == self.generation,
            "command_owner_or_generation",
        )
        state = self.authority.get_command(command["commandId"], deadline.remaining())
        require(isinstance(state, dict), "durable_record_invalid")
        require(state.get("command") == command, "durable_intent_mismatch")
        record = state.get("record")
        if not isinstance(record, dict):
            raise BridgeError("durable_record_invalid")
        self._record_owner(record, "workers", self.worker_id)
        require(record.get("status") != "draining", "worker_draining")
        for key in ("poolId", "host", "allocationId"):
            require(record.get(key) == assignment[key], "durable_assignment_mismatch")
        status = state.get("status")
        require(
            status in {"pending", "accepted", "completed", "failed", "blocked"},
            "durable_command_status",
        )
        if not replay:
            require(status == "pending", "durable_command_requires_reconcile")
        raw_stage_request = state.get("stageRequest")
        if not isinstance(raw_stage_request, dict):
            raise BridgeError("stage_request_invalid")
        stage_request = _stage_request(raw_stage_request)
        recorded_intent = state.get("intentDigest")
        if recorded_intent is not None:
            require(_stage_hex(recorded_intent, 64), "durable_intent_mismatch")
            if stage_request.get("intentDigest") is not None:
                require(recorded_intent == stage_request["intentDigest"], "durable_intent_mismatch")
        require(
            delivery.get("subject") == "hi.fleet.control." + self.worker_id,
            "delivery_subject_mismatch",
        )
        return stage_request

    @staticmethod
    def _stage_worker_message(command: Json, stage_request: Json, prompt: str) -> Json:
        message: Json = {"operation": "run-stage", "command": command, "prompt": prompt}
        if stage_request.get("reservationPaths") is not None:
            message["reservationPaths"] = stage_request["reservationPaths"]
        if stage_request.get("pullRequest") is not None:
            message["pullRequest"] = stage_request["pullRequest"]
        for key in ("testsCommand", "targetId"):
            if stage_request.get(key) is not None:
                message[key] = stage_request[key]
        return message

    def _stage_receipt(self, command: Json, result: Json) -> Json:
        if not isinstance(result, dict):
            raise BridgeError("stage_invalid_field")
        outcome = result.get("outcome")
        if not isinstance(outcome, str) or outcome not in _STAGE_OUTCOMES:
            raise BridgeError("stage_invalid_field")
        validated = _stage_result(command, result, outcome)
        fact: Json = {
            "schema": "hi/fleet/v1",
            "eventId": f"stage-{command['commandId']}-result",
            "workerId": self.worker_id,
            "generation": self.generation,
            "kind": "stage-result",
            "targetKind": "workers",
            "targetId": self.worker_id,
            "commandId": command["commandId"],
            "status": outcome,
            "resultDigest": validated["sha256"],
            "resultRef": validated["resultRef"],
            "stageResult": validated,
        }
        require(len(encode(fact)) <= _STAGE_MAX_FACT, "stage_result_limit")
        return fact

    def _publish_stage(self, fact: Json, deadline: Deadline) -> None:
        compact: Json = {
            "schema": _STAGE_RECEIPT_SCHEMA,
            "commandId": fact["commandId"],
            "generation": fact["generation"],
            "status": fact["status"],
            "resultDigest": fact["resultDigest"],
        }
        if fact.get("resultRef") is not None:
            compact["resultRef"] = fact["resultRef"]
        subject = "hi.fleet.events." + self.worker_id
        response = self.gateway.request(
            "publish",
            deadline.remaining(),
            subject=subject,
            payload=encode(compact).decode(),
            messageId=_stream_message_id(subject, fact["eventId"]),
        )
        require(
            type(response.get("streamSequence")) is int and response["streamSequence"] > 0,
            "publish_confirmation_missing",
        )
        confirmed = self.authority.confirm_fact(fact, deadline.remaining())
        require(
            confirmed.get("acknowledged") is True
            and confirmed.get("eventId") == fact["eventId"]
            and isinstance(confirmed.get("record"), dict),
            "owner_confirmation_missing",
        )
        self._record_owner(confirmed["record"], fact["targetKind"], fact["targetId"])

    def _run_stage_once(
        self, delivery: Json, delivery_id: str, raw_command: Json, deadline: Deadline
    ) -> Json:
        command = _stage_command(raw_command)
        command_id, command_digest = command["commandId"], digest(command)
        previous = self.journal.commands.get(command_id)
        key_owner = self.journal.keys.get(command["idempotencyKey"])
        require(key_owner in (None, command_id), "idempotency_conflict")
        if previous:
            require(previous["digest"] == command_digest, "command_identity_conflict")
        stage_request = self._authorize_stage(
            command, delivery, deadline, replay=previous is not None
        )
        if previous and "receipt" not in previous:
            raise BridgeError("outcome_unknown_requires_reconcile")
        self.gateway.request("inProgress", deadline.remaining(), deliveryId=delivery_id)
        if previous:
            fact = previous["receipt"]["fact"]
        else:
            prompt = self.spool.stage_prompt(command)
            materialized = self._stage_worker_message(command, stage_request, prompt)
            self.journal.append(
                "intent",
                {
                    "commandId": command_id,
                    "key": command["idempotencyKey"],
                    "digest": command_digest,
                    "materializedDigest": digest(materialized),
                },
            )
            try:
                result = self._exchange(materialized, delivery_id, deadline)
                fact = self._stage_receipt(command, result)
                self.journal.append("receipt", {"commandId": command_id, "fact": fact})
            except BridgeError:
                self.journal.append("uncertain", {"commandId": command_id})
                raise
        self._publish_stage(fact, deadline)
        self.journal.append("published", {"commandId": command_id, "eventId": fact["eventId"]})
        response = self.gateway.request("ack", deadline.remaining(), deliveryId=delivery_id)
        require(response.get("confirmation") == "broker", "delivery_ack_unconfirmed")
        self.journal.append("acknowledged", {"commandId": command_id, "eventId": fact["eventId"]})
        return {"status": "delivered", "commandId": command_id, "eventId": fact["eventId"]}

    def _receipt(self, command: Json, result: Json) -> Json:
        for key in ("schema", "commandId", "workerId", "generation", "targetKind", "targetId"):
            require(result.get(key) == command[key], "worker_receipt_identity")
        require(type(result.get("generation")) is int, "worker_receipt_identity")
        event_id = identifier(result.get("eventId"))
        require(
            result.get("status") in {"accepted", "completed", "failed"}, "worker_receipt_status"
        )
        receipt = result.get("receipt")
        if not isinstance(receipt, dict):
            raise BridgeError("worker_receipt_invalid")
        safe: Json = {}
        for key, value in receipt.items():
            if key not in _RECEIPT_FIELDS:
                continue
            if key == "draining":
                require(type(value) is bool, "worker_receipt_invalid")
            elif key == "error":
                value = (
                    value if isinstance(value, str) and value in _ERROR_CODES else "worker_failure"
                )
            elif key == "waitingReason":
                value = (
                    value
                    if isinstance(value, (str, type(None))) and value in _WAITING
                    else "unknown"
                )
            elif value is not None:
                if key == "requestId" and type(value) is int:
                    value = str(value)
                identifier(value)
            safe[key] = value
        fact = {
            key: command[key]
            for key in ("schema", "commandId", "workerId", "generation", "targetKind", "targetId")
        }
        fact.update(eventId=event_id, status=result["status"], receipt=safe)
        require(len(encode(fact)) <= 16 * 1024, "worker_receipt_limit")
        return fact

    def _publish(self, fact: Json, deadline: Deadline) -> None:
        subject = "hi.fleet.events." + self.worker_id
        response = self.gateway.request(
            "publish",
            deadline.remaining(),
            subject=subject,
            payload=encode(fact).decode(),
            messageId=_stream_message_id(subject, fact["eventId"]),
        )
        require(
            type(response.get("streamSequence")) is int and response["streamSequence"] > 0,
            "publish_confirmation_missing",
        )
        # Core NATS subscribers cannot replay an absent controller. Until that receiver
        # has durable delivery, confirm through its supported idempotent fact handler.
        confirmed = self.authority.confirm_fact(fact, deadline.remaining())
        require(
            confirmed.get("acknowledged") is True
            and confirmed.get("eventId") == fact["eventId"]
            and isinstance(confirmed.get("record"), dict),
            "owner_confirmation_missing",
        )
        self._record_owner(confirmed["record"], fact["targetKind"], fact["targetId"])

    def _exchange(self, command: Json, delivery_id: str, deadline: Deadline) -> Json:
        # The worker owns its subprocess. This thread only waits on a bounded socket request.
        with ThreadPoolExecutor(max_workers=1) as executor:
            pending = executor.submit(self.worker.exchange, command, deadline.remaining())
            while True:
                try:
                    return pending.result(
                        timeout=min(self.heartbeat_interval, deadline.remaining())
                    )
                except FutureTimeout:
                    self.gateway.request("inProgress", deadline.remaining(), deliveryId=delivery_id)

    def run_once(self) -> Json:
        """Pull one existing Keystone delivery. Failure leaves it unacknowledged."""
        deadline = Deadline(self.timeout)
        delivery = self.gateway.request("pull", deadline.remaining())
        if delivery.get("empty") is True:
            return {"status": "empty"}
        delivery_id = identifier(delivery.get("deliveryId"))
        require(isinstance(delivery.get("payload"), str), "invalid_delivery")
        raw_payload = decode(delivery["payload"].encode(), 128 * 1024)
        if raw_payload.get("schema") == _STAGE_SCHEMA:
            return self._run_stage_once(delivery, delivery_id, raw_payload, deadline)
        command = self._command(delivery, command=raw_payload)
        command_id, command_digest = command["commandId"], digest(command)
        previous = self.journal.commands.get(command_id)
        key_owner = self.journal.keys.get(command["idempotencyKey"])
        require(key_owner in (None, command_id), "idempotency_conflict")
        if previous:
            require(previous["digest"] == command_digest, "command_identity_conflict")
        self._authorize(command, delivery, deadline, replay=previous is not None)
        if previous and "receipt" not in previous:
            raise BridgeError("outcome_unknown_requires_reconcile")
        self.gateway.request("inProgress", deadline.remaining(), deliveryId=delivery_id)
        if previous:
            fact = previous["receipt"]["fact"]
        else:
            materialized = self.spool.materialize(command)
            self.journal.append(
                "intent",
                {
                    "commandId": command_id,
                    "key": command["idempotencyKey"],
                    "digest": command_digest,
                    "materializedDigest": digest(materialized),
                },
            )
            try:
                result = self._exchange(materialized, delivery_id, deadline)
                fact = self._receipt(command, result)
                self.journal.append("receipt", {"commandId": command_id, "fact": fact})
            except BridgeError:
                self.journal.append("uncertain", {"commandId": command_id})
                raise
        self._publish(fact, deadline)
        self.journal.append("published", {"commandId": command_id, "eventId": fact["eventId"]})
        response = self.gateway.request("ack", deadline.remaining(), deliveryId=delivery_id)
        require(response.get("confirmation") == "broker", "delivery_ack_unconfirmed")
        self.journal.append("acknowledged", {"commandId": command_id, "eventId": fact["eventId"]})
        return {"status": "delivered", "commandId": command_id, "eventId": fact["eventId"]}

    def forward_events(self) -> int:
        """Publish a bounded worker event page; never derive issue completion from it."""
        deadline = Deadline(self.timeout)
        response = self.worker.exchange(
            {"operation": "events", "after": self.journal.cursor, "limit": 500},
            deadline.remaining(),
        )
        events = response.get("events")
        if not isinstance(events, list):
            raise BridgeError("worker_events_invalid")
        require(len(events) <= 500, "worker_events_invalid")
        count = 0
        for event in events:
            require(isinstance(event, dict), "worker_events_invalid")
            require(
                type(event.get("seq")) is int
                and event["seq"] == self.journal.cursor + 1
                and event.get("sourceSequence") == event["seq"],
                "worker_event_gap",
            )
            fact = self._activity(event, deadline)
            pending = self.journal.pending_events.get(event["seq"])
            if pending is None:
                self.journal.append(
                    "event", {"sequence": event["seq"], "fact": fact, "digest": digest(fact)}
                )
            else:
                require(pending["digest"] == digest(fact), "worker_event_identity_conflict")
                fact = pending["fact"]
            self._publish(fact, deadline)
            self.journal.append("cursor", {"sequence": event["seq"]})
            count += 1
        require(
            type(response.get("cursor")) is int and response["cursor"] == self.journal.cursor,
            "worker_event_cursor_mismatch",
        )
        return count

    def _activity(self, event: Json, deadline: Deadline) -> Json:
        require(
            event.get("schema") == "hi/fleet/v1"
            and event.get("workerId") == self.worker_id
            and type(event.get("generation")) is int
            and event["generation"] == self.generation
            and event.get("kind") == "activity"
            and event.get("targetKind") == "sessions",
            "worker_activity_identity",
        )
        target = identifier(event.get("targetId"), route=True)
        record = self.authority.get_record("sessions", target, deadline.remaining())
        self._record_owner(record, "sessions", target)
        body = event.get("event")
        if not isinstance(body, dict):
            raise BridgeError("worker_activity_invalid")
        require(
            isinstance(body.get("activity"), str) and body["activity"] in _ACTIVITIES,
            "worker_activity_invalid",
        )
        for field, expected in (
            ("workerId", self.worker_id),
            ("generation", self.generation),
            ("sessionId", target),
        ):
            require(field not in body or body[field] == expected, "worker_activity_identity")
        safe: Json = {"activity": body["activity"]}
        observed = body.get("observedAt")
        if not isinstance(observed, str):
            raise BridgeError("worker_activity_time")
        require(
            len(observed) <= 40 and "T" in observed,
            "worker_activity_time",
        )
        try:
            parsed = datetime.fromisoformat(observed.replace("Z", "+00:00"))
        except ValueError:
            raise BridgeError("worker_activity_time") from None
        require(parsed.tzinfo is not None, "worker_activity_time")
        safe["observedAt"] = observed
        for field in ("agentId", "taskId", "executionId", "sessionId", "stage"):
            if field in record and field in body:
                require(body[field] == record[field], "worker_activity_assignment")
                safe[field] = record[field]
        for field in ("providerThreadId", "providerTurnId", "requestId"):
            if body.get(field) is not None:
                safe[field] = identifier(str(body[field]))
        reason = body.get("waitingReason")
        safe["waitingReason"] = (
            reason if isinstance(reason, (str, type(None))) and reason in _WAITING else "unknown"
        )
        if body.get("outcome") in {"completed", "failed", "interrupted", "cancelled", "unknown"}:
            safe["outcome"] = body["outcome"]
        if body.get("backgroundCleanup") == "confirmed_empty":
            safe["backgroundCleanup"] = "confirmed_empty"
        if body.get("commandId") is not None:
            safe["commandId"] = identifier(body["commandId"], route=True)
        fact = {
            "schema": "hi/fleet/v1",
            "eventId": identifier(event.get("eventId")),
            "workerId": self.worker_id,
            "generation": self.generation,
            "kind": "activity",
            "sourceSequence": event["sourceSequence"],
            "seq": event["seq"],
            "targetKind": "sessions",
            "targetId": target,
            "event": safe,
        }
        require(len(encode(fact)) <= 16 * 1024, "worker_activity_limit")
        return fact
