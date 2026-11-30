#!/usr/bin/env python3
"""Run the plugin loader suite with each fixture placed in its intended directory."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path


def prepend_env(env: dict[str, str], key: str, value: str) -> None:
    sep = os.pathsep
    existing = env.get(key, "")
    env[key] = f"{value}{sep}{existing}" if existing else value


def main() -> int:
    if len(sys.argv) < 6:
        sys.stderr.write(
            "usage: PluginLoaderLayout.py LAYOUT PROGRAM LEGACY CWD_ONLY PACKAGE [PLUGINS...]\n"
        )
        return 2

    layout = Path(sys.argv[1]).resolve()
    program = Path(sys.argv[2]).resolve()
    legacy = Path(sys.argv[3]).resolve()
    cwd_only = Path(sys.argv[4]).resolve()
    package = Path(sys.argv[5]).resolve()
    plugins = [Path(p).resolve() for p in sys.argv[6:]]

    original_bin = program.parent
    original_build = original_bin.parent

    bin_dir = layout / "bin"
    plugins_dir = layout / "plugins"
    package_plugins_dir = layout / "package" / "bin" / "plugins"
    cwd_dir = layout / "cwd"
    for d in (bin_dir, plugins_dir, package_plugins_dir, cwd_dir):
        d.mkdir(parents=True, exist_ok=True)

    shutil.copy2(program, bin_dir / program.name)
    shutil.copy2(legacy, bin_dir / legacy.name)
    shutil.copy2(cwd_only, cwd_dir / cwd_only.name)
    shutil.copy2(package, package_plugins_dir / package.name)
    for plugin in plugins:
        shutil.copy2(plugin, plugins_dir / plugin.name)

    env = os.environ.copy()
    env["TOAD_ROOT"] = str(layout / "package")
    prepend_env(env, "PATH", str(original_bin))
    prepend_env(env, "LD_LIBRARY_PATH", str(original_build / "lib"))
    prepend_env(env, "DYLD_LIBRARY_PATH", str(original_build / "lib"))

    proc = subprocess.run(
        [str(bin_dir / program.name)],
        cwd=str(cwd_dir),
        env=env,
    )
    return proc.returncode


if __name__ == "__main__":
    sys.exit(main())
