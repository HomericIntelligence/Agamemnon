"""Bounded Slurm/Pyxis launch and SSH-attached gateway command construction."""

from __future__ import annotations

import argparse
import errno
import json
import os
import re
import shlex
import stat
import subprocess
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast

from .common import BridgeError, Json, decode, require

SCHEMA = "hi/fleet/slurm-allocation/v1"
IDENTITY = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,127}\Z")
IDENTIFIER = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,63}\Z")
PARTITION = re.compile(r"[a-z0-9][a-z0-9_.-]{0,63}\Z")
JOB_ID = re.compile(r"[1-9][0-9]{0,19}\Z")
IMAGE = re.compile(r"[^\s@]+@sha256:[0-9a-f]{64}\Z")
STAGED_IMAGE = re.compile(r"/[^\s,@\x00-\x1f\x7f]{1,1023}\Z")
IMAGE_SHA256 = re.compile(r"[0-9a-f]{64}\Z")
MOUNT = re.compile(r"(/[^\s,:]+):(/[^\s,:]+)(?::(?:ro|rw))?\Z")
ABSOLUTE_PATH = re.compile(r"/[^\s,\x00-\x1f\x7f]{0,1023}\Z")
SAFE_ARGUMENT = re.compile(r"[^\x00\r\n]{1,1024}\Z")
SCONTROL_FIELD = re.compile(
    r"(?:^|\s)(JobId|JobName|JobState|NodeList|NumNodes|NumCPUs|NumTasks|TRES|Reason|ExitCode)=([^\s]+)"
)
_RUNNER = Callable[..., subprocess.CompletedProcess[str]]


def _text(value: Any, limit: int = 1024) -> str:
    require(
        isinstance(value, str) and 0 < len(value) <= limit and "\x00" not in value,
        "invalid_slurm_spec",
    )
    return cast(str, value)


def _identifier(value: Any, code: str = "invalid_slurm_spec") -> str:
    require(isinstance(value, str) and IDENTIFIER.fullmatch(value) is not None, code)
    return cast(str, value)


def _absolute(value: Any, code: str = "invalid_slurm_path") -> str:
    require(isinstance(value, str) and ABSOLUTE_PATH.fullmatch(value) is not None, code)
    return cast(str, value)


def _argv(value: Any) -> tuple[str, ...]:
    require(isinstance(value, list) and 0 < len(value) <= 128, "invalid_slurm_spec")
    result: list[str] = []
    for item in value:
        if not isinstance(item, str) or SAFE_ARGUMENT.fullmatch(item) is None:
            raise BridgeError("invalid_slurm_argv")
        result.append(item)
    return tuple(result)


def _integer(value: Any, minimum: int, maximum: int) -> int:
    require(
        isinstance(value, int) and not isinstance(value, bool) and minimum <= value <= maximum,
        "invalid_slurm_spec",
    )
    return cast(int, value)


def _job_id(value: Any) -> str:
    require(isinstance(value, str) and JOB_ID.fullmatch(value) is not None, "invalid_slurm_job_id")
    return cast(str, value)


@dataclass(frozen=True)
class SlurmAllocationSpec:
    """Private operator descriptor for one SSH-attached Pyxis worker allocation."""

    ssh_host: str
    partition: str
    job_name: str
    worker_id: str
    pool_id: str
    generation: int
    cpus: int
    memory_mib: int
    wall_minutes: int
    container_image: str
    worker_argv: tuple[str, ...]
    gateway_argv: tuple[str, ...]
    log_path: str
    platform: str = "linux/amd64"
    transport: str = "ssh-attach"
    container_plugin: str = "pyxis"
    container_image_sha256: str | None = None
    container_mounts: tuple[str, ...] = ()
    container_workdir: str | None = None
    environment_file: str | None = None
    gateway_cpus: int = 1
    gateway_memory_mib: int = 1024
    account: str | None = None
    qos: str | None = None
    clear_slurm_conf: bool = False
    node_list: tuple[str, ...] = ()
    connect_timeout: int = 15

    @classmethod
    def from_document(cls, document: Json) -> SlurmAllocationSpec:
        """Validate one closed descriptor without accepting inline secrets."""
        allowed = {
            "schema",
            "sshHost",
            "partition",
            "jobName",
            "workerId",
            "poolId",
            "generation",
            "platform",
            "transport",
            "containerPlugin",
            "cpus",
            "memoryMib",
            "wallMinutes",
            "gatewayCpus",
            "gatewayMemoryMib",
            "containerImage",
            "containerImageSha256",
            "containerMounts",
            "containerWorkdir",
            "workerArgv",
            "gatewayArgv",
            "environmentFile",
            "logPath",
            "account",
            "qos",
            "clearSlurmConf",
            "nodeList",
            "connectTimeout",
        }
        require(set(document) <= allowed, "invalid_slurm_spec")
        require(document.get("schema") == SCHEMA, "invalid_slurm_spec")
        required = {
            "sshHost",
            "partition",
            "jobName",
            "workerId",
            "poolId",
            "generation",
            "cpus",
            "memoryMib",
            "wallMinutes",
            "containerImage",
            "workerArgv",
            "gatewayArgv",
            "logPath",
        }
        require(required <= set(document), "invalid_slurm_spec")
        ssh_host = _text(document["sshHost"], 128)
        require(IDENTITY.fullmatch(ssh_host) is not None, "invalid_slurm_host")
        partition = _text(document["partition"], 64)
        require(PARTITION.fullmatch(partition) is not None, "invalid_slurm_partition")
        job_name = _identifier(document["jobName"])
        worker_id = _identifier(document["workerId"])
        pool_id = _identifier(document["poolId"])
        generation = _integer(document["generation"], 1, 2**63 - 1)
        cpus = _integer(document["cpus"], 1, 1024)
        memory_mib = _integer(document["memoryMib"], 1, 1024 * 1024)
        wall_minutes = _integer(document["wallMinutes"], 1, 7 * 24 * 60)
        gateway_cpus = _integer(document.get("gatewayCpus", 1), 1, 1024)
        gateway_memory_mib = _integer(document.get("gatewayMemoryMib", 1024), 1, 1024 * 1024)
        require(gateway_cpus < cpus and gateway_memory_mib < memory_mib, "invalid_slurm_budget")
        image = _text(document["containerImage"], 256)
        container_image_sha256 = None
        if IMAGE.fullmatch(image) is not None:
            require("containerImageSha256" not in document, "invalid_slurm_image")
        elif STAGED_IMAGE.fullmatch(image) is not None:
            staged_sha256 = document.get("containerImageSha256")
            require(
                isinstance(staged_sha256, str)
                and IMAGE_SHA256.fullmatch(staged_sha256) is not None,
                "invalid_slurm_image",
            )
            container_image_sha256 = staged_sha256
        else:
            raise BridgeError("invalid_slurm_image")
        platform = document.get("platform", "linux/amd64")
        require(platform == "linux/amd64", "invalid_slurm_platform")
        require(document.get("transport", "ssh-attach") == "ssh-attach", "invalid_slurm_transport")
        require(
            document.get("containerPlugin", "pyxis") == "pyxis",
            "invalid_slurm_container_plugin",
        )
        worker_argv = _argv(document["workerArgv"])
        gateway_argv = _argv(document["gatewayArgv"])
        log_path = _absolute(document["logPath"])
        environment_file = (
            _absolute(document["environmentFile"]) if "environmentFile" in document else None
        )
        container_workdir = (
            _absolute(document["containerWorkdir"]) if "containerWorkdir" in document else None
        )
        mounts_raw = document.get("containerMounts", [])
        require(isinstance(mounts_raw, list) and len(mounts_raw) <= 64, "invalid_slurm_spec")
        mounts: list[str] = []
        destinations: set[str] = set()
        for mount in mounts_raw:
            require(
                isinstance(mount, str) and MOUNT.fullmatch(mount) is not None, "invalid_slurm_mount"
            )
            destination = mount.split(":")[1]
            require(destination not in destinations, "invalid_slurm_mount")
            destinations.add(destination)
            mounts.append(mount)
        account = None
        if "account" in document:
            account = _text(document["account"], 64)
            require(IDENTIFIER.fullmatch(account) is not None, "invalid_slurm_account")
        qos = None
        if "qos" in document:
            qos = _text(document["qos"], 64)
            require(IDENTIFIER.fullmatch(qos) is not None, "invalid_slurm_qos")
        clear_slurm_conf = document.get("clearSlurmConf", False)
        require(type(clear_slurm_conf) is bool, "invalid_slurm_spec")
        node_list_raw = document.get("nodeList", [])
        require(isinstance(node_list_raw, list) and len(node_list_raw) <= 64, "invalid_slurm_node")
        node_list: list[str] = []
        for node in node_list_raw:
            require(
                isinstance(node, str) and IDENTIFIER.fullmatch(node) is not None,
                "invalid_slurm_node",
            )
            require(node not in node_list, "invalid_slurm_node")
            node_list.append(node)
        connect_timeout = _integer(document.get("connectTimeout", 15), 1, 120)
        return cls(
            ssh_host=ssh_host,
            partition=partition,
            job_name=job_name,
            worker_id=worker_id,
            pool_id=pool_id,
            generation=generation,
            cpus=cpus,
            memory_mib=memory_mib,
            wall_minutes=wall_minutes,
            container_image=image,
            container_image_sha256=container_image_sha256,
            worker_argv=worker_argv,
            gateway_argv=gateway_argv,
            log_path=log_path,
            platform=platform,
            container_mounts=tuple(mounts),
            container_workdir=container_workdir,
            environment_file=environment_file,
            gateway_cpus=gateway_cpus,
            gateway_memory_mib=gateway_memory_mib,
            account=account,
            qos=qos,
            clear_slurm_conf=clear_slurm_conf,
            node_list=tuple(node_list),
            connect_timeout=connect_timeout,
        )

    def ssh_prefix(self) -> list[str]:
        """Return strict BatchMode SSH options; host aliases come from operator config."""
        return [
            "ssh",
            "-T",
            "-o",
            "BatchMode=yes",
            "-o",
            f"ConnectTimeout={self.connect_timeout}",
            "-o",
            "ServerAliveInterval=5",
            "-o",
            "ServerAliveCountMax=1",
            "-o",
            "StrictHostKeyChecking=yes",
            self.ssh_host,
        ]

    def sbatch_command(self) -> list[str]:
        """Build the remote sbatch invocation; the script is supplied on stdin."""
        command = [
            *self.ssh_prefix(),
            "sbatch",
            "--parsable",
            "--no-requeue",
            "--export=NONE",
            f"--job-name={self.job_name}",
            f"--partition={self.partition}",
            "--nodes=1",
            "--ntasks=1",
            f"--cpus-per-task={self.cpus}",
            f"--mem={self.memory_mib}M",
            "--gres=gpu:0",
            f"--time={self.wall_minutes}",
            f"--output={self.log_path}",
        ]
        if self.account is not None:
            command.append(f"--account={self.account}")
        if self.qos is not None:
            command.append(f"--qos={self.qos}")
        if self.node_list:
            command.append(f"--nodelist={','.join(self.node_list)}")
        return command

    def worker_script(self) -> str:
        """Render the allocation body that runs the worker inside one Pyxis container."""
        lines = [
            "#!/bin/bash",
            "set -euo pipefail",
            "umask 077",
        ]
        if self.environment_file is not None:
            lines.extend(
                [
                    "set -a",
                    f"source {shlex.quote(self.environment_file)}",
                    "set +a",
                ]
            )
        if self.clear_slurm_conf:
            lines.append("unset SLURM_CONF")
        lines.extend(
            [
                "if ! srun --help 2>&1 | grep -Fq -- '--container-image'; then",
                "  echo 'Pyxis container plugin unavailable on this node' >&2",
                "  exit 1",
                "fi",
            ]
        )
        srun = [
            "srun",
            "--nodes=1",
            "--ntasks=1",
            f"--cpus-per-task={self.cpus}",
            f"--mem={self.memory_mib}M",
            "--gres=gpu:0",
            f"--container-image={self.container_image}",
        ]
        if self.container_mounts:
            srun.append(f"--container-mounts={','.join(self.container_mounts)}")
        if self.container_workdir is not None:
            srun.append(f"--container-workdir={self.container_workdir}")
        command = [*srun, "unshare", "--pid", "--fork", "--mount-proc", *self.worker_argv]
        lines.append(f"exec {shlex.join(command)}")
        return "\n".join(lines) + "\n"

    def gateway_argv_for(self, job_id: str) -> list[str]:
        """Return the framed stdio attachment argv for the gateway step in job_id."""
        job_id = _job_id(job_id)
        command = [
            *self.ssh_prefix(),
            "srun",
            f"--jobid={job_id}",
            "--nodes=1",
            "--ntasks=1",
            f"--cpus-per-task={self.gateway_cpus}",
            f"--mem={self.gateway_memory_mib}M",
            "--gres=gpu:0",
            "--quiet",
            f"--container-image={self.container_image}",
        ]
        if self.container_mounts:
            command.append(f"--container-mounts={','.join(self.container_mounts)}")
        if self.container_workdir is not None:
            command.append(f"--container-workdir={self.container_workdir}")
        command.extend(self.gateway_argv)
        return command

    def inspect_command(self, job_id: str) -> list[str]:
        job_id = _job_id(job_id)
        return [*self.ssh_prefix(), "scontrol", "show", "job", "-o", job_id]

    def cancel_command(self, job_id: str) -> list[str]:
        job_id = _job_id(job_id)
        return [*self.ssh_prefix(), "scancel", job_id]


def load_spec(path: Path) -> SlurmAllocationSpec:
    """Read one owner-only private JSON descriptor without following symlinks."""
    require(path.is_absolute(), "invalid_slurm_spec_path")
    try:
        descriptor = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(descriptor, "rb") as stream:
            info = os.fstat(stream.fileno())
            if (
                not stat.S_ISREG(info.st_mode)
                or info.st_uid != os.getuid()
                or info.st_mode & 0o077
                or info.st_size > 64 * 1024
            ):
                raise BridgeError("invalid_slurm_spec_file")
            raw = stream.read(64 * 1024 + 1)
    except OSError as error:
        if error.errno == errno.ELOOP:
            raise BridgeError("invalid_slurm_spec_file") from None
        raise BridgeError("slurm_spec_unavailable") from None
    if len(raw) > 64 * 1024:
        raise BridgeError("invalid_slurm_spec_file")
    return SlurmAllocationSpec.from_document(decode(raw, 64 * 1024))


def parse_submission(output: str) -> str:
    """Accept only the numeric or cluster-qualified job ID printed by sbatch --parsable."""
    candidate = output.strip()
    require(0 < len(candidate) <= 256, "slurm_submit_invalid_response")
    job_id, separator, cluster = candidate.partition(";")
    require(JOB_ID.fullmatch(job_id) is not None, "slurm_submit_invalid_response")
    if separator:
        require(
            bool(cluster)
            and cluster.isascii()
            and all(character.isalnum() or character in "._-" for character in cluster),
            "slurm_submit_invalid_response",
        )
    return job_id


def parse_job(output: str, job_id: str) -> Json:
    """Extract bounded scheduling fields from one scontrol -o line."""
    fields: dict[str, str] = {}
    for match in SCONTROL_FIELD.finditer(output):
        if match.group(1) not in fields:
            fields[match.group(1)] = match.group(2)
    require(fields.get("JobId") == job_id, "slurm_job_mismatch")
    require(
        isinstance(fields.get("JobState"), str) and bool(fields.get("JobState")),
        "slurm_inspect_invalid_response",
    )
    return {
        key: fields[key]
        for key in (
            "JobId",
            "JobName",
            "JobState",
            "NodeList",
            "NumNodes",
            "NumCPUs",
            "NumTasks",
            "TRES",
            "Reason",
            "ExitCode",
        )
        if key in fields
    }


class SlurmLauncher:
    """Submit, inspect, cancel, and attach one bounded Slurm/Pyxis worker job."""

    def __init__(
        self,
        spec: SlurmAllocationSpec,
        *,
        runner: _RUNNER | None = None,
        timeout: float = 60,
    ) -> None:
        require(0 < timeout <= 300, "invalid_slurm_deadline")
        self.spec = spec
        self.timeout = timeout
        self._runner = runner if runner is not None else subprocess.run

    def _run(
        self,
        argv: Sequence[str],
        *,
        code: str,
        script: str | None = None,
        timeout: float | None = None,
    ) -> subprocess.CompletedProcess[str]:
        try:
            result = self._runner(
                list(argv),
                input=script,
                capture_output=True,
                text=True,
                timeout=timeout if timeout is not None else self.timeout,
                check=False,
            )
        except (OSError, subprocess.SubprocessError):
            raise BridgeError(code) from None
        if result.returncode != 0:
            raise BridgeError(code)
        return result

    def submit(self) -> str:
        """Submit the worker allocation and return only the parsed numeric job ID."""
        result = self._run(
            self.spec.sbatch_command(),
            code="slurm_submit_failed",
            script=self.spec.worker_script(),
        )
        return parse_submission(result.stdout)

    def inspect(self, job_id: str) -> Json:
        """Read the scheduler's current bounded job state."""
        result = self._run(
            self.spec.inspect_command(job_id),
            code="slurm_inspect_failed",
        )
        return parse_job(result.stdout, _job_id(job_id))

    def cancel(self, job_id: str) -> None:
        """Request cancellation; callers must inspect to confirm termination."""
        self._run(self.spec.cancel_command(job_id), code="slurm_cancel_failed")

    def gateway_argv(self, job_id: str) -> list[str]:
        """Return the resource-accounted SSH+srun gateway stdio attachment command."""
        return self.spec.gateway_argv_for(job_id)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spec", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=60)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("submit", help="submit the worker allocation")
    for name in ("inspect", "cancel", "gateway-argv"):
        child = sub.add_parser(name)
        child.add_argument("--job-id", required=True)
    args = parser.parse_args(argv)
    try:
        spec = load_spec(args.spec)
        launcher = SlurmLauncher(spec, timeout=args.timeout)
        if args.command == "submit":
            payload: Json = {"jobId": launcher.submit()}
        elif args.command == "inspect":
            payload = launcher.inspect(args.job_id)
        elif args.command == "cancel":
            launcher.cancel(args.job_id)
            payload = {"jobId": args.job_id, "cancelRequested": True}
        else:
            payload = {"argv": launcher.gateway_argv(args.job_id)}
        print(json.dumps(payload, sort_keys=True))
        return 0
    except BridgeError as error:
        print(json.dumps({"error": error.code}))
        return 1
    except Exception:
        print(json.dumps({"error": "slurm_failed"}))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
