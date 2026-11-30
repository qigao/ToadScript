#!/usr/bin/env python3
"""Compatibility entry point delegating to slates/scripts/sync_deps.py."""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "slates" / "scripts"))
import sync_deps


def main(argv=None):
    forwarded = list(sys.argv[1:] if argv is None else argv)
    return sync_deps.main(["sync", "--json", *forwarded])


if __name__ == "__main__":
    raise SystemExit(main())
