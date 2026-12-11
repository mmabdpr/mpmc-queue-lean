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

import contextlib
import csv
import io
import json
import math
import sys
import tempfile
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
        # The validated metric is strictly positive, so the derived rate is
        # always defined.
        record["ns"] = summary.get("ns_per_message_median", 1e9 / rate)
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


def _require(condition: object, message: str) -> None:
    """Raise a deterministic selftest failure when a check does not hold."""
    if not condition:
        raise SystemExit(message)


def _same(actual: object, expected: object, message: str) -> None:
    """Require exact equality without comparing fixture literals inline."""
    _require(actual == expected, message)


def _selftest_document(
    mode: str,
    summary: dict[str, Any],
    *,
    implementation: str = "mpmc-shm",
    payload: int = 64,
) -> dict[str, Any]:
    return {
        "mode": mode,
        "implementation": implementation,
        "producers": 1,
        "consumers": 1,
        "payload_bytes": payload,
        "summary": summary,
    }


def _selftest_record(  # noqa: PLR0913 - fixture builder exposes each record field.
    *,
    name: str = "row.json",
    implementation: str = "mpmc-shm",
    mode: str = "throughput",
    producers: int = 1,
    consumers: int = 1,
    payload: int = 64,
    verify: str = "full",
    batch: object = None,
    metric: float = 1_000_000.0,
    failed: int = 0,
    minimum: float | None = None,
    maximum: float | None = None,
    gib: float | None = None,
    ns: float | None = None,
) -> Record:
    return {
        "file": name,
        "impl": implementation,
        "mode": mode,
        "p": producers,
        "c": consumers,
        "payload": payload,
        "verify": verify,
        "batch": batch,
        "reps": 1,
        "failed": failed,
        "metric": metric,
        "min": metric if minimum is None else minimum,
        "max": metric if maximum is None else maximum,
        "unit": "ns" if mode == "latency" else "msg/s",
        "gib": gib,
        "ns": ns,
    }


def _run_main(arguments: list[str]) -> tuple[int, str, str]:
    previous = sys.argv
    sys.argv = ["bench_summary.py", *arguments]
    out = io.StringIO()
    err = io.StringIO()
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = main()
    finally:
        sys.argv = previous
    return status, out.getvalue(), err.getvalue()


def _selftest_valid_records() -> None:
    summary = {
        "msg_per_s_median": 1_000_000.0,
        "failed_runs": 0,
        "measured_runs": 1,
    }
    throughput = _selftest_document("throughput", summary)
    raw, problem = _record_from_object("throughput.json", throughput)
    _require(problem is None, f"valid throughput record rejected: {problem}")
    record = cast("Record", raw)
    _same(record["impl"], "mpmc-shm", "throughput implementation changed")
    _same(record["mode"], "throughput", "throughput mode changed")
    _same(record["metric"], 1_000_000.0, "throughput median changed")
    _same(
        record["gib"],
        1_000_000.0 * 64 / 1_073_741_824.0,
        "throughput GiB/s was not derived from the payload",
    )
    _same(record["ns"], 1e9 / 1_000_000.0, "throughput ns was not derived")
    _same(record["verify"], "full", "default verify label changed")
    _same(record["reps"], 1, "measured_runs fallback changed")
    throughput["reps"] = 7
    raw, problem = _record_from_object("throughput.json", throughput)
    _require(problem is None, f"explicit repetitions rejected: {problem}")
    _same(cast("Record", raw)["reps"], 7, "explicit repetitions were ignored")
    zero_payload = _selftest_document("throughput", summary, payload=0)
    raw, problem = _record_from_object("zero.json", zero_payload)
    _require(problem is None, f"zero payload rejected: {problem}")
    _same(cast("Record", raw)["verify"], "-", "zero payload verify label changed")
    failed = _selftest_document(
        "throughput",
        {"msg_per_s_median": 1_000_000.0, "failed_runs": 3},
    )
    raw, problem = _record_from_object("failed.json", failed)
    _require(problem is not None, "a failed run was accepted")
    _same(problem, "failed.json: reports 3 failed run(s)", "failure text changed")
    _same(cast("Record", raw)["metric"], 1_000_000.0, "failed row lost metric")
    latency = _selftest_document(
        "latency",
        {"half_rtt_ns_median": 250.0, "failed_runs": 0, "measured_runs": 2},
    )
    latency["batch"] = 8
    raw, problem = _record_from_object("latency.json", latency)
    _require(problem is None, f"valid latency record rejected: {problem}")
    record = cast("Record", raw)
    _same(record["metric"], 250.0, "latency median changed")
    _same(record["unit"], "ns", "latency unit changed")
    _same(record["ns"], 250.0, "latency ns changed")
    _same(record["batch"], 8, "latency batch changed")
    _require(record["gib"] is None, "latency gained a GiB/s value")
    stream = _selftest_document(
        "stream",
        {
            "msg_per_s_median": 10.0,
            "failed_runs": 0,
            "ns_per_transfer_median": 5.0,
        },
    )
    raw, problem = _record_from_object("stream.json", stream)
    _require(problem is None, f"valid stream record rejected: {problem}")
    record = cast("Record", raw)
    _same(record["unit"], "msg/s", "stream unit changed")
    _same(record["ns"], 5.0, "stream transfer ns changed")
    _require(record["gib"] is None, "stream gained a GiB/s value")
    stream["summary"] = {"msg_per_s_median": 10.0, "failed_runs": 0}
    raw, problem = _record_from_object("stream.json", stream)
    _require(problem is None, f"stream record without ns rejected: {problem}")
    _require(cast("Record", raw)["ns"] is None, "stream ns should stay absent")


def _selftest_invalid_records() -> None:
    raw, problem = _record_from_object("rows.json", [])
    _require(raw is None, "a non-object record was accepted")
    _same(problem, "rows.json: top level is not a JSON object", "object text")
    base = _selftest_document(
        "throughput",
        {"msg_per_s_median": 1_000_000.0, "failed_runs": 0},
    )
    missing_mode = dict(base)
    del missing_mode["mode"]
    _same(
        _record_from_object("x.json", missing_mode)[1],
        "x.json: missing mode",
        "missing mode was accepted",
    )
    empty_mode = dict(base)
    empty_mode["mode"] = ""
    _same(
        _record_from_object("x.json", empty_mode)[1],
        "x.json: missing mode",
        "empty mode was accepted",
    )
    missing_impl = dict(base)
    del missing_impl["implementation"]
    _same(
        _record_from_object("x.json", missing_impl)[1],
        "x.json: missing implementation",
        "missing implementation was accepted",
    )
    empty_impl = dict(base)
    empty_impl["implementation"] = ""
    _same(
        _record_from_object("x.json", empty_impl)[1],
        "x.json: missing implementation",
        "empty implementation was accepted",
    )
    missing_summary = dict(base)
    del missing_summary["summary"]
    _same(
        _record_from_object("x.json", missing_summary)[1],
        "x.json: missing or empty summary object",
        "missing summary was accepted",
    )
    list_summary = dict(base)
    list_summary["summary"] = []
    _same(
        _record_from_object("x.json", list_summary)[1],
        "x.json: missing or empty summary object",
        "list summary was accepted",
    )
    empty_summary = dict(base)
    empty_summary["summary"] = {}
    _same(
        _record_from_object("x.json", empty_summary)[1],
        "x.json: missing or empty summary object",
        "empty summary was accepted",
    )
    bad_producers = dict(base)
    bad_producers["producers"] = "1"
    _same(
        _record_from_object("x.json", bad_producers)[1],
        "x.json: missing producer, consumer, or payload count",
        "string producers were accepted",
    )
    bad_consumers = dict(base)
    bad_consumers["consumers"] = "1"
    _same(
        _record_from_object("x.json", bad_consumers)[1],
        "x.json: missing producer, consumer, or payload count",
        "string consumers were accepted",
    )
    bad_payload = dict(base)
    bad_payload["payload_bytes"] = "64"
    _same(
        _record_from_object("x.json", bad_payload)[1],
        "x.json: missing producer, consumer, or payload count",
        "string payload was accepted",
    )
    missing_payload = dict(base)
    del missing_payload["payload_bytes"]
    raw, problem = _record_from_object("x.json", missing_payload)
    _require(problem is None, f"missing payload should default: {problem}")
    _same(cast("Record", raw)["payload"], 0, "missing payload default changed")
    missing_failed = dict(base)
    missing_failed["summary"] = {"msg_per_s_median": 1_000_000.0}
    _same(
        _record_from_object("x.json", missing_failed)[1],
        "x.json: missing or invalid failed_runs count",
        "missing failed_runs was accepted",
    )
    bool_failed = dict(base)
    bool_failed["summary"] = {
        "msg_per_s_median": 1_000_000.0,
        "failed_runs": True,
    }
    _same(
        _record_from_object("x.json", bool_failed)[1],
        "x.json: missing or invalid failed_runs count",
        "boolean failed_runs was accepted",
    )
    negative_failed = dict(base)
    negative_failed["summary"] = {
        "msg_per_s_median": 1_000_000.0,
        "failed_runs": -1,
    }
    _same(
        _record_from_object("x.json", negative_failed)[1],
        "x.json: missing or invalid failed_runs count",
        "negative failed_runs was accepted",
    )


def _selftest_metric_values() -> None:
    for value in ("1.0", True, float("nan"), 0.0, -1.0):
        metric = {"msg_per_s_median": value}
        _require(
            _summary_metric(metric, "throughput") is None,
            f"invalid throughput metric {value!r} was accepted",
        )
        _require(
            _summary_metric({"half_rtt_ns_median": value}, "latency") is None,
            f"invalid latency metric {value!r} was accepted",
        )
    _same(_summary_metric({"msg_per_s_median": 2.5}, "throughput"), 2.5, "metric")
    _same(_summary_metric({"half_rtt_ns_median": 2.5}, "latency"), 2.5, "latency")


def _selftest_file_loading(root: Path) -> None:
    results = root / "results"
    results.mkdir()
    valid = _selftest_document(
        "throughput",
        {"msg_per_s_median": 1_000_000.0, "failed_runs": 0},
    )
    (results / "valid.json").write_text(json.dumps(valid), encoding="utf-8")
    (results / "malformed.json").write_text("{", encoding="utf-8")
    (results / "top-level.json").write_text("[]", encoding="utf-8")
    (results / "ignore.txt").write_text("ignored", encoding="utf-8")
    (results / "nested").mkdir()
    (results / "dir.json").mkdir()
    row_without_metric = {
        "mode": "throughput",
        "implementation": "mpmc-shm",
        "producers": 1,
        "consumers": 1,
        "payload_bytes": 64,
        "summary": {"failed_runs": 0},
    }
    rows = "\n".join(
        [
            "",
            json.dumps(valid),
            "{not json",
            json.dumps(row_without_metric),
            "   ",
            "",
        ]
    )
    (results / "rows.jsonl").write_text(rows, encoding="utf-8")
    records, problems = load(str(results))
    _same(len(records), 2, "load did not collect the valid JSON records")
    _same(len(problems), 4, "load did not report every invalid record")
    missing_problem = _load_json_file(results / "missing.json")[1]
    _require(
        isinstance(missing_problem, str)
        and missing_problem.startswith("missing.json: unreadable ("),
        "missing JSON was not reported",
    )
    blank = results / "blank.jsonl"
    blank.write_text(" \n\t\n", encoding="utf-8")
    loader_problems: list[str] = []
    _same(_load_jsonl_file(blank, loader_problems), [], "blank JSONL yielded rows")
    _same(
        loader_problems,
        ["blank.jsonl: whitespace-only JSONL has no records"],
        "blank text",
    )
    loader_problems.clear()
    _same(
        _load_jsonl_file(results, loader_problems),
        [],
        "a directory parsed as JSONL",
    )
    _same(len(loader_problems), 1, "directory JSONL problem count changed")
    _require(
        loader_problems[0].startswith("results: unreadable"),
        "dir text",
    )
    missing_records, missing_problems = load(str(root / "absent"))
    _same(missing_records, [], "a missing directory yielded records")
    _same(len(missing_problems), 1, "missing directory problem count changed")
    _require(
        missing_problems[0].startswith(f"cannot list {root / 'absent'}"),
        "missing directory text",
    )


def _selftest_manifests(root: Path) -> None:
    results = root / "manifests"
    results.mkdir()
    _same(
        expected_artifacts(results),
        ([], ["expected-artifacts.txt: missing artifact manifest"]),
        "missing manifest was accepted",
    )
    (results / "expected-artifacts.txt").write_text(
        "# comment\n\nvalid.json\n",
        encoding="utf-8",
    )
    _same(expected_artifacts(results), (["valid.json"], []), "valid manifest")
    (results / "expected-artifacts.txt").write_text(
        "sub/valid.json\nback\\slash.json\n.\n..\n",
        encoding="utf-8",
    )
    names, problems = expected_artifacts(results)
    _same(names, [], "invalid manifest names were accepted")
    _same(len(problems), 5, "invalid manifest problem count changed")
    (results / "expected-artifacts.txt").write_text("# only\n\n", encoding="utf-8")
    _same(
        expected_artifacts(results),
        ([], ["expected-artifacts.txt: artifact manifest declares no files"]),
        "empty manifest was accepted",
    )
    directory = root / "manifest-dir"
    directory.mkdir()
    (directory / "expected-artifacts.txt").mkdir()
    names, problems = expected_artifacts(directory)
    _same(names, [], "a manifest directory yielded names")
    _same(len(problems), 1, "manifest directory problem count changed")
    _require(
        problems[0].startswith("expected-artifacts.txt: unreadable"),
        "manifest directory text changed",
    )
    artifacts = root / "artifacts"
    artifacts.mkdir()
    (artifacts / "empty.json").write_text("", encoding="utf-8")
    _same(
        _missing_artifact_problems(artifacts, ["absent.json", "empty.json"]),
        [
            "absent.json: expected artifact is missing or empty",
            "empty.json: expected artifact is missing or empty",
        ],
        "missing artifacts were accepted",
    )
    (artifacts / "present.json").write_text("{}", encoding="utf-8")
    _same(_missing_artifact_problems(artifacts, []), [], "no artifacts changed")
    (artifacts / "unvalidated.json").write_text("{}", encoding="utf-8")
    loaded = [
        _selftest_record(name="present.json"),
        _selftest_record(name="rows.jsonl:1"),
    ]
    _same(
        _unvalidated_artifact_problems(
            artifacts, ["present.json", "rows.jsonl", "unvalidated.json"], loaded
        ),
        ["unvalidated.json: expected artifact produced no validated row"],
        "unvalidated artifact was accepted",
    )
    _same(
        _unvalidated_artifact_problems(artifacts, ["empty.json"], []),
        [],
        "an empty artifact needed a row",
    )
    (artifacts / "empty.json").write_text("x", encoding="utf-8")
    _same(
        _unvalidated_artifact_problems(artifacts, ["empty.json"], []),
        ["empty.json: expected artifact produced no validated row"],
        "unvalidated empty artifact was accepted",
    )


def _selftest_pairs() -> None:
    record = _selftest_record(implementation="redis")
    candidates = [
        _selftest_record(implementation="redis"),
        _selftest_record(mode="latency"),
        _selftest_record(producers=2),
        _selftest_record(consumers=2),
        _selftest_record(payload=128),
        _selftest_record(verify="fast"),
    ]
    matching = _selftest_record(name="matching.json")
    _require(find_reference([*candidates, matching], record) is matching, "no match")
    _require(
        find_reference([_selftest_record()], _selftest_record()) is None, "self match"
    )
    _require(
        find_reference([record], record) is None, "mpmc self reference was returned"
    )
    latency = _selftest_record(implementation="redis", mode="latency", batch=4)
    latency_mismatch = _selftest_record(mode="latency", batch=8)
    latency_match = _selftest_record(name="latency.json", mode="latency", batch=4)
    _require(
        find_reference([latency_mismatch, latency_match], latency) is latency_match,
        "latency batch reference was not matched",
    )
    _same(
        actual=_pair_failed(None, _selftest_record(failed=0)),
        expected=False,
        message="clean pair failed",
    )
    _same(
        actual=_pair_failed(None, _selftest_record(failed=1)),
        expected=True,
        message="failed row passed",
    )
    _same(
        actual=_pair_failed(_selftest_record(failed=0), _selftest_record(failed=0)),
        expected=False,
        message="clean reference failed",
    )
    _same(
        actual=_pair_failed(_selftest_record(failed=2), _selftest_record(failed=0)),
        expected=True,
        message="failed reference passed",
    )
    reference = _selftest_record(metric=1_000_000.0)
    win = _selftest_record(metric=900_000.0)
    equal = _selftest_record(metric=1_000_000.0)
    slow = _selftest_record(metric=2_000_000.0)
    _same(_throughput_verdict(reference, win), "win (provisional)", "throughput win")
    _same(
        _throughput_verdict(reference, equal),
        "non-inferior (provisional)",
        "throughput tie",
    )
    _same(_throughput_verdict(reference, slow), "neither", "throughput slow")
    unknown = _selftest_record(metric=1_000_000.0, payload=12345)
    _same(
        _throughput_verdict(reference, unknown), "non-inferior (provisional)", "margin"
    )
    latency_reference = _selftest_record(mode="latency", metric=100.0)
    latency_win = _selftest_record(mode="latency", metric=120.0)
    latency_tie = _selftest_record(mode="latency", metric=100.0)
    latency_slow = _selftest_record(mode="latency", metric=50.0)
    _same(
        _latency_verdict(latency_reference, latency_win), "win (provisional)", "lat win"
    )
    _same(
        _latency_verdict(latency_reference, latency_tie),
        "non-inferior (provisional)",
        "lat tie",
    )
    _same(_latency_verdict(latency_reference, latency_slow), "neither", "lat slow")
    broker = _selftest_record(implementation="redis", metric=1.0)
    _same(verdict(None, broker), "separate (broker; no verdict)", "broker verdict")
    failed_record = _selftest_record(failed=1, metric=1.0)
    _same(verdict(None, failed_record), "failed pair (no verdict)", "failed record")
    _same(
        verdict(_selftest_record(failed=1, metric=1.0), _selftest_record(metric=1.0)),
        "failed pair (no verdict)",
        "failed reference",
    )
    _same(verdict(None, _selftest_record(metric=1.0)), "n/a", "missing reference")
    _same(
        verdict(_selftest_record(metric=0.0), _selftest_record(metric=1.0)),
        "n/a",
        "zero reference metric",
    )
    _same(
        verdict(_selftest_record(metric=1.0), _selftest_record(metric=0.0)),
        "n/a",
        "zero record metric",
    )
    _same(
        verdict(
            _selftest_record(metric=1_000_000.0), _selftest_record(metric=900_000.0)
        ),
        "win (provisional)",
        "verdict throughput win",
    )
    _same(
        verdict(
            _selftest_record(mode="latency", metric=100.0),
            _selftest_record(mode="latency", metric=120.0),
        ),
        "win (provisional)",
        "verdict latency win",
    )
    _same(rate_text(1_000_000.0), "1.000 M msg/s", "mega rate")
    _same(rate_text(1_500.0), "1.5 k msg/s", "kilo rate")
    _same(rate_text(1.0), "1 msg/s", "unit rate")


def _selftest_rendering(root: Path) -> None:
    records = [
        _selftest_record(
            name="throughput.json",
            metric=1_000_000.0,
            gib=1.5,
            ns=1_000.0,
            batch=None,
        ),
        _selftest_record(
            name="latency.json",
            mode="latency",
            metric=250.0,
            minimum=200.0,
            maximum=300.0,
            gib=None,
            ns=0.0,
            batch=8,
        ),
        _selftest_record(
            name="latency-empty.json",
            mode="latency",
            metric=200.0,
            gib=None,
            ns=1.0,
            batch=None,
        ),
        _selftest_record(
            name="stream.json",
            mode="stream",
            metric=10.0,
            gib=0.0,
            ns=None,
        ),
    ]
    csv_path = root / "summary.csv"
    _write_csv(csv_path, records)
    rows = list(csv.reader(csv_path.read_text(encoding="utf-8").splitlines()))
    _same(rows[0][0], "implementation", "CSV header changed")
    _same(rows[1][6], "", "empty batch cell changed")
    _same(rows[2][6], "8", "batch cell changed")
    _same(rows[1][11], "1.5", "GiB/s cell changed")
    _same(rows[2][11], "", "empty GiB/s cell changed")
    _same(rows[2][12], "", "zero ns cell changed")
    _same(rows[4][11], "", "zero GiB/s cell changed")
    _same(rows[4][12], "", "empty ns cell changed")
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        _print_table(records)
    table = out.getvalue()
    _require("1.000 M msg/s" in table, "throughput rate row missing")
    _require("250.0 ns" in table, "latency row missing")
    _require("batch 8" in table, "latency batch missing")
    _require("| - |" in table, "empty GiB/s marker missing")


def _selftest_cli(root: Path) -> None:
    status, _, err = _run_main([])
    _same(status, 2, "missing arguments were accepted")
    _require("usage: bench_summary.py RESULTS_DIR" in err, "usage text changed")
    missing = root / "missing"
    status, _, err = _run_main([str(missing)])
    _same(status, 1, "a missing directory was accepted")
    _require(f"not a directory: {missing}" in err, "directory error text changed")
    empty = root / "empty"
    empty.mkdir()
    status, out, err = _run_main([str(empty)])
    _same(status, 1, "an empty directory was accepted")
    _require("no benchmark records found" in err, "empty record problem missing")
    _require("missing artifact manifest" in err, "missing manifest problem missing")
    _require("Evidence problems" in out, "evidence section missing")
    valid = root / "valid"
    valid.mkdir()
    (valid / "valid.json").write_text(
        json.dumps(
            _selftest_document(
                "throughput",
                {"msg_per_s_median": 1_000_000.0, "failed_runs": 0},
            )
        ),
        encoding="utf-8",
    )
    (valid / "expected-artifacts.txt").write_text("valid.json\n", encoding="utf-8")
    status, out, err = _run_main([str(valid)])
    _same(status, 0, "a valid results directory was rejected")
    _same(err, "", "a valid run reported a problem")
    _require("Benchmark summary" in out, "summary heading missing")
    _require("CSV:" in out, "CSV footer missing")
    _require((valid / "summary.csv").is_file(), "summary.csv was not written")
    failed = root / "failed"
    failed.mkdir()
    (failed / "failed.json").write_text(
        json.dumps(
            _selftest_document(
                "throughput",
                {"msg_per_s_median": 1_000_000.0, "failed_runs": 1},
            )
        ),
        encoding="utf-8",
    )
    (failed / "expected-artifacts.txt").write_text("failed.json\n", encoding="utf-8")
    status, out, err = _run_main([str(failed)])
    _same(status, 1, "a failed run was accepted")
    _require("reports 1 failed run(s)" in err, "failed run problem missing")
    _require("Evidence problems" in out, "failed evidence section missing")


def _selftest() -> int:
    """Exercise every loader, verdict, renderer, and CLI path."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        _selftest_valid_records()
        _selftest_invalid_records()
        _selftest_metric_values()
        _selftest_file_loading(root)
        _selftest_manifests(root)
        _selftest_pairs()
        _selftest_rendering(root)
        _selftest_cli(root)
        saw_failure = False
        try:
            _require(condition=False, message="expected selftest failure")
        except SystemExit:
            saw_failure = True
        _require(
            condition=saw_failure, message="the selftest failure path did not raise"
        )
    print("bench_summary selftest: ok")  # noqa: T201 - CLI output
    return 0


def main() -> int:
    """Print the summary table and write `summary.csv` into the results directory."""
    if sys.argv[1:] == ["--selftest"]:
        return _selftest()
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


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    sys.exit(main())
