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
import tempfile
from pathlib import Path
from typing import Any, cast

ARGUMENT_COUNT = 10
_SELFTEST_OK = 0
_SELFTEST_ARGUMENT_ERROR = 2


def _latency(value: object) -> str:
    """Return a nanosecond latency field or ``N/A`` when it is absent."""
    if value is None:
        return "N/A"
    if not isinstance(value, (int, float)) or isinstance(value, bool):
        message = f"latency field must be numeric or null; got {value!r}"
        raise TypeError(message)
    return f"{value:.0f}"


def _require(condition: object, message: str) -> None:
    """Raise a deterministic selftest failure when a check does not hold."""
    if not condition:
        raise SystemExit(message)


_SELFTEST_RESULT = {
    "median_gib_s": 1.25,
    "min_gib_s": 1.0,
    "max_gib_s": 1.5,
    "latency_p50_ns": 100.4,
    "latency_p95_ns": None,
    "latency_p99_ns": 200.6,
    "latency_samples": 42,
    "peak_rss_bytes": 1024,
}

_SELFTEST_EXPECTED = (
    "64\t8\t4096\t3\t1\tapi\tfull\tkind\t1.250\t1.000\t1.500\t100\tN/A\t201\t42\t1024\n"
)


def _selftest() -> int:
    """Exercise the appended row, latency formatting, and argument checks."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        result_path = root / "result.json"
        result_path.write_text(json.dumps(_SELFTEST_RESULT), encoding="utf-8")
        summary = root / "summary.tsv"
        arguments = [
            str(result_path),
            "64",
            "8",
            "4096",
            "3",
            "1",
            "api",
            "full",
            "kind",
            str(summary),
        ]
        _require(main(arguments) == _SELFTEST_OK, "the summary row was not appended")
        _require(
            summary.read_text(encoding="utf-8") == _SELFTEST_EXPECTED,
            "the appended row does not match the recorded values",
        )
        _require(
            main(arguments[:-1]) == _SELFTEST_ARGUMENT_ERROR,
            "a short argument vector was accepted",
        )
        _require(_latency(None) == "N/A", "a missing latency was not N/A")
        _require(_latency(7) == "7", "an integer latency was not formatted")
        for invalid in (True, "1.5"):
            raised = False
            try:
                _latency(invalid)
            except TypeError:
                raised = True
            _require(raised, f"latency {invalid!r} was accepted")
        saw_failure = False
        try:
            _require(condition=False, message="expected selftest failure")
        except SystemExit:
            saw_failure = True
        _require(
            condition=saw_failure, message="the selftest failure path did not raise"
        )
    print("bench_large_summary selftest: ok")  # noqa: T201 - CLI output
    return 0


def main(argv: list[str]) -> int:
    """Append the row described by the shell argument vector."""
    if argv == ["--selftest"]:
        return _selftest()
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


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    raise SystemExit(main(sys.argv[1:]))
