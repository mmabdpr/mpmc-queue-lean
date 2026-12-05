#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Aggregate benchmark JSON files into a human table and a CSV.

This is a *pilot* aggregator.  It reports medians/min/max and a descriptive
verdict using the decision order from docs/design/shared-memory-design.md section 3.
The final gate still requires the preregistered 30-pair bootstrap/Holm
analysis; a point-estimate verdict here is clearly labelled provisional.

The runner records each requested artifact in ``expected-artifacts.txt``
before launching the corresponding cell.  A missing or empty manifest,
malformed records, empty summary objects, rows without an explicit
``failed_runs`` count, rows that report failed runs, non-positive published
measurements, whitespace-only JSONL, missing declared artifacts, and declared
artifacts without a validated row are evidence problems; the summary is still
written before the tool exits nonzero.
"""

import csv
import json
import math
import sys
from pathlib import Path
from typing import Any, TypeAlias, cast

Record: TypeAlias = dict[str, Any]

DELTA = 0.10  # declared in bench/shm/PROTOCOL.md
MARGIN = {64: 0.97, 4096: 0.98, 1048576: 0.97}
LATENCY_MARGIN = 0.03  # upper bound <= 1.03
MEGA_RATE = 1e6
KILO_RATE = 1e3
REQUIRED_ARGUMENTS = 2
BROKER_IMPLEMENTATIONS = {"redis", "nats"}
EXPECTED_ARTIFACTS = "expected-artifacts.txt"
JSON_SUFFIXES = {".json", ".jsonl"}


def _validated_header(
    data: dict[str, Any],
) -> tuple[str, str, dict[str, Any], int, int, int, int] | str:
    """Return the required header fields or the first missing-field problem."""
    mode = data.get("mode")
    summary = data.get("summary")
    implementation = data.get("implementation")
    producers = data.get("producers")
    consumers = data.get("consumers")
    payload = data.get("payload_bytes", 0)
    failed = summary.get("failed_runs") if isinstance(summary, dict) else None
    checks = (
        (not isinstance(mode, str) or not mode, "missing mode"),
        (
            not isinstance(implementation, str) or not implementation,
            "missing implementation",
        ),
        (
            not isinstance(summary, dict) or not summary,
            "missing or empty summary object",
        ),
        (
            not isinstance(producers, int)
            or not isinstance(consumers, int)
            or not isinstance(payload, int),
            "missing producer, consumer, or payload count",
        ),
        (
            not isinstance(failed, int) or isinstance(failed, bool) or failed < 0,
            "missing or invalid failed_runs count",
        ),
    )
    for invalid, problem in checks:
        if invalid:
            return problem
    return (
        cast("str", mode),
        cast("str", implementation),
        cast("dict[str, Any]", summary),
        cast("int", producers),
        cast("int", consumers),
        cast("int", payload),
        cast("int", failed),
    )


def _record_from_object(name: str, data: object) -> tuple[Record | None, str | None]:
    """Build one table record and report why a JSON object is not evidence."""
    if not isinstance(data, dict):
        return None, f"{name}: top level is not a JSON object"
    header = _validated_header(data)
    if isinstance(header, str):
        return None, f"{name}: {header}"
    mode, implementation, summary, producers, consumers, payload, failed = header
    metric = _summary_metric(summary, mode)
    if metric is None:
        return None, f"{name}: summary has no usable {mode} median"
    record: Record = {
        "file": name,
        "impl": implementation,
        "mode": mode,
        "p": producers,
        "c": consumers,
        "payload": payload,
        "verify": data.get("verify", "full" if payload else "-"),
        "batch": data.get("batch"),
        "reps": data.get("reps") or summary.get("measured_runs"),
        "failed": failed,
    }
    if mode == "throughput":
        record["metric"] = metric
        record["min"] = summary.get("msg_per_s_min", record["metric"])
        record["max"] = summary.get("msg_per_s_max", record["metric"])
        record["unit"] = "msg/s"
        rate = record["metric"]
        record["gib"] = summary.get(
            "gib_per_s_median", rate * record["payload"] / 1073741824.0
        )
        record["ns"] = summary.get(
            "ns_per_message_median", 1e9 / rate if rate else None
        )
    elif mode == "latency":
        record["metric"] = metric
        record["min"] = summary.get("half_rtt_ns_min", record["metric"])
        record["max"] = summary.get("half_rtt_ns_max", record["metric"])
        record["unit"] = "ns"
        record["gib"] = None
        record["ns"] = record["metric"]
    else:
        record["metric"] = metric
        record["min"] = summary.get("msg_per_s_min", record["metric"])
        record["max"] = summary.get("msg_per_s_max", record["metric"])
        record["unit"] = "msg/s"
        record["gib"] = None
        record["ns"] = summary.get("ns_per_transfer_median")
    if failed:
        return record, f"{name}: reports {failed} failed run(s)"
    return record, None


def _summary_metric(summary: dict[str, Any], mode: str) -> float | None:
    """Return the finite, non-negative median a record must carry.

    An empty or metric-less summary is not evidence: treating it as a
    zero-failure row would let a broken producer pass the aggregation gate.
    """
    key = "half_rtt_ns_median" if mode == "latency" else "msg_per_s_median"
    value = summary.get(key)
    if (
        not isinstance(value, (int, float))
        or isinstance(value, bool)
        or not math.isfinite(value)
        or value <= 0
    ):
        return None
    return float(value)


def _load_json_file(path: Path) -> tuple[Record | None, str | None]:
    """Load one JSON result document, reporting unreadable or malformed input."""
    try:
        with path.open() as handle:
            data = json.load(handle)
    except OSError as error:
        return None, f"{path.name}: unreadable ({error})"
    except json.JSONDecodeError as error:
        return None, f"{path.name}: malformed JSON ({error})"
    return _record_from_object(path.name, data)


def _load_jsonl_file(path: Path, problems: list[str]) -> list[Record]:
    """Load one record per nonblank JSON line, reporting malformed rows."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        problems.append(f"{path.name}: unreadable ({error})")
        return []
    records: list[Record] = []
    has_row = False
    for number, line in enumerate(text.splitlines(), start=1):
        if not line.strip():
            continue
        has_row = True
        label = f"{path.name}:{number}"
        try:
            data = json.loads(line)
        except json.JSONDecodeError as error:
            problems.append(f"{label}: malformed JSON row ({error})")
            continue
        record, problem = _record_from_object(label, data)
        if problem is not None:
            problems.append(problem)
        if record is not None:
            records.append(record)
    if not has_row:
        problems.append(f"{path.name}: whitespace-only JSONL has no records")
    return records


def load(results_dir: str) -> tuple[list[Record], list[str]]:
    """Load result records and report every file that is not valid evidence."""
    records: list[Record] = []
    problems: list[str] = []
    results = Path(results_dir)
    try:
        paths = sorted(
            path
            for path in results.iterdir()
            if path.is_file() and path.suffix in JSON_SUFFIXES
        )
    except OSError as error:
        return records, [f"cannot list {results}: {error}"]
    for path in paths:
        if path.suffix == ".jsonl":
            records.extend(_load_jsonl_file(path, problems))
        else:
            record, problem = _load_json_file(path)
            if problem is not None:
                problems.append(problem)
            if record is not None:
                records.append(record)
    return records, problems


def expected_artifacts(results: Path) -> tuple[list[str], list[str]]:
    """Read the runner's declared artifact names and validate their shape."""
    path = results / EXPECTED_ARTIFACTS
    if not path.exists():
        return [], [f"{EXPECTED_ARTIFACTS}: missing artifact manifest"]
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        return [], [f"{EXPECTED_ARTIFACTS}: unreadable ({error})"]
    names: list[str] = []
    problems: list[str] = []
    for line in lines:
        name = line.strip()
        if not name or name.startswith("#"):
            continue
        if "/" in name or "\\" in name or name in {".", ".."}:
            problems.append(f"{EXPECTED_ARTIFACTS}: invalid artifact name {name!r}")
            continue
        names.append(name)
    if not names:
        problems.append(f"{EXPECTED_ARTIFACTS}: artifact manifest declares no files")
    return names, problems


def find_reference(records: list[Record], record: Record) -> Record | None:
    """Return the matching mpmc-shm row for a non-mpmc record, if one exists."""
    if record["impl"] == "mpmc-shm":
        return None
    for candidate in records:
        if (
            candidate["impl"] == "mpmc-shm"
            and candidate["mode"] == record["mode"]
            and candidate["p"] == record["p"]
            and candidate["c"] == record["c"]
            and candidate["payload"] == record["payload"]
            and candidate["verify"] == record["verify"]
            and (record["mode"] != "latency" or candidate["batch"] == record["batch"])
        ):
            return candidate
    return None


def _pair_failed(reference: Record | None, record: Record) -> bool:
    """Return True when either side of the pair reported a failed run."""
    return bool(record.get("failed", 0)) or (
        reference is not None and bool(reference.get("failed", 0))
    )


def _throughput_verdict(reference: Record, record: Record) -> str:
    """Return the provisional verdict for one throughput pair."""
    ratio = reference["metric"] / record["metric"]
    if ratio >= 1.0 + DELTA:
        return "win (provisional)"
    if ratio >= MARGIN.get(record["payload"], 0.97):
        return "non-inferior (provisional)"
    return "neither"


def _latency_verdict(reference: Record, record: Record) -> str:
    """Return the provisional verdict for one latency pair."""
    ratio = reference["metric"] / record["metric"]
    if ratio <= 1.0 - DELTA:
        return "win (provisional)"
    if ratio <= 1.0 + LATENCY_MARGIN:
        return "non-inferior (provisional)"
    return "neither"


def verdict(reference: Record | None, record: Record) -> str:
    """Return the descriptive verdict for one record against its mpmc reference.

    Brokers have no verdict, failed pairs are excluded, and a missing or
    non-positive rate is `n/a`; the remaining throughput and latency pairs use
    the design's mutually exclusive win/non-inferior/neither order.
    """
    if record["impl"] in BROKER_IMPLEMENTATIONS:
        return "separate (broker; no verdict)"
    if _pair_failed(reference, record):
        return "failed pair (no verdict)"
    if reference is None or reference["metric"] <= 0 or record["metric"] <= 0:
        return "n/a"
    if record["mode"].endswith("throughput"):
        return _throughput_verdict(reference, record)
    return _latency_verdict(reference, record)


def rate_text(rate: float) -> str:
    """Format one message rate with a unit that keeps the mantissa small."""
    if rate >= MEGA_RATE:
        return f"{rate / MEGA_RATE:.3f} M msg/s"
    if rate >= KILO_RATE:
        return f"{rate / KILO_RATE:.1f} k msg/s"
    return f"{rate:.0f} msg/s"


def _write_csv(csv_path: Path, records: list[Record]) -> None:
    """Write the machine-readable table for every loaded record."""
    with csv_path.open("w", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(
            [
                "implementation",
                "mode",
                "producers",
                "consumers",
                "payload_bytes",
                "verify",
                "batch",
                "median",
                "min",
                "max",
                "unit",
                "gib_per_s",
                "ns",
                "failed_runs",
                "verdict",
            ]
        )
        for record in records:
            writer.writerow(
                [
                    record["impl"],
                    record["mode"],
                    record["p"],
                    record["c"],
                    record["payload"],
                    record["verify"],
                    record["batch"] or "",
                    record["metric"],
                    record["min"],
                    record["max"],
                    record["unit"],
                    record.get("gib") or "",
                    record.get("ns") or "",
                    record["failed"],
                    verdict(find_reference(records, record), record),
                ]
            )


def _missing_artifact_problems(results: Path, expected: list[str]) -> list[str]:
    """Return one problem per declared artifact that is absent or empty."""
    problems: list[str] = []
    for name in expected:
        path = results / name
        if not path.is_file() or path.stat().st_size == 0:
            problems.append(f"{name}: expected artifact is missing or empty")
    return problems


def _unvalidated_artifact_problems(
    results: Path, expected: list[str], records: list[Record]
) -> list[str]:
    """Require every nonempty declared artifact to yield a validated row.

    A file that exists but contains only an empty summary, malformed frames, or
    whitespace would otherwise satisfy the presence check while contributing no
    evidence.
    """
    problems: list[str] = []
    loaded = [str(record["file"]) for record in records]
    for name in expected:
        path = results / name
        if not path.is_file() or path.stat().st_size == 0:
            continue
        if not any(
            loaded_name == name or loaded_name.startswith(f"{name}:")
            for loaded_name in loaded
        ):
            problems.append(f"{name}: expected artifact produced no validated row")
    return problems


def _print_table(records: list[Record]) -> None:
    """Print the Markdown result table."""
    print(  # noqa: T201 - CLI output
        "| impl | mode | P/C | payload B | verify | median | min | max | "
        "GiB/s | ns | failed | verdict vs mpmc |"
    )
    print("|---|---|---|---|---|---|---|---|---|---|---|---|")  # noqa: T201 - CLI output
    for record in records:
        reference = find_reference(records, record)
        metric = record["metric"]
        if record["mode"].endswith("throughput"):
            metric_text = rate_text(metric)
            min_text = rate_text(record["min"])
            max_text = rate_text(record["max"])
        else:
            metric_text = f"{metric:.1f} ns"
            min_text = f"{record['min']:.1f}"
            max_text = f"{record['max']:.1f}"
        gib = f"{record['gib']:.2f}" if record.get("gib") is not None else "-"
        ns = f"{record['ns']:.1f}" if record.get("ns") else "-"
        batch = (
            f" batch {record['batch']}"
            if record["mode"] == "latency" and record["batch"]
            else ""
        )
        print(  # noqa: T201 - CLI output
            f"| {record['impl']} | {record['mode']}{batch} | "
            f"{record['p']}P/{record['c']}C | {record['payload']} | "
            f"{record['verify']} | {metric_text} | {min_text} | {max_text} | "
            f"{gib} | {ns} | {record['failed']} | {verdict(reference, record)} |"
        )


def _print_notes() -> None:
    """Print the interpretation notes that apply to every pilot table."""
    print("\n## Notes\n")  # noqa: T201 - CLI output
    print(  # noqa: T201 - CLI output
        "- Redis/NATS are brokers with different delivery and persistence "
        "semantics; their 4P4C rows are separate, not the 1P1C headline."
    )
    print(  # noqa: T201 - CLI output
        "- iceoryx2 is fan-out/SPSC at 1P1C and has no competing-consumer "
        "4P4C mode, so no iceoryx2 4P4C row exists."
    )
    print(  # noqa: T201 - CLI output
        "- Descriptor-only rows are never credited with delivered bytes "
        "(GiB/s is 0 by construction).  They are an ablation, not a win."
    )
    print(  # noqa: T201 - CLI output
        "- macOS `clock_gettime(CLOCK_MONOTONIC)` on this machine reports "
        "1 us steps; serial latency is measured over a whole run, and "
        "per-batch tails are quantized."
    )


def main() -> int:
    """Print the summary table and write `summary.csv` into the results directory."""
    if len(sys.argv) != REQUIRED_ARGUMENTS:
        print("usage: bench_summary.py RESULTS_DIR", file=sys.stderr)  # noqa: T201 - CLI output
        return 2
    results_dir = Path(sys.argv[1])
    if not results_dir.is_dir():
        print(f"bench_summary: not a directory: {results_dir}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1

    records, problems = load(str(results_dir))
    expected, expected_problems = expected_artifacts(results_dir)
    problems.extend(expected_problems)
    problems.extend(_missing_artifact_problems(results_dir, expected))
    problems.extend(_unvalidated_artifact_problems(results_dir, expected, records))
    if not records:
        problems.append("no benchmark records found")

    records.sort(key=lambda r: (r["mode"], r["impl"], r["payload"], r["p"], r["c"]))

    print("# Benchmark summary\n")  # noqa: T201 - CLI output
    print(f"Results: `{results_dir.name}`\n")  # noqa: T201 - CLI output
    print(  # noqa: T201 - CLI output
        "Verdicts use the design's mutually exclusive order (win, then "
        "non-inferior, otherwise neither) on point estimates only.  They are "
        "**provisional**: the final gate requires the preregistered 30-pair "
        "block bootstrap with Holm adjustment.\n"
    )
    _print_table(records)
    _print_notes()

    if problems:
        print("\n## Evidence problems\n")  # noqa: T201 - CLI output
        for problem in problems:
            print(f"- {problem}")  # noqa: T201 - CLI output

    csv_path = results_dir / "summary.csv"
    _write_csv(csv_path, records)
    print(f"\nCSV: `{csv_path}`")  # noqa: T201 - CLI output

    if problems:
        for problem in problems:
            print(f"bench_summary: {problem}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
