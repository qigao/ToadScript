#!/usr/bin/env python3
"""Verify that the Toad CLI rejects invalid batch scripts with a diagnostic on stderr."""

from __future__ import annotations

import subprocess
import sys


def verify_cli_failure(cli: str, mode: str, invalid_script: str) -> None:
    if mode == "eval":
        cmd = [cli, "--eval", "var invalid = ;"]
    elif mode == "file":
        cmd = [cli, "--file", invalid_script]
    else:
        raise ValueError(f"unknown CLI verification mode: {mode}")

    proc = subprocess.run(
        cmd,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
    )
    if proc.returncode == 0:
        raise SystemExit(f"{mode} accepted an invalid script")
    if "Toad: " not in (proc.stderr or ""):
        raise SystemExit(
            f"{mode} did not report a diagnostic on stderr\n"
            f"stdout: {proc.stdout}\nstderr: {proc.stderr}"
        )


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write("usage: verify_cli_errors.py CLI INVALID_SCRIPT\n")
        return 2
    cli, invalid_script = sys.argv[1], sys.argv[2]
    verify_cli_failure(cli, "eval", invalid_script)
    verify_cli_failure(cli, "file", invalid_script)
    return 0


if __name__ == "__main__":
    sys.exit(main())
