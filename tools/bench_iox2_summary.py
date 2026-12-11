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
import tempfile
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
_SELFTEST_OK = 0
_SELFTEST_FAILURE = 1
_SELFTEST_ARGUMENT_ERROR = 2
_SELFTEST_RUNS = 2
_SELFTEST_FAILURES = 5
_SELFTEST_EMPTY_FAILURES = 2
_SELFTEST_THROUGHPUT_MEDIAN = 3_000_000.0
_SELFTEST_THROUGHPUT_MIN = 2_000_000.0
_SELFTEST_THROUGHPUT_MAX = 4_000_000.0
_SELFTEST_LATENCY_MEDIAN = 200.0
_SELFTEST_LATENCY_MIN = 100.0
_SELFTEST_LATENCY_MAX = 300.0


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


def _require(condition: object, message: str) -> None:
    """Raise a deterministic selftest failure when a check does not hold."""
    if not condition:
        raise SystemExit(message)


def _write_log(directory: Path, name: str, text: str) -> None:
    (directory / name).write_text(text, encoding="utf-8")


def _selftest_throughput(logs: Path, output: Path) -> None:
    _write_log(logs, "iox2-thr-1p1c-64B-r1.log", "2.0 M msg/s, 1.0 GiB/s, 500.0 ns/msg")
    _write_log(logs, "iox2-thr-1p1c-64B-r2.log", "4.0 M msg/s, 2.0 GiB/s, 250.0 ns/msg")
    _write_log(logs, "iox2-thr-1p1c-64B-r3.log", "no measurement in this run\n")
    status = main(
        ["throughput", str(logs), str(output), "iceoryx2", "64", "1024", "2", "0"]
    )
    _require(status == _SELFTEST_OK, "a complete throughput set was rejected")
    document = json.loads(output.read_text(encoding="utf-8"))
    summary = document["summary"]
    _require(summary["measured_runs"] == _SELFTEST_RUNS, "wrong throughput run count")
    _require(
        summary["msg_per_s_median"] == _SELFTEST_THROUGHPUT_MEDIAN,
        "wrong throughput median",
    )
    _require(
        summary["msg_per_s_min"] == _SELFTEST_THROUGHPUT_MIN, "wrong throughput minimum"
    )
    _require(
        summary["msg_per_s_max"] == _SELFTEST_THROUGHPUT_MAX, "wrong throughput maximum"
    )
    _require(summary["failed_runs"] == 0, "a complete set reported failures")
    _require(len(document["runs"]) == _SELFTEST_RUNS, "wrong throughput run rows")
    status = main(
        ["throughput", str(logs), str(output), "iceoryx2", "64", "1024", "4", "5"]
    )
    _require(status == _SELFTEST_FAILURE, "an incomplete throughput set was accepted")
    _require(
        json.loads(output.read_text(encoding="utf-8"))["summary"]["failed_runs"]
        == _SELFTEST_FAILURES,
        "the explicit failure count was not preserved",
    )
    empty = logs.parent / "empty-throughput"
    empty.mkdir()
    status = main(
        ["throughput", str(empty), str(output), "iceoryx2", "64", "1024", "2", "0"]
    )
    _require(status == _SELFTEST_FAILURE, "an empty throughput set was accepted")
    summary = json.loads(output.read_text(encoding="utf-8"))["summary"]
    _require(summary["measured_runs"] == 0, "empty throughput measured runs changed")
    _require(
        summary["failed_runs"] == _SELFTEST_EMPTY_FAILURES,
        "empty throughput failures changed",
    )
    zero = logs.parent / "zero-throughput"
    zero.mkdir()
    _write_log(zero, "iox2-thr-1p1c-64B-r1.log", "0.0 M msg/s, 0.0 GiB/s, 0.0 ns/msg")
    status = main(
        ["throughput", str(zero), str(output), "iceoryx2", "64", "1024", "1", "0"]
    )
    _require(status == _SELFTEST_OK, "a zero throughput measurement was rejected")
    summary = json.loads(output.read_text(encoding="utf-8"))["summary"]
    _require(summary["ns_per_message_median"] == 0, "zero median produced a rate")


def _selftest_latency(logs: Path, output: Path) -> None:
    _write_log(logs, "iox2-lat-1p1c-64B-r1.log", "half-RTT 100.0 ns")
    _write_log(logs, "iox2-lat-1p1c-64B-r2.log", "half-RTT 300.0 ns")
    _write_log(logs, "iox2-lat-1p1c-64B-r3.log", "no measurement in this run\n")
    status = main(["latency", str(logs), str(output), "iceoryx2", "64", "2", "0"])
    _require(status == _SELFTEST_OK, "a complete latency set was rejected")
    document = json.loads(output.read_text(encoding="utf-8"))
    summary = document["summary"]
    _require(summary["measured_runs"] == _SELFTEST_RUNS, "wrong latency run count")
    _require(
        summary["half_rtt_ns_median"] == _SELFTEST_LATENCY_MEDIAN,
        "wrong latency median",
    )
    _require(
        summary["half_rtt_ns_min"] == _SELFTEST_LATENCY_MIN, "wrong latency minimum"
    )
    _require(
        summary["half_rtt_ns_max"] == _SELFTEST_LATENCY_MAX, "wrong latency maximum"
    )
    _require(len(document["runs"]) == _SELFTEST_RUNS, "wrong latency run rows")
    status = main(["latency", str(logs), str(output), "iceoryx2", "64", "4", "1"])
    _require(status == _SELFTEST_FAILURE, "an incomplete latency set was accepted")
    empty = logs.parent / "empty-latency"
    empty.mkdir()
    status = main(["latency", str(empty), str(output), "iceoryx2", "64", "2", "0"])
    _require(status == _SELFTEST_FAILURE, "an empty latency set was accepted")
    summary = json.loads(output.read_text(encoding="utf-8"))["summary"]
    _require(summary["measured_runs"] == 0, "empty latency measured runs changed")
    _require(
        summary["failed_runs"] == _SELFTEST_EMPTY_FAILURES,
        "empty latency failures changed",
    )
    zero = logs.parent / "zero-latency"
    zero.mkdir()
    _write_log(zero, "iox2-lat-1p1c-64B-r1.log", "half-RTT 0.0 ns")
    status = main(["latency", str(zero), str(output), "iceoryx2", "64", "1", "0"])
    _require(status == _SELFTEST_OK, "a zero latency measurement was rejected")
    document = json.loads(output.read_text(encoding="utf-8"))
    _require(document["summary"]["half_rtt_ns_median"] == 0, "zero latency changed")


def _selftest_cli() -> None:
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        output = root / "out.json"
        _require(main([]) == _SELFTEST_ARGUMENT_ERROR, "a missing mode was accepted")
        _require(
            main(["throughput"]) == _SELFTEST_ARGUMENT_ERROR,
            "a short throughput vector was accepted",
        )
        _require(
            main(["throughput", "logs"]) == _SELFTEST_ARGUMENT_ERROR,
            "a short throughput argument list was accepted",
        )
        _require(
            main(["latency", "logs"]) == _SELFTEST_ARGUMENT_ERROR,
            "a short latency argument list was accepted",
        )
        _require(
            main(["bogus", "logs"]) == _SELFTEST_ARGUMENT_ERROR,
            "an unknown mode was accepted",
        )
        _require(
            _values(
                str(root),
                THROUGHPUT_PATTERN,
                "missing-*.log",
            )
            == [],
            "a missing log glob produced values",
        )
        _require(output.name == "out.json", "the output path changed")


def _selftest() -> int:
    """Exercise both document builders, their empty cases, and the CLI."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        logs = root / "logs"
        logs.mkdir()
        output = root / "out.json"
        _selftest_throughput(logs, output)
        _selftest_latency(logs, output)
        _selftest_cli()
        saw_failure = False
        try:
            _require(condition=False, message="expected selftest failure")
        except SystemExit:
            saw_failure = True
        _require(
            condition=saw_failure, message="the selftest failure path did not raise"
        )
    print("bench_iox2_summary selftest: ok")  # noqa: T201 - CLI output
    return 0


def main(argv: list[str]) -> int:
    """Write one aggregated document and return the shell's expected status."""
    if argv == ["--selftest"]:
        return _selftest()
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


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    raise SystemExit(main(sys.argv[1:]))
