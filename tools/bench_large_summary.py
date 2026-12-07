#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Append one ``large_object_bench`` JSON result to the TSV summary.

The shell runner owns the build and execution; this helper owns the JSON read
and the summary row.  Keeping it in a tracked module gives the file handling the
repository's Ruff and mypy coverage and an explicit context manager without
changing the produced row.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any, cast

ARGUMENT_COUNT = 10


def _latency(value: object) -> str:
    """Return a nanosecond latency field or ``N/A`` when it is absent."""
    if value is None:
        return "N/A"
    if not isinstance(value, (int, float)) or isinstance(value, bool):
        message = f"latency field must be numeric or null; got {value!r}"
        raise TypeError(message)
    return f"{value:.0f}"


def main(argv: list[str]) -> int:
    """Append the row described by the shell argument vector."""
    if len(argv) != ARGUMENT_COUNT:
        print(  # noqa: T201 - CLI output
            f"bench_large_summary: expected {ARGUMENT_COUNT} arguments, "
            f"got {len(argv)}",
            file=sys.stderr,
        )
        return 2
    (
        path,
        size,
        chunk,
        slots,
        reps,
        warmup,
        api,
        verify,
        kind,
        summary,
    ) = argv
    result = cast(
        "dict[str, Any]",
        json.loads(Path(path).read_text(encoding="utf-8")),
    )
    values = (
        size,
        chunk,
        slots,
        reps,
        warmup,
        api,
        verify,
        kind,
        f"{result['median_gib_s']:.3f}",
        f"{result['min_gib_s']:.3f}",
        f"{result['max_gib_s']:.3f}",
        _latency(result["latency_p50_ns"]),
        _latency(result["latency_p95_ns"]),
        _latency(result["latency_p99_ns"]),
        result["latency_samples"],
        result["peak_rss_bytes"],
    )
    with Path(summary).open("a", encoding="utf-8") as handle:
        handle.write("\t".join(str(value) for value in values) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
