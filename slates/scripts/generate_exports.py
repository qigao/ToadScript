#!/usr/bin/env python3
"""Generate platform symbol export files (ELF version script or Mach-O export list)
plus a revision C file so export-only changes trigger Ninja relinking."""

from __future__ import annotations

import argparse
import hashlib
import re
import sys
from pathlib import Path

SYMBOL_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


def write_if_different(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return
    path.write_text(text, encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate Toad public symbol export files")
    parser.add_argument("--symbols", required=True)
    parser.add_argument("--format", required=True, choices=["elf", "macho"])
    parser.add_argument("--output", required=True)
    parser.add_argument("--revision", required=True)
    ns = parser.parse_args()

    names = [
        line.strip()
        for line in Path(ns.symbols).read_text(encoding="utf-8").splitlines()
        if SYMBOL_RE.match(line.strip())
    ]
    if ns.format == "macho":
        contents = "".join(f"_{name}\n" for name in names)
    else:
        body = "".join(f"    {name};\n" for name in names)
        contents = "{\n  global:\n" + body + "  local:\n    *;\n};\n"

    out_path = Path(ns.output)
    write_if_different(out_path, contents)
    digest = hashlib.sha256(out_path.read_bytes()).hexdigest()
    write_if_different(Path(ns.revision), f"typedef char toad_exports_{digest}[1];\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
