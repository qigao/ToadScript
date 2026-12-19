#!/usr/bin/env python3
"""Check CLI batch diagnostics, validation before execution and the typed example."""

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


def verify_static_check(cli: str) -> None:
    source = 'print("side effect");function value(n:number){return n;}let s:string=value(42);'
    proc = subprocess.run([cli, "--eval", source], capture_output=True, text=True, encoding="utf-8")
    if proc.returncode == 0 or "Type error" not in proc.stderr or "side effect" in proc.stdout:
        raise SystemExit(f"expected type error before execution, got {proc!r}")


def verify_typed_example(cli: str, source: str) -> None:
    proc = subprocess.run([cli, "--file", source], capture_output=True, text=True, encoding="utf-8")
    if proc.returncode != 0 or proc.stdout.strip() != "42":
        raise SystemExit(f"expected the typed pipeline to print 42, got {proc!r}")


def main() -> int:
    if len(sys.argv) != 4:
        sys.stderr.write("usage: verify_cli_errors.py CLI INVALID_SCRIPT TYPED_EXAMPLE\n")
        return 2
    cli, invalid_script, typed_example = sys.argv[1:]
    verify_cli_failure(cli, "eval", invalid_script)
    verify_cli_failure(cli, "file", invalid_script)
    verify_static_check(cli)
    verify_typed_example(cli, typed_example)
    return 0


if __name__ == "__main__":
    sys.exit(main())
