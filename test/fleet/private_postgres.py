"""Launch only an isolated private PostgreSQL instance, then run the compiled fleet database tests."""

import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def postgres_binaries():
    """Resolve the PostgreSQL server bin dir from the environment or pgserver."""
    override = os.environ.get("AGAMEMNON_TEST_POSTGRES_BIN")
    if override:
        return Path(override)
    try:
        import pgserver  # pip package that bundles PostgreSQL server binaries
    except ImportError as error:
        raise SystemExit(
            "fleet_pg requires PostgreSQL server binaries; set AGAMEMNON_TEST_POSTGRES_BIN "
            "to a bin directory containing initdb/postgres or install the pgserver package"
        ) from error
    return Path(pgserver.__file__).parent / "pginstall" / "bin"


with tempfile.TemporaryDirectory(prefix="agamemnon-pg-") as directory:
    root = Path(directory)
    bin_dir = postgres_binaries()
    # Unix sockets are limited to 107 characters; the socket dir stays short.
    sock_dir = root / "s"
    data_dir = root / "d"
    sock_dir.mkdir()
    with (root / "initdb.log").open("wb") as output:
        subprocess.run(
            [
                str(bin_dir / "initdb"),
                "-A",
                "trust",
                "-U",
                "agamemnon",
                "--no-locale",
                "-E",
                "UTF8",
                "-D",
                str(data_dir),
            ],
            stdout=output,
            stderr=subprocess.STDOUT,
            check=True,
        )
    with (root / "postgres.log").open("wb") as output:
        postgres = subprocess.Popen(
            [
                str(bin_dir / "postgres"),
                "-D",
                str(data_dir),
                "-k",
                str(sock_dir),
                "-c",
                "listen_addresses=",
                "-c",
                "fsync=off",
            ],
            stdout=output,
            stderr=subprocess.STDOUT,
        )
        try:
            ready = False
            for _ in range(100):
                probe = subprocess.run(
                    [
                        str(bin_dir / "pg_isready"),
                        "-h",
                        str(sock_dir),
                        "-U",
                        "agamemnon",
                        "-d",
                        "postgres",
                    ],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    check=False,
                )
                if probe.returncode == 0:
                    ready = True
                    break
                if postgres.poll() is not None:
                    raise RuntimeError("private PostgreSQL failed to start")
                time.sleep(0.05)
            if not ready:
                raise RuntimeError("private PostgreSQL never became ready")
            subprocess.run(
                [str(bin_dir / "createdb"), "-h", str(sock_dir), "-U", "agamemnon", "agamemnon"],
                check=True,
            )
            env = {
                "PATH": os.defpath,
                "LANG": "C",
                "LC_ALL": "C",
                "AGAMEMNON_TEST_DATABASE_URL": f"postgresql://agamemnon@/agamemnon?host={sock_dir}",
            }
            result = subprocess.run(sys.argv[1:], env=env, timeout=110, check=False)
            sys.exit(result.returncode)
        finally:
            postgres.terminate()
            try:
                postgres.wait(timeout=5)
            except subprocess.TimeoutExpired:
                postgres.kill()
                postgres.wait(timeout=5)
