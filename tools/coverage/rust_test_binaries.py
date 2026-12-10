#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Print cargo test executable paths from a Cargo JSON build log."""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import cast


def main(arguments: list[str]) -> int:
    """Write one executable path per compiler artifact."""
    seen: set[str] = set()
    for line in Path(arguments[0]).read_text(encoding="utf-8").splitlines():
        record = cast("dict[str, object]", json.loads(line))
        if record.get("reason") != "compiler-artifact":
            continue
        executable = record.get("executable")
        target = record.get("target")
        kinds = target.get("kind", []) if isinstance(target, dict) else []
        if (
            not isinstance(executable, str)
            or not executable
            or executable in seen
            or "custom-build" in kinds
        ):
            continue
        seen.add(executable)
        sys.stdout.write(f"{executable}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
