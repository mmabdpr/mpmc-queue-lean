#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Aggregate iceoryx2 comparator logs into the shared benchmark JSON schema.

The shell runner owns process execution and the failure count; this helper owns
the log parsing and JSON write.  Keeping it in a tracked module gives the file
handling the repository's Ruff and mypy coverage and explicit context managers
without changing the recorded schema, values, or exit status.
"""

from __future__ import annotations

import json
import re
import statistics
import sys
from pathlib import Path

SCHEMA = "mpmc-shm-bench/1"
THROUGHPUT = "throughput"
LATENCY = "latency"
THROUGHPUT_PATTERN = re.compile(r"([0-9.]+) M msg/s, ([0-9.]+) GiB/s, ([0-9.]+) ns/msg")
LATENCY_PATTERN = re.compile(r"half-RTT ([0-9.]+) ns")
THROUGHPUT_ARGUMENTS = 7
LATENCY_ARGUMENTS = 6
MIN_ARGUMENTS = 2
BYTES_PER_GIB = 1073741824.0
NANOSECONDS_PER_SECOND = 1e9
MESSAGES_PER_MILLION = 1_000_000.0


def _values(
    logs: str,
    pattern: re.Pattern[str],
    glob_pattern: str,
    scale: float = 1.0,
) -> list[float]:
    """Return one measured value from every matching run log."""
    values: list[float] = []
    for path in sorted(Path(logs).glob(glob_pattern)):
        text = path.read_text(encoding="utf-8", errors="replace")
        match = pattern.search(text)
        if match is not None:
            values.append(float(match.group(1)) * scale)
    return values


def _throughput_document(
    spec: tuple[str, str, str, str, str],
    failed: int,
) -> tuple[dict[str, object], int]:
    """Return the throughput JSON document and its process exit status."""
    logs, implementation, payload, buffer, reps = spec
    values = _values(
        logs,
        THROUGHPUT_PATTERN,
        f"iox2-thr-1p1c-{payload}B-r*.log",
        MESSAGES_PER_MILLION,
    )
    failed = max(failed, int(reps) - len(values))
    if not values:
        return (
            {
                "schema": SCHEMA,
                "implementation": implementation,
                "mode": THROUGHPUT,
                "producers": 1,
                "consumers": 1,
                "payload_bytes": int(payload),
                "buffer": int(buffer),
                "reps": int(reps),
                "runs": [],
                "summary": {
                    "msg_per_s_median": 0,
                    "msg_per_s_min": 0,
                    "msg_per_s_max": 0,
                    "gib_per_s_median": 0,
                    "ns_per_message_median": 0,
                    "measured_runs": 0,
                    "failed_runs": failed,
                },
            },
            1,
        )
    median = statistics.median(values)
    return (
        {
            "schema": SCHEMA,
            "implementation": implementation,
            "mode": THROUGHPUT,
            "producers": 1,
            "consumers": 1,
            "payload_bytes": int(payload),
            "buffer": int(buffer),
            "reps": int(reps),
            "runs": [
                {"ok": True, "warmup": False, "msg_per_s": value} for value in values
            ],
            "summary": {
                "msg_per_s_median": median,
                "msg_per_s_min": min(values),
                "msg_per_s_max": max(values),
                "gib_per_s_median": median * int(payload) / BYTES_PER_GIB,
                "ns_per_message_median": (
                    NANOSECONDS_PER_SECOND / median if median else 0
                ),
                "measured_runs": len(values),
                "failed_runs": failed,
            },
        },
        1 if failed else 0,
    )


def _latency_document(
    spec: tuple[str, str, str, str],
    failed: int,
) -> tuple[dict[str, object], int]:
    """Return the latency JSON document and its process exit status."""
    logs, implementation, payload, reps = spec
    values = _values(
        logs,
        LATENCY_PATTERN,
        f"iox2-lat-1p1c-{payload}B-r*.log",
    )
    failed = max(failed, int(reps) - len(values))
    if not values:
        return (
            {
                "schema": SCHEMA,
                "implementation": implementation,
                "mode": LATENCY,
                "producers": 1,
                "consumers": 1,
                "payload_bytes": int(payload),
                "batch": 1,
                "reps": int(reps),
                "runs": [],
                "summary": {
                    "half_rtt_ns_median": 0,
                    "half_rtt_ns_min": 0,
                    "half_rtt_ns_max": 0,
                    "measured_runs": 0,
                    "failed_runs": failed,
                },
            },
            1,
        )
    median = statistics.median(values)
    return (
        {
            "schema": SCHEMA,
            "implementation": implementation,
            "mode": LATENCY,
            "producers": 1,
            "consumers": 1,
            "payload_bytes": int(payload),
            "batch": 1,
            "reps": int(reps),
            "runs": [
                {"ok": True, "warmup": False, "half_rtt_ns": value} for value in values
            ],
            "summary": {
                "half_rtt_ns_median": median,
                "half_rtt_ns_min": min(values),
                "half_rtt_ns_max": max(values),
                "measured_runs": len(values),
                "failed_runs": failed,
            },
        },
        1 if failed else 0,
    )


def main(argv: list[str]) -> int:
    """Write one aggregated document and return the shell's expected status."""
    if len(argv) < MIN_ARGUMENTS:
        print(  # noqa: T201 - CLI output
            "usage: bench_iox2_summary.py {throughput,latency} ...",
            file=sys.stderr,
        )
        return 2
    mode, rest = argv[0], argv[1:]
    if mode == THROUGHPUT:
        if len(rest) != THROUGHPUT_ARGUMENTS:
            print(  # noqa: T201 - CLI output
                "bench_iox2_summary: wrong throughput argument count",
                file=sys.stderr,
            )
            return 2
        logs, out, implementation, payload, buffer, reps, failed = rest
        document, status = _throughput_document(
            (logs, implementation, payload, buffer, reps),
            int(failed),
        )
    elif mode == LATENCY:
        if len(rest) != LATENCY_ARGUMENTS:
            print(  # noqa: T201 - CLI output
                "bench_iox2_summary: wrong latency argument count",
                file=sys.stderr,
            )
            return 2
        logs, out, implementation, payload, reps, failed = rest
        document, status = _latency_document(
            (logs, implementation, payload, reps),
            int(failed),
        )
    else:
        print(f"bench_iox2_summary: unknown mode {mode!r}", file=sys.stderr)  # noqa: T201 - CLI output
        return 2
    with Path(out).open("w", encoding="utf-8") as handle:
        json.dump(document, handle)
    return status


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
