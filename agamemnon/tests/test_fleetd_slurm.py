"""Bounded Slurm/Pyxis launch and SSH attachment contract tests (no cluster access)."""

from __future__ import annotations

import json
import shlex
import subprocess
from pathlib import Path
from typing import Any

import pytest

from agamemnon.fleetd import __main__ as fleetd_main
from agamemnon.fleetd import slurm
from agamemnon.fleetd.common import BridgeError

IMAGE = "ghcr.io/homericintelligence/fleet-worker@sha256:" + "a" * 64
STAGED_IMAGE = "/lustrefs/users/micah.villmow/containers/fleet-worker-amd64-92152c164.sqsh"
STAGED_SHA256 = "b" * 64


def spec_document(**changes: Any) -> dict[str, Any]:
    document: dict[str, Any] = {
        "schema": "hi/fleet/slurm-allocation/v1",
        "sshHost": "m1-1",
        "partition": "main",
        "jobName": "fleet-m1-agents-01",
        "workerId": "m1-agents-01",
        "poolId": "m1-agents",
        "generation": 1,
        "cpus": 72,
        "memoryMib": 288 * 1024,
        "wallMinutes": 480,
        "gatewayCpus": 1,
        "gatewayMemoryMib": 1024,
        "platform": "linux/amd64",
        "transport": "ssh-attach",
        "containerPlugin": "pyxis",
        "containerImage": IMAGE,
        "containerMounts": ["/shared/fleet:/fleet:ro", "/shared/work:/fleet/work:rw"],
        "containerWorkdir": "/fleet/workspaces/agent-1",
        "workerArgv": [
            "/opt/fleet/bin/hephaestus-fleet-worker",
            "serve",
            "--state-dir",
            "/fleet/state",
            "--worker-id",
            "m1-agents-01",
        ],
        "gatewayArgv": [
            "keystone-fleet-gateway",
            "--stream",
            "homeric-myrmidon",
            "--consumer",
            "admitted-agent-1",
            "--subject",
            "hi.fleet.control.m1-agents-01",
            "--publish-prefix",
            "hi.fleet.events.m1-agents-01",
            "--worker-id",
            "m1-agents-01",
            "--generation",
            "1",
        ],
        "environmentFile": "/fleet/private/worker.env",
        "logPath": "/shared/fleet/logs/m1-agents-01-%j.log",
        "account": "llm360",
        "qos": "cpuonly",
        "clearSlurmConf": True,
        "connectTimeout": 20,
    }
    document.update(changes)
    return document


def private_spec(tmp_path: Path, value: dict[str, Any] | None = None) -> Path:
    tmp_path.chmod(0o700)
    path = tmp_path / "slurm.json"
    path.write_text(json.dumps(value if value is not None else spec_document()))
    path.chmod(0o600)
    return path


def test_spec_projects_and_renders_bounded_sbatch_and_pyxis_launch() -> None:
    spec = slurm.SlurmAllocationSpec.from_document(spec_document())
    command = spec.sbatch_command()
    assert command[:13] == [
        "ssh",
        "-T",
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=20",
        "-o",
        "ServerAliveInterval=5",
        "-o",
        "ServerAliveCountMax=1",
        "-o",
        "StrictHostKeyChecking=yes",
        "m1-1",
    ]
    assert command[13] == "sbatch"
    assert "--parsable" in command
    assert "--no-requeue" in command
    assert "--export=NONE" in command
    assert "--gres=gpu:0" in command
    assert "--cpus-per-task=72" in command
    assert "--mem=294912M" in command
    assert "--time=480" in command
    assert "--account=llm360" in command
    assert "--qos=cpuonly" in command
    assert "--output=/shared/fleet/logs/m1-agents-01-%j.log" in command
    script = spec.worker_script()
    assert script.startswith("#!/bin/bash\nset -euo pipefail\numask 077\n")
    assert "source /fleet/private/worker.env" in script
    assert "\nunset SLURM_CONF\n" in script
    assert (
        "exec srun --nodes=1 --ntasks=1 --cpus-per-task=72 --mem=294912M --gres=gpu:0 "
        f"--container-image={IMAGE} "
        "--container-mounts=/shared/fleet:/fleet:ro,/shared/work:/fleet/work:rw "
        "--container-workdir=/fleet/workspaces/agent-1 "
        "unshare --pid --fork --mount-proc "
        "/opt/fleet/bin/hephaestus-fleet-worker serve --state-dir /fleet/state "
        "--worker-id m1-agents-01"
    ) in script
    assert "--overlap" not in script
    assert "secret" not in script.lower()


def test_worker_script_fails_closed_without_node_pyxis_and_uses_private_pid_namespace() -> None:
    script = slurm.SlurmAllocationSpec.from_document(spec_document()).worker_script()
    check = "srun --help 2>&1 | grep -Fq -- '--container-image'"
    assert check in script
    assert script.index("unset SLURM_CONF") < script.index(check) < script.index("exec srun ")
    assert "Pyxis container plugin unavailable on this node" in script
    assert "\nfi\n" in script
    assert "unshare --pid --fork --mount-proc" in script


def test_spec_accepts_bounded_node_list_and_rejects_invalid_entries() -> None:
    spec = slurm.SlurmAllocationSpec.from_document(
        spec_document(nodeList=["fs-mbz-cpu-001", "fs-mbz-cpu-003"])
    )
    assert "--nodelist=fs-mbz-cpu-001,fs-mbz-cpu-003" in spec.sbatch_command()
    for value in ("fs-mbz-cpu-001", ["bad node"], ["node1", "node1"], ["node1"] * 65, [1]):
        with pytest.raises(BridgeError, match="invalid_slurm_node"):
            slurm.SlurmAllocationSpec.from_document(spec_document(nodeList=value))


def test_spec_accepts_staged_local_image_with_file_sha256() -> None:
    spec = slurm.SlurmAllocationSpec.from_document(
        spec_document(containerImage=STAGED_IMAGE, containerImageSha256=STAGED_SHA256)
    )
    assert spec.container_image == STAGED_IMAGE
    assert spec.container_image_sha256 == STAGED_SHA256
    script = spec.worker_script()
    assert f"--container-image={STAGED_IMAGE}" in script
    assert "--overlap" not in script
    argv = slurm.SlurmLauncher(spec).gateway_argv("12345")
    assert f"--container-image={STAGED_IMAGE}" in argv
    assert "--overlap" not in argv


def test_spec_quotes_worker_arguments_without_shell_expansion() -> None:
    spec = slurm.SlurmAllocationSpec.from_document(
        spec_document(workerArgv=["worker", "--label", "a b; $(touch /tmp/nope)"])
    )
    script = spec.worker_script()
    assert "'a b; $(touch /tmp/nope)'" in script
    assert shlex.split(script.splitlines()[-1])[-3:] == [
        "worker",
        "--label",
        "a b; $(touch /tmp/nope)",
    ]


@pytest.mark.parametrize(
    "changes,code",
    [
        ({"schema": "other"}, "invalid_slurm_spec"),
        ({"unknown": 1}, "invalid_slurm_spec"),
        ({"sshHost": "bad host"}, "invalid_slurm_host"),
        ({"partition": "Main"}, "invalid_slurm_partition"),
        ({"containerImage": "ghcr.io/example/worker:latest"}, "invalid_slurm_image"),
        ({"containerImage": "ghcr.io/example/worker@sha256:short"}, "invalid_slurm_image"),
        ({"containerImage": STAGED_IMAGE}, "invalid_slurm_image"),
        (
            {"containerImage": STAGED_IMAGE, "containerImageSha256": "short"},
            "invalid_slurm_image",
        ),
        (
            {"containerImage": STAGED_IMAGE, "containerImageSha256": STAGED_SHA256.upper()},
            "invalid_slurm_image",
        ),
        (
            {"containerImage": "relative/worker.sqsh", "containerImageSha256": STAGED_SHA256},
            "invalid_slurm_image",
        ),
        ({"containerImageSha256": STAGED_SHA256}, "invalid_slurm_image"),
        ({"platform": "darwin/arm64"}, "invalid_slurm_platform"),
        ({"transport": "nats"}, "invalid_slurm_transport"),
        ({"containerPlugin": "none"}, "invalid_slurm_container_plugin"),
        ({"cpus": 0}, "invalid_slurm_spec"),
        ({"cpus": True}, "invalid_slurm_spec"),
        ({"memoryMib": -1}, "invalid_slurm_spec"),
        ({"wallMinutes": 10081}, "invalid_slurm_spec"),
        ({"gatewayCpus": 72}, "invalid_slurm_budget"),
        ({"gatewayMemoryMib": 288 * 1024}, "invalid_slurm_budget"),
        ({"connectTimeout": 0}, "invalid_slurm_spec"),
        ({"logPath": "relative/log"}, "invalid_slurm_path"),
        ({"environmentFile": "/fleet/a,b"}, "invalid_slurm_path"),
        ({"containerWorkdir": "/fleet/a,b"}, "invalid_slurm_path"),
        ({"containerMounts": ["relative:/fleet"]}, "invalid_slurm_mount"),
        ({"containerMounts": ["/a:/fleet", "/b:/fleet"]}, "invalid_slurm_mount"),
        ({"workerArgv": []}, "invalid_slurm_spec"),
        ({"workerArgv": ["worker\nsecond"]}, "invalid_slurm_argv"),
        ({"gatewayArgv": ["gateway", None]}, "invalid_slurm_argv"),
        ({"account": "bad account"}, "invalid_slurm_account"),
        ({"qos": "bad qos"}, "invalid_slurm_qos"),
        ({"qos": ""}, "invalid_slurm_spec"),
        ({"clearSlurmConf": "yes"}, "invalid_slurm_spec"),
    ],
)
def test_spec_rejects_unsafe_or_mutable_configuration(changes: dict[str, Any], code: str) -> None:
    with pytest.raises(BridgeError, match=code):
        slurm.SlurmAllocationSpec.from_document(spec_document(**changes))


def test_private_spec_file_rejects_public_symlink_and_duplicate_keys(tmp_path: Path) -> None:
    path = private_spec(tmp_path)
    assert slurm.load_spec(path).worker_id == "m1-agents-01"
    path.chmod(0o644)
    with pytest.raises(BridgeError, match="invalid_slurm_spec_file"):
        slurm.load_spec(path)
    path.chmod(0o600)
    link = tmp_path / "link.json"
    link.symlink_to(path)
    with pytest.raises(BridgeError, match="invalid_slurm_spec_file"):
        slurm.load_spec(link)
    duplicate = tmp_path / "duplicate.json"
    duplicate.write_text('{"schema":"x","schema":"y"}')
    duplicate.chmod(0o600)
    with pytest.raises(BridgeError, match="duplicate_json_key"):
        slurm.load_spec(duplicate)
    with pytest.raises(BridgeError, match="invalid_slurm_spec_path"):
        slurm.load_spec(Path("relative.json"))


class Recorder:
    def __init__(self, stdout: str = "", returncode: int = 0) -> None:
        self.calls: list[dict[str, Any]] = []
        self.stdout = stdout
        self.returncode = returncode

    def __call__(self, argv: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        self.calls.append({"argv": list(argv), **kwargs})
        return subprocess.CompletedProcess(
            argv, self.returncode, self.stdout, "" if self.returncode == 0 else "private stderr"
        )


def test_launcher_submits_script_on_stdin_and_parses_job_id(tmp_path: Path) -> None:
    spec = slurm.load_spec(private_spec(tmp_path))
    runner = Recorder("12345;m1-cluster\n")
    launcher = slurm.SlurmLauncher(spec, runner=runner, timeout=30)
    assert launcher.submit() == "12345"
    call = runner.calls[0]
    assert call["argv"] == spec.sbatch_command()
    assert call["input"] == spec.worker_script()
    assert call["timeout"] == 30
    assert call["capture_output"] is True
    assert call["text"] is True
    assert call["check"] is False
    assert "#!/bin/bash" not in " ".join(call["argv"])


@pytest.mark.parametrize(
    "output,code",
    [
        ("", "slurm_submit_invalid_response"),
        ("abc", "slurm_submit_invalid_response"),
        ("0", "slurm_submit_invalid_response"),
        ("12345;bad cluster", "slurm_submit_invalid_response"),
    ],
)
def test_launcher_rejects_invalid_submission_output(tmp_path: Path, output: str, code: str) -> None:
    spec = slurm.load_spec(private_spec(tmp_path))
    launcher = slurm.SlurmLauncher(spec, runner=Recorder(output))
    with pytest.raises(BridgeError, match=code):
        launcher.submit()


def test_launcher_failures_are_fixed_codes_and_never_echo_remote_stderr(tmp_path: Path) -> None:
    spec = slurm.load_spec(private_spec(tmp_path))
    with pytest.raises(BridgeError, match="slurm_submit_failed") as error:
        slurm.SlurmLauncher(spec, runner=Recorder("ignored", returncode=1)).submit()
    assert "private stderr" not in str(error.value)

    def broken(*_args: Any, **_kwargs: Any) -> Any:
        raise subprocess.TimeoutExpired("ssh", 1)

    with pytest.raises(BridgeError, match="slurm_submit_failed"):
        slurm.SlurmLauncher(spec, runner=broken).submit()


def test_launcher_inspects_bound_job_and_cancels_by_id_only(tmp_path: Path) -> None:
    spec = slurm.load_spec(private_spec(tmp_path))
    scontrol = (
        "JobId=12345 JobName=fleet-m1-agents-01 JobState=RUNNING NodeList=node001 "
        "NumNodes=1 NumCPUs=72 NumTasks=1 TRES=cpu=72,mem=294912M,node=1 "
        "Reason=None ExitCode=0:0 Command=/some/private/script"
    )
    runner = Recorder(scontrol)
    launcher = slurm.SlurmLauncher(spec, runner=runner)
    state = launcher.inspect("12345")
    assert state == {
        "JobId": "12345",
        "JobName": "fleet-m1-agents-01",
        "JobState": "RUNNING",
        "NodeList": "node001",
        "NumNodes": "1",
        "NumCPUs": "72",
        "NumTasks": "1",
        "TRES": "cpu=72,mem=294912M,node=1",
        "Reason": "None",
        "ExitCode": "0:0",
    }
    assert "Command" not in json.dumps(state)
    assert runner.calls[0]["argv"][-5:] == ["scontrol", "show", "job", "-o", "12345"]
    launcher.cancel("12345")
    assert runner.calls[1]["argv"][-2:] == ["scancel", "12345"]
    assert "node001" not in " ".join(runner.calls[1]["argv"])


def test_launcher_rejects_mismatched_or_malformed_scheduler_output(tmp_path: Path) -> None:
    spec = slurm.load_spec(private_spec(tmp_path))
    for output, code in (
        ("JobId=99999 JobState=RUNNING", "slurm_job_mismatch"),
        ("not a job", "slurm_job_mismatch"),
        ("JobId=12345", "slurm_inspect_invalid_response"),
    ):
        with pytest.raises(BridgeError, match=code):
            slurm.SlurmLauncher(spec, runner=Recorder(output)).inspect("12345")
    with pytest.raises(BridgeError, match="invalid_slurm_job_id"):
        slurm.SlurmLauncher(spec, runner=Recorder()).inspect("12345;rm")
    with pytest.raises(BridgeError, match="slurm_cancel_failed"):
        slurm.SlurmLauncher(spec, runner=Recorder(returncode=1)).cancel("12345")


def test_gateway_attachment_uses_resource_accounted_srun_without_overlap(tmp_path: Path) -> None:
    spec = slurm.load_spec(private_spec(tmp_path))
    argv = slurm.SlurmLauncher(spec).gateway_argv("12345")
    assert argv[:2] == ["ssh", "-T"]
    assert argv[argv.index("m1-1") + 1] == "srun"
    assert "--jobid=12345" in argv
    assert "--nodes=1" in argv
    assert "--ntasks=1" in argv
    assert "--cpus-per-task=1" in argv
    assert "--mem=1024M" in argv
    assert "--quiet" in argv
    assert f"--container-image={IMAGE}" in argv
    assert "--container-mounts=/shared/fleet:/fleet:ro,/shared/work:/fleet/work:rw" in argv
    assert "--container-workdir=/fleet/workspaces/agent-1" in argv
    assert "--overlap" not in argv
    assert argv[-len(spec.gateway_argv) :] == list(spec.gateway_argv)
    with pytest.raises(BridgeError, match="invalid_slurm_job_id"):
        slurm.SlurmLauncher(spec).gateway_argv("../job")


def test_cli_submit_and_gateway_argv_emit_only_bounded_json(tmp_path: Path, capsys: Any) -> None:
    path = private_spec(tmp_path)
    runner = Recorder("12345\n")
    original = slurm.subprocess.run
    slurm.subprocess.run = runner  # type: ignore[assignment]
    try:
        assert slurm.main(["--spec", str(path), "submit"]) == 0
        assert json.loads(capsys.readouterr().out) == {"jobId": "12345"}
        assert slurm.main(["--spec", str(path), "gateway-argv", "--job-id", "12345"]) == 0
        output = json.loads(capsys.readouterr().out)
        assert output["argv"][0:2] == ["ssh", "-T"]
        assert "--overlap" not in output["argv"]
        path.chmod(0o644)
        assert slurm.main(["--spec", str(path), "submit"]) == 1
        assert json.loads(capsys.readouterr().out) == {"error": "invalid_slurm_spec_file"}
    finally:
        slurm.subprocess.run = original  # type: ignore[assignment]


def test_fleetd_cli_resolves_slurm_attachment_without_local_gateway_argv(tmp_path: Path) -> None:
    path = private_spec(tmp_path)
    base = {
        "gateway": [],
        "slurm_spec": path,
        "slurm_job_id": "12345",
    }
    assert fleetd_main.resolve_gateway_argv(type("Args", (), base)()) == (
        slurm.SlurmLauncher(slurm.load_spec(path)).gateway_argv("12345")
    )
    for changes, code in (
        ({"gateway": ["--", "local-gateway"]}, "gateway_argv_conflict"),
        ({"slurm_job_id": None}, "slurm_job_required"),
        ({"slurm_spec": None, "gateway": ["--", "local-gateway"]}, "slurm_spec_required"),
    ):
        with pytest.raises(BridgeError, match=code):
            fleetd_main.resolve_gateway_argv(type("Args", (), {**base, **changes})())
    assert fleetd_main.resolve_gateway_argv(
        type(
            "Args",
            (),
            {"gateway": ["--", "local-gateway"], "slurm_spec": None, "slurm_job_id": None},
        )()
    ) == ["local-gateway"]
