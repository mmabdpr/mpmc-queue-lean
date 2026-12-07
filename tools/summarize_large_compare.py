#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Summarize large-object comparison JSONL rows.

The summary is derived from per-run wall times. GiB/s is computed from the
median time, never by averaging per-run GiB/s. Failed measured rows are never
dropped; they are counted and reported.

Groups include the effective configuration: adapter, payload kind, track,
object and chunk bytes, credit window, physical slots, prezero, stream count,
aggregate/component role, and a stable signature of the adapter/server
configuration. Rows with different broker limits or socket modes are never
pooled. Four-stream component rows are excluded from the 1P1C table; aggregate
rows are summarized separately with their makespan.

Paired mpmc-vs-iceoryx2 statistics use matching 1P1C
kind/track/geometry/window/prezero/rep cells with the same deterministic
stream id. Physical ring slots are adapter-specific (mpmc uses
max(2, nextpow2(window + 1)); iceoryx2 may reserve a different count) and are
reported per adapter, never used to split a pair. Rows with different prezero
modes or effective configurations are not pooled. Bootstrap 95% intervals of
the paired delta and paired percentage are reported only with n >= 11 and a
fixed seed.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import random
import statistics
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, TextIO, TypeAlias, cast

# Parsed JSON rows are validated field by field at their boundary, so their
# values stay dynamic while the container shape is fixed.
JsonObject: TypeAlias = dict[str, Any]

GIB = 1 << 30
BOOTSTRAP_SEED = 0x4C434F4D50
BOOTSTRAP_ROUNDS = 10000
MIN_BOOTSTRAP_SAMPLES = 11
MATERIAL_PERCENT = 2.0
FOUR_STREAMS = 4
SELFTEST_REPS = 12
SELFTEST_MPMC_SLOTS = 4
SELFTEST_ICEORYX_SLOTS = 3

# Run-specific endpoint names are unique per attempt (a nonce is appended), so
# they must not split otherwise identical groups. Server limits, versions,
# socket modes, and effective buffer sizes are stable and remain in the key.
VOLATILE_CONFIG_KEYS = {
    "data_key",
    "ack_key",
    "data",
    "ack",
    "subject",
    "ack_subject",
    "service",
    "ack_service",
    "client_id",
    "data_client_id",
    "ack_client_id",
}

FIELDS = [
    "adapter",
    "family",
    "kind",
    "track",
    "bytes",
    "chunk",
    "chunks",
    "window",
    "slots",
    "prezero",
    "streams",
    "aggregate",
    "reps",
    "fails",
    "median_ms",
    "min_ms",
    "max_ms",
    "gib_s",
    "fill_p50_ns",
    "validate_p50_ns",
    "latency_p50_ns",
    "producer_cpu_ms",
    "consumer_cpu_ms",
    "server_cpu_ms",
    "producer_rss_peak_mib",
    "consumer_rss_peak_mib",
    "server_rss_end_mib",
    "payload_bound",
    "config",
]

AGGREGATE_FIELDS = [
    "adapter",
    "family",
    "kind",
    "track",
    "bytes",
    "per_stream_bytes",
    "per_stream_chunks",
    "per_stream_window",
    "per_stream_slots",
    "chunk",
    "chunks",
    "window",
    "slots",
    "prezero",
    "streams",
    "reps",
    "fails",
    "makespan_ms",
    "min_makespan_ms",
    "max_makespan_ms",
    "aggregate_gib_s",
    "start_skew_ms",
    "max_start_skew_ms",
    "release_to_start_ms",
    "server_cpu_ms",
    "server_rss_end_mib",
    "config",
]

COMPONENT_FIELDS = [
    "adapter",
    "family",
    "kind",
    "track",
    "bytes",
    "chunk",
    "window",
    "slots",
    "prezero",
    "streams",
    "stream_index",
    "reps",
    "fails",
    "median_ms",
    "min_ms",
    "max_ms",
    "gib_s",
    "config",
]

PAIRED_FIELDS = [
    "kind",
    "track",
    "bytes",
    "chunk",
    "window",
    "slots_mpmc",
    "slots_iceoryx2",
    "prezero_mpmc",
    "prezero_iceoryx2",
    "n",
    "median_delta_ms",
    "min_delta_ms",
    "max_delta_ms",
    "median_ratio",
    "min_ratio",
    "max_ratio",
    "median_delta_percent",
    "ci_low_ms",
    "ci_high_ms",
    "ci_low_percent",
    "ci_high_percent",
    "material",
    "reason",
]


def load(path: Path) -> list[JsonObject]:
    """Load a JSONL file, rejecting non-object rows and non-finite constants."""
    rows: list[JsonObject] = []
    with path.open(encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            stripped = line.strip()
            if not stripped:
                continue
            try:
                parsed = json.loads(
                    stripped,
                    parse_constant=lambda value: (_ for _ in ()).throw(
                        ValueError(f"non-finite JSON constant {value}")
                    ),
                )
            except (json.JSONDecodeError, ValueError) as error:
                msg = f"{path}:{number}: {error}"
                raise SystemExit(msg) from error
            if not isinstance(parsed, dict):
                msg = f"{path}:{number}: row is not a JSON object"
                raise SystemExit(msg)
            rows.append(parsed)
    return rows


def median(values: list[float]) -> float | None:
    """Return the median of `values`, or None for an empty list."""
    return float(statistics.median(values)) if values else None


def median_or_none(values: list[float]) -> float | None:
    """Return the median of the non-zero values, or None when there are none."""
    filtered = [value for value in values if value]
    return median(filtered)


def fmt(value: object, digits: int = 3) -> str:
    """Format a metric for a table: N/A, a fixed float, or its string form."""
    if value is None:
        return "N/A"
    if isinstance(value, float):
        return f"{value:.{digits}f}"
    return str(value)


def parse_stream_id(value: object) -> int | None:
    """Return a stream id parsed from an int or a numeric string, else None."""
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        try:
            return int(value, 0)
        except ValueError:
            return None
    return None


def config_signature(row: JsonObject) -> str:
    """Return a stable JSON signature of the row's non-volatile configuration."""
    config = row.get("config")
    if not isinstance(config, dict):
        return ""
    stable = {
        key: value for key, value in config.items() if key not in VOLATILE_CONFIG_KEYS
    }
    return json.dumps(stable, sort_keys=True, separators=(",", ":"))


def group_key(row: JsonObject) -> tuple[Any, ...]:
    """Return the grouping key that keeps incomparable rows apart."""
    return (
        row.get("adapter"),
        row.get("kind"),
        row.get("track"),
        row.get("bytes"),
        row.get("chunk"),
        row.get("window", 0),
        row.get("slots", 0),
        bool(row.get("prezero", False)),
        int(row.get("streams", 1) or 1),
        bool(row.get("aggregate", False)),
        bool(row.get("component", False)),
        config_signature(row),
        row.get("stream_index", 0),
    )


def row_role(row: JsonObject) -> str:
    """Return `single`, `component`, or `aggregate` for one result row."""
    if bool(row.get("aggregate", False)):
        return "aggregate"
    try:
        streams = int(row.get("streams", 1) or 1)
    except (TypeError, ValueError, OverflowError):
        streams = 1
    if bool(row.get("component", False)) or streams != 1:
        return "component"
    return "single"


def summarize_group(key: tuple[Any, ...], members: list[JsonObject]) -> JsonObject:
    """Return the summary row for one group of measured rows."""
    passes = [row for row in members if row.get("status") == "pass"]
    fails = len(members) - len(passes)
    times = [float(row["completion_ns"]) for row in passes if row.get("completion_ns")]
    median_ns = median(times)
    first = members[0] if members else {}
    producer_cpu = median_or_none([row.get("producer_cpu_ns", 0) for row in passes])
    consumer_cpu = median_or_none([row.get("consumer_cpu_ns", 0) for row in passes])
    server_cpu = median_or_none([row.get("server_cpu_ns", 0) for row in passes])
    producer_rss = median_or_none([row.get("producer_rss_bytes", 0) for row in passes])
    consumer_rss = median_or_none([row.get("consumer_rss_bytes", 0) for row in passes])
    server_rss = median_or_none([row.get("server_rss_bytes", 0) for row in passes])
    start_skew_ns = median_or_none([row.get("start_skew_ns", 0) for row in passes])
    release_to_start_ns = median_or_none(
        [
            max(
                0,
                int(row.get("started_ns", 0)) - int(row.get("barrier_go_ns", 0)),
            )
            for row in passes
            if row.get("started_ns") and row.get("barrier_go_ns")
        ]
    )
    return {
        "adapter": key[0],
        "family": first.get("family", ""),
        "kind": key[1],
        "track": key[2],
        "bytes": key[3],
        "chunk": key[4],
        "chunks": first.get("chunks", 0),
        "window": key[5],
        "slots": key[6],
        "prezero": key[7],
        "streams": key[8],
        "aggregate": key[9],
        "stream_index": key[12],
        "reps": len(passes),
        "fails": fails,
        "median_ms": median_ns / 1e6 if median_ns else None,
        "min_ms": min(times) / 1e6 if times else None,
        "max_ms": max(times) / 1e6 if times else None,
        "gib_s": (key[3] / (median_ns * 1e-9 * GIB) if median_ns and key[3] else None),
        "fill_p50_ns": median_or_none([row.get("fill_p50_ns", 0) for row in passes]),
        "validate_p50_ns": median_or_none(
            [row.get("validate_p50_ns", 0) for row in passes]
        ),
        "latency_p50_ns": median_or_none(
            [row.get("latency_p50_ns", 0) for row in passes]
        ),
        "producer_cpu_ms": (producer_cpu / 1e6 if producer_cpu is not None else None),
        "consumer_cpu_ms": (consumer_cpu / 1e6 if consumer_cpu is not None else None),
        "server_cpu_ms": (server_cpu / 1e6 if server_cpu is not None else None),
        "producer_rss_peak_mib": (
            producer_rss / (1 << 20) if producer_rss is not None else None
        ),
        "consumer_rss_peak_mib": (
            consumer_rss / (1 << 20) if consumer_rss is not None else None
        ),
        "server_rss_end_mib": (
            server_rss / (1 << 20) if server_rss is not None else None
        ),
        "start_skew_ms": (start_skew_ns / 1e6 if start_skew_ns is not None else None),
        "max_start_skew_ms": (
            max((row.get("start_skew_ns", 0) for row in passes), default=0) / 1e6
            if passes
            else None
        ),
        "release_to_start_ms": (
            release_to_start_ns / 1e6 if release_to_start_ns is not None else None
        ),
        "payload_bound": "N/A",
        "config": key[11],
    }


def summarize(rows: list[JsonObject]) -> tuple[JsonObject, list[str]]:
    """Split rows into single, aggregate, and component summaries plus errors."""
    measured = [
        row for row in rows if not row.get("warmup") and row.get("status") != "skip"
    ]
    failures = [row for row in rows if row.get("status") == "fail"]
    skips = [row for row in rows if row.get("status") == "skip"]
    groups: dict[tuple[Any, ...], list[JsonObject]] = {}
    for row in measured:
        groups.setdefault(group_key(row), []).append(row)

    single: list[JsonObject] = []
    aggregate: list[JsonObject] = []
    component: list[JsonObject] = []
    errors: list[str] = []
    for key, members in sorted(groups.items(), key=lambda item: str(item[0])):
        role = row_role(members[0])
        summary = summarize_group(key, members)
        if summary["fails"]:
            errors.append(
                f"{key[0]} {key[1]} {key[2]} {key[3]}B/{key[4]}B "
                f"streams={key[8]} role={role}: "
                f"{summary['fails']} failed measured run(s)"
            )
        if role == "aggregate":
            summary["aggregate_gib_s"] = summary["gib_s"]
            summary["makespan_ms"] = summary["median_ms"]
            summary["min_makespan_ms"] = summary["min_ms"]
            summary["max_makespan_ms"] = summary["max_ms"]
            summary["per_stream_bytes"] = members[0].get(
                "per_stream_bytes", key[3] // 4
            )
            aggregate.append(summary)
        elif role == "component":
            component.append(summary)
        else:
            single.append(summary)

    transport = {
        (
            row["adapter"],
            row["kind"],
            row["bytes"],
            row["chunk"],
            row["window"],
            row["slots"],
            row["prezero"],
            row["config"],
        ): row["gib_s"]
        for row in single
        if row["track"] == "transport"
    }
    for row in single:
        if row["track"] != "object":
            continue
        base = transport.get(
            (
                row["adapter"],
                row["kind"],
                row["bytes"],
                row["chunk"],
                row["window"],
                row["slots"],
                row["prezero"],
                row["config"],
            )
        )
        if not base or not row["fill_p50_ns"] or not row["validate_p50_ns"]:
            row["payload_bound"] = "N/A"
            continue
        fill_rate = row["chunk"] / (row["fill_p50_ns"] * 1e-9 * GIB)
        validate_rate = row["chunk"] / (row["validate_p50_ns"] * 1e-9 * GIB)
        row["payload_bound"] = (
            "yes" if min(fill_rate, validate_rate) < 3.0 * base else "no"
        )

    errors.extend(
        f"{row.get('adapter')} {row.get('kind')} {row.get('track')} "
        f"warmup failed: {row.get('error', 'failed')}"
        for row in failures
        if row.get("warmup")
    )
    return {
        "single": single,
        "aggregate": aggregate,
        "component": component,
        "errors": errors,
        "failures": failures,
        "skips": skips,
    }, errors


def _pair_cell(row: JsonObject) -> tuple[Any, ...] | None:
    """Return the pairing key for a comparable single-stream row, or None."""
    if row.get("warmup") or row.get("status") != "pass":
        return None
    if row_role(row) != "single":
        return None
    if row.get("adapter") not in ("mpmc", "iceoryx2"):
        return None
    # The physical ring capacity is adapter-specific: mpmc uses
    # max(2, nextpow2(window + 1)) slots while iceoryx2 may reserve a
    # different number. It is not a comparable cell attribute and must not
    # be part of the pairing key.
    return (
        row.get("kind"),
        row.get("track"),
        row.get("bytes"),
        row.get("chunk"),
        row.get("window", 0),
        bool(row.get("prezero", False)),
        row.get("rep", 0),
    )


def _paired_row(
    key: tuple[Any, ...], mpmc: JsonObject, iceoryx: JsonObject
) -> JsonObject | None:
    """Return one paired-delta row, or None when the two rows do not pair."""
    # The key already carries prezero; this is a defensive check so a
    # future key change cannot silently mix the matched-zero control with
    # an unmatched run.
    if bool(mpmc.get("prezero", False)) != bool(iceoryx.get("prezero", False)):
        return None
    # A pair is only comparable when both adapters received the same
    # deterministic payload stream. Compare numerically: C++ and Rust may
    # emit the same id with different zero padding.
    mpmc_stream = parse_stream_id(mpmc.get("stream_id"))
    iceoryx_stream = parse_stream_id(iceoryx.get("stream_id"))
    if mpmc_stream is None or iceoryx_stream is None:
        return None
    if mpmc_stream != iceoryx_stream:
        return None
    mpmc_ms = float(mpmc["completion_ns"]) / 1e6
    iceoryx_ms = float(iceoryx["completion_ns"]) / 1e6
    if mpmc_ms <= 0 or iceoryx_ms <= 0:
        return None
    return {
        "kind": key[0],
        "track": key[1],
        "bytes": key[2],
        "chunk": key[3],
        "window": key[4],
        "prezero": key[5],
        "rep": key[6],
        "slots_mpmc": mpmc.get("slots", 0),
        "slots_iceoryx2": iceoryx.get("slots", 0),
        "prezero_mpmc": bool(mpmc.get("prezero", False)),
        "prezero_iceoryx2": bool(iceoryx.get("prezero", False)),
        "config_mpmc": config_signature(mpmc),
        "config_iceoryx2": config_signature(iceoryx),
        "delta_ms": mpmc_ms - iceoryx_ms,
        "ratio": mpmc_ms / iceoryx_ms,
        "percent": (mpmc_ms - iceoryx_ms) / iceoryx_ms * 100.0,
        "mpmc_ms": mpmc_ms,
        "iceoryx_ms": iceoryx_ms,
    }


def pair_rows(rows: list[JsonObject]) -> list[JsonObject]:
    """Return paired mpmc-vs-iceoryx2 1P1C statistics."""
    cells: dict[tuple[Any, ...], dict[str, list[JsonObject]]] = {}
    for row in rows:
        key = _pair_cell(row)
        if key is not None:
            cells.setdefault(key, {}).setdefault(str(row["adapter"]), []).append(row)

    output: list[JsonObject] = []
    for key, adapters in sorted(cells.items(), key=lambda item: str(item[0])):
        mpmc_rows = adapters.get("mpmc", [])
        iceoryx_rows = adapters.get("iceoryx2", [])
        if len(mpmc_rows) != 1 or len(iceoryx_rows) != 1:
            continue
        paired = _paired_row(key, mpmc_rows[0], iceoryx_rows[0])
        if paired is not None:
            output.append(paired)
    return output


def bootstrap_ci(values: list[float]) -> tuple[float, float] | None:
    """Return the fixed-seed 95% bootstrap interval of the median, or None."""
    if len(values) < MIN_BOOTSTRAP_SAMPLES:
        return None
    # S311 is a false positive: this fixed-seed generator drives deterministic
    # statistical resampling for a benchmark report; it never produces tokens,
    # passwords, keys, or any other security-sensitive value.
    rng = random.Random(BOOTSTRAP_SEED)  # noqa: S311 - deterministic statistics
    medians = []
    count = len(values)
    for _ in range(BOOTSTRAP_ROUNDS):
        sample = [values[rng.randrange(count)] for _ in range(count)]
        medians.append(statistics.median(sample))
    medians.sort()
    low_index = int(0.025 * (len(medians) - 1))
    high_index = int(0.975 * (len(medians) - 1))
    return medians[low_index], medians[high_index]


def paired_summary(pairs: list[JsonObject]) -> list[JsonObject]:
    """Return one paired-delta statistics row per comparable configuration."""
    groups: dict[tuple[Any, ...], list[JsonObject]] = {}
    for pair in pairs:
        groups.setdefault(
            (
                pair["kind"],
                pair["track"],
                pair["bytes"],
                pair["chunk"],
                pair["window"],
                pair["prezero"],
                pair["config_mpmc"],
                pair["config_iceoryx2"],
            ),
            [],
        ).append(pair)
    output = []
    for key, members in sorted(groups.items(), key=lambda item: str(item[0])):
        deltas = [member["delta_ms"] for member in members]
        ratios = [member["ratio"] for member in members]
        percents = [member["percent"] for member in members]
        n = len(members)
        median_delta = median(deltas)
        median_percent = median(percents)
        delta_interval = bootstrap_ci(deltas)
        percent_interval = bootstrap_ci(percents)
        ci_low = delta_interval[0] if delta_interval else None
        ci_high = delta_interval[1] if delta_interval else None
        ci_low_percent = percent_interval[0] if percent_interval else None
        ci_high_percent = percent_interval[1] if percent_interval else None
        material = "no"
        if n < MIN_BOOTSTRAP_SAMPLES:
            reason = f"n<{MIN_BOOTSTRAP_SAMPLES}: no bootstrap CI"
        elif percent_interval is None:
            reason = "no bootstrap CI"
        elif (
            ci_low_percent is not None
            and ci_high_percent is not None
            and (ci_low_percent <= 0.0 <= ci_high_percent)
        ):
            reason = "95% CI of the paired percentage includes zero"
        elif median_percent is None or abs(median_percent) < MATERIAL_PERCENT:
            reason = "median paired percentage is below the 2% threshold"
        else:
            material = "yes"
            reason = "median paired percentage >=2% and 95% CI excludes zero"
        prezero_mpmc = members[0]["prezero_mpmc"]
        prezero_iceoryx = members[0]["prezero_iceoryx2"]
        if any(
            member["prezero_mpmc"] != prezero_mpmc
            or member["prezero_iceoryx2"] != prezero_iceoryx
            for member in members
        ):
            prezero_mpmc = "mixed"
            prezero_iceoryx = "mixed"
        slots_mpmc = members[0]["slots_mpmc"]
        slots_iceoryx = members[0]["slots_iceoryx2"]
        if any(
            member["slots_mpmc"] != slots_mpmc
            or member["slots_iceoryx2"] != slots_iceoryx
            for member in members
        ):
            slots_mpmc = "mixed"
            slots_iceoryx = "mixed"
        output.append(
            {
                "kind": key[0],
                "track": key[1],
                "bytes": key[2],
                "chunk": key[3],
                "window": key[4],
                "slots_mpmc": slots_mpmc,
                "slots_iceoryx2": slots_iceoryx,
                "prezero_mpmc": prezero_mpmc,
                "prezero_iceoryx2": prezero_iceoryx,
                "n": n,
                "median_delta_ms": median_delta,
                "min_delta_ms": min(deltas),
                "max_delta_ms": max(deltas),
                "median_ratio": median(ratios),
                "min_ratio": min(ratios),
                "max_ratio": max(ratios),
                "median_delta_percent": median_percent,
                "ci_low_ms": ci_low,
                "ci_high_ms": ci_high,
                "ci_low_percent": ci_low_percent,
                "ci_high_percent": ci_high_percent,
                "material": material,
                "reason": reason,
            }
        )
    return output


def expected_window(bytes_: int, chunk: int) -> int:
    """Return the credit window the harness derives for a byte/chunk geometry."""
    chunks = (bytes_ + chunk - 1) // chunk
    return min(8, max(2, chunks // 4), chunks)


def plan_key(row: JsonObject) -> tuple[Any, ...]:
    """Return the plan-cell key for a plan or result row."""
    return (
        row.get("adapter"),
        row.get("kind"),
        row.get("track"),
        row.get("bytes"),
        row.get("chunk"),
        row.get("rep", 0),
        int(row.get("streams", 1) or 1),
        bool(row.get("prezero", False)),
    )


def result_plan_key(row: JsonObject) -> tuple[Any, ...] | None:
    """Return the plan-cell key a measured result row satisfies, if any."""
    streams = int(row.get("streams", 1) or 1)
    if streams == 1:
        if row_role(row) != "single":
            return None
        bytes_ = row.get("bytes")
    else:
        # A four-stream plan cell is keyed by one object; its aggregate row
        # carries four objects and its component rows are not cells.
        if not row.get("aggregate", False):
            return None
        bytes_ = row.get("per_stream_bytes", row.get("bytes"))
    return (
        row.get("adapter"),
        row.get("kind"),
        row.get("track"),
        bytes_,
        row.get("chunk"),
        row.get("rep", 0),
        streams,
        bool(row.get("prezero", False)),
    )


FOUR_WARMUP_XOR = 0x5BD1E9955BD1E995


def _int_field(row: JsonObject, field: str) -> int | None:
    value = row.get(field)
    if value is None or isinstance(value, bool):
        return None
    try:
        return int(value)
    except (TypeError, ValueError, OverflowError):
        return None


def _row_flag_problem(row: JsonObject) -> str | None:
    """Return the error for an invalid role-flag row, or None when it is valid."""
    label = row.get("label", "<unlabelled>")
    for flag in ("aggregate", "component"):
        if flag in row and not isinstance(row[flag], bool):
            return f"{label}: {flag} is not boolean"
    if row.get("aggregate") and row.get("component"):
        return f"{label}: both aggregate and component flags are set"
    if "streams" in row:
        value = row["streams"]
        if not isinstance(value, int) or isinstance(value, bool):
            return f"{label}: streams is not an integer"
    return None


def _collect_components(
    rows: list[JsonObject],
) -> tuple[dict[str, list[JsonObject]], list[str]]:
    """Group component rows by label after rejecting invalid row flags."""
    components: dict[str, list[JsonObject]] = {}
    errors: list[str] = []
    for row in rows:
        if row.get("status") == "skip" and row.get("scope") == "adapter":
            continue
        problem = _row_flag_problem(row)
        if problem is not None:
            errors.append(problem)
            continue
        if row_role(row) != "component":
            continue
        label = row.get("label")
        if not isinstance(label, str):
            errors.append("component row has no string label")
            continue
        components.setdefault(label, []).append(row)
    return components, errors


def _aggregate_components(
    label: str, components: dict[str, list[JsonObject]]
) -> tuple[list[JsonObject] | None, list[str], list[str]]:
    """Match one aggregate label to exactly four single component rows.

    Returns (group, expected labels, errors). `group` is None when the rows
    cannot form a usable four-stream group.
    """
    prefix = f"{label}-s"
    expected = [f"{prefix}{index}" for index in range(FOUR_STREAMS)]
    related = sorted(key for key in components if key.startswith(prefix))
    if related != expected:
        return (
            None,
            expected,
            [f"{label}: aggregate components are {related}, expected {expected}"],
        )
    group: list[JsonObject] = []
    errors: list[str] = []
    for component_label in expected:
        values = components[component_label]
        if len(values) != 1:
            errors.append(
                f"{component_label}: {len(values)} component rows; expected exactly one"
            )
            break
        group.append(values[0])
    if len(group) != FOUR_STREAMS:
        return None, expected, errors
    return group, expected, errors


def _aggregate_metadata_errors(aggregate: JsonObject, label: str) -> list[str]:
    """Return errors in the aggregate row's own role and identity fields."""
    errors: list[str] = []
    if aggregate.get("status") not in ("pass", "fail"):
        errors.append(f"{label}: invalid aggregate status")
    if aggregate.get("component"):
        errors.append(f"{label}: aggregate is also marked component")
    if aggregate.get("run_id") != f"{label}-aggregate":
        errors.append(f"{label}: aggregate run_id does not match its label")
    if (
        aggregate.get("streams") != FOUR_STREAMS
        or aggregate.get("stream_count") != FOUR_STREAMS
    ):
        errors.append(f"{label}: aggregate is not a four-stream row")
    if aggregate.get("stream_index") is not None:
        errors.append(f"{label}: aggregate has a stream_index")
    if aggregate.get("warmup") not in (True, False):
        errors.append(f"{label}: aggregate warmup flag is not boolean")
    return errors


def _component_geometry(group: list[JsonObject]) -> tuple[int, int, int, int] | None:
    """Return (bytes, chunk, chunks, window) from the first component row."""
    cbytes = _int_field(group[0], "bytes")
    chunk = _int_field(group[0], "chunk")
    if cbytes is None or cbytes <= 0 or chunk is None or chunk <= 0:
        return None
    chunks = (cbytes + chunk - 1) // chunk
    return cbytes, chunk, chunks, expected_window(cbytes, chunk)


def _single_component_errors(
    label: str,
    aggregate: JsonObject,
    component: JsonObject,
    index: int,
    geometry: tuple[int, int, int, int],
) -> list[str]:
    """Return errors in one component row's identity and geometry fields."""
    cbytes, chunk, chunks, window = geometry
    errors: list[str] = []
    if component.get("stream_index") != index:
        errors.append(
            f"{label}: stream {index} reports "
            f"stream_index={component.get('stream_index')}"
        )
    if (
        component.get("aggregate") is not False
        or component.get("component") is not True
    ):
        errors.append(f"{label}: stream {index} does not have the component role")
    if (
        component.get("streams") != FOUR_STREAMS
        or component.get("stream_count") != FOUR_STREAMS
    ):
        errors.append(f"{label}: stream {index} is not four-stream")
    if component.get("warmup") != aggregate.get("warmup"):
        errors.append(f"{label}: stream {index} warmup flag differs")
    for field, expected_value in (
        ("adapter", aggregate.get("adapter")),
        ("kind", aggregate.get("kind")),
        ("track", aggregate.get("track")),
        ("chunk", chunk),
        ("chunks", chunks),
        ("window", window),
        ("prezero", aggregate.get("prezero")),
        ("rep", aggregate.get("rep")),
    ):
        if component.get(field) != expected_value:
            errors.append(
                f"{label}: stream {index} {field}="
                f"{component.get(field)!r} expected {expected_value!r}"
            )
    if _int_field(component, "bytes") != cbytes:
        errors.append(f"{label}: stream {index} byte count differs")
    component_slots = _int_field(component, "slots")
    if component_slots is None or component_slots <= 0:
        errors.append(f"{label}: stream {index} slots are invalid")
    return errors


def _component_identity_errors(
    label: str,
    aggregate: JsonObject,
    group: list[JsonObject],
    geometry: tuple[int, int, int, int],
) -> list[str]:
    """Return errors in every component row's identity and geometry fields."""
    errors: list[str] = []
    for index, component in enumerate(group):
        errors.extend(
            _single_component_errors(label, aggregate, component, index, geometry)
        )
    return errors


def _component_timing_errors(label: str, group: list[JsonObject]) -> list[str]:
    """Return errors in a component row's completion time consistency."""
    errors: list[str] = []
    for index, component in enumerate(group):
        c_start = _int_field(component, "started_ns")
        c_finish = _int_field(component, "finished_ns")
        c_completion = _int_field(component, "completion_ns")
        if (
            c_start is not None
            and c_finish is not None
            and c_completion is not None
            and c_completion != c_finish - c_start
        ):
            errors.append(
                f"{label}: stream {index} completion_ns is not finished_ns-started_ns"
            )
    return errors


def _aggregate_geometry_errors(
    label: str,
    aggregate: JsonObject,
    group: list[JsonObject],
    geometry: tuple[int, int, int, int],
) -> list[str]:
    """Return errors in the aggregate row's geometry and byte totals."""
    cbytes, chunk, chunks, window = geometry
    errors: list[str] = []
    if _int_field(aggregate, "bytes") != FOUR_STREAMS * cbytes:
        errors.append(f"{label}: aggregate bytes are not four objects")
    if aggregate.get("per_stream_bytes") not in (None, cbytes):
        errors.append(f"{label}: per_stream_bytes differs from components")
    if _int_field(aggregate, "chunk") != chunk:
        errors.append(f"{label}: aggregate chunk differs")
    if _int_field(aggregate, "chunks") != chunks:
        errors.append(f"{label}: aggregate chunks differ")
    if _int_field(aggregate, "window") != window:
        errors.append(f"{label}: aggregate window differs")
    slots = _int_field(aggregate, "slots")
    if slots is None or slots <= 0:
        errors.append(f"{label}: aggregate slots are invalid")
    if any(component.get("slots") != aggregate.get("slots") for component in group):
        errors.append(f"{label}: component slots differ from the aggregate")
    return errors


def _stream_id_errors(
    aggregate: JsonObject, label: str, group: list[JsonObject]
) -> list[str]:
    """Return errors in the aggregate/component deterministic stream ids."""
    errors: list[str] = []
    try:
        base = parse_stream_id(aggregate.get("stream_id"))
    except (TypeError, ValueError):
        base = None
    if base is None:
        return [f"{label}: aggregate stream_id is invalid"]
    warmup_xor = FOUR_WARMUP_XOR if aggregate.get("warmup") else 0
    for index, component in enumerate(group):
        raw = parse_stream_id(component.get("stream_id"))
        expected_id = (base + index) & 0xFFFFFFFFFFFFFFFF
        if expected_id == 0:
            expected_id = 1
        expected_id ^= warmup_xor
        if raw != expected_id:
            errors.append(
                f"{label}: stream {index} stream_id={raw} expected {expected_id}"
            )
    return errors


def _component_pass_timing(
    group: list[JsonObject],
) -> tuple[list[int], list[int]] | None:
    """Return component start/finish timestamps, or None when they are invalid."""
    starts = [_int_field(component, "started_ns") for component in group]
    finishes = [_int_field(component, "finished_ns") for component in group]
    if any(value is None or value <= 0 for value in starts + finishes):
        return None
    # The check above rejects None, so these filters drop nothing; they give
    # the comparisons and arithmetic a precise non-optional type.
    return (
        [value for value in starts if value is not None],
        [value for value in finishes if value is not None],
    )


def _component_duration_errors(
    label: str,
    group: list[JsonObject],
    starts: list[int],
    finishes: list[int],
) -> list[str]:
    """Return errors in each passing component's positive completion time."""
    errors: list[str] = []
    for index, component in enumerate(group):
        duration = _int_field(component, "completion_ns")
        if duration is None or duration <= 0:
            errors.append(f"{label}: stream {index} completion_ns is not positive")
        elif duration != finishes[index] - starts[index]:
            errors.append(
                f"{label}: stream {index} completion_ns is not finished_ns-started_ns"
            )
    return errors


def _aggregate_makespan_errors(
    aggregate: JsonObject,
    label: str,
    starts: list[int],
    finishes: list[int],
) -> list[str]:
    """Return errors in the aggregate's start, finish, skew, and makespan."""
    errors: list[str] = []
    started = min(starts)
    finished = max(finishes)
    completion = finished - started
    skew = max(starts) - min(starts)
    reported_skew = _int_field(aggregate, "start_skew_ns")
    if reported_skew is not None and reported_skew != skew:
        errors.append(f"{label}: aggregate start_skew_ns is inconsistent")
    if _int_field(aggregate, "started_ns") != started:
        errors.append(f"{label}: aggregate started_ns is not min(started_ns)")
    if _int_field(aggregate, "finished_ns") != finished:
        errors.append(f"{label}: aggregate finished_ns is not max(finished_ns)")
    if _int_field(aggregate, "completion_ns") != completion:
        errors.append(f"{label}: aggregate completion_ns is not makespan")
    return errors


def _aggregate_gib_errors(aggregate: JsonObject, label: str) -> list[str]:
    """Return errors in the aggregate's reported GiB/s."""
    aggregate_bytes = _int_field(aggregate, "bytes")
    completion = _int_field(aggregate, "completion_ns")
    if aggregate_bytes is None or aggregate_bytes <= 0 or not completion:
        return [f"{label}: aggregate bytes are invalid"]
    gib = aggregate_bytes / (completion * 1e-9 * GIB)
    reported = aggregate.get("gib_s")
    if (
        not isinstance(reported, (int, float))
        or isinstance(reported, bool)
        or not math.isfinite(reported)
        or abs(reported - gib) > max(1e-9, gib * 1e-6)
    ):
        return [f"{label}: aggregate GiB/s does not match its makespan"]
    return []


def _aggregate_pass_errors(
    aggregate: JsonObject, label: str, group: list[JsonObject]
) -> list[str]:
    """Return errors in a passing aggregate's component timing and throughput."""
    allowed = ("pass", "warmup") if aggregate.get("warmup") else ("pass",)
    if any(component.get("status") not in allowed for component in group):
        return [f"{label}: a passing aggregate has a non-passing component"]
    timing = _component_pass_timing(group)
    if timing is None:
        return [f"{label}: component timestamps are invalid"]
    starts, finishes = timing
    if any(finish <= start for start, finish in zip(starts, finishes, strict=True)):
        return [f"{label}: component finish is not after start"]
    errors = _component_duration_errors(label, group, starts, finishes)
    errors.extend(_aggregate_makespan_errors(aggregate, label, starts, finishes))
    errors.extend(_aggregate_gib_errors(aggregate, label))
    return errors


def four_stream_errors(rows: list[JsonObject]) -> list[str]:
    """Require every aggregate to match exactly four validated components."""
    components, errors = _collect_components(rows)
    used: set[str] = set()
    seen_aggregates: set[str] = set()
    aggregates = [row for row in rows if row_role(row) == "aggregate"]
    for aggregate in aggregates:
        label = aggregate.get("label")
        if not isinstance(label, str):
            errors.append("aggregate row has no string label")
            continue
        if label in seen_aggregates:
            errors.append(f"{label}: duplicate aggregate label")
            continue
        seen_aggregates.add(label)
        group, expected, group_errors = _aggregate_components(label, components)
        errors.extend(group_errors)
        if group is None:
            continue
        used.update(expected)
        errors.extend(_aggregate_metadata_errors(aggregate, label))
        geometry = _component_geometry(group)
        if geometry is None:
            errors.append(f"{label}: component bytes/chunk are invalid")
            continue
        errors.extend(_component_identity_errors(label, aggregate, group, geometry))
        errors.extend(_component_timing_errors(label, group))
        errors.extend(_aggregate_geometry_errors(label, aggregate, group, geometry))
        errors.extend(_stream_id_errors(aggregate, label, group))
        if aggregate.get("status") == "pass":
            errors.extend(_aggregate_pass_errors(aggregate, label, group))

    errors.extend(
        f"component {label} has no matching aggregate"
        for label in sorted(set(components) - used)
    )
    return errors


def _duplicate_plan_rows(plan_rows: list[JsonObject]) -> list[JsonObject]:
    """Return plan rows whose cell key appears more than once."""
    counts: dict[tuple[Any, ...], int] = {}
    for plan in plan_rows:
        key = plan_key(plan)
        counts[key] = counts.get(key, 0) + 1
    return [plan for plan in plan_rows if counts[plan_key(plan)] > 1]


def _measured_by_plan(
    measured: list[JsonObject],
) -> dict[tuple[Any, ...], list[JsonObject]]:
    """Group measured rows by the plan key they satisfy."""
    seen: dict[tuple[Any, ...], list[JsonObject]] = {}
    for row in measured:
        key = result_plan_key(row)
        if key is not None:
            seen.setdefault(key, []).append(row)
    return seen


def _geometry_matches(plan: JsonObject, row: JsonObject) -> bool:
    """Return True when the result geometry and prezero mode match the plan."""
    row_bytes = row.get("bytes")
    if int(row.get("streams", 1) or 1) != 1:
        row_bytes = row.get("per_stream_bytes", row_bytes)
    row_chunk = row.get("chunk")
    if row_bytes is None or row_chunk is None:
        return False
    try:
        window = expected_window(int(row_bytes), int(row_chunk))
    except (TypeError, ValueError):
        return False
    plan_window = plan.get("window")
    return not (
        row.get("window") != window
        or (plan_window is not None and plan_window != window)
        or bool(row.get("prezero", False)) != bool(plan.get("prezero", False))
    )


def _reconcile_plan_cell(
    key: tuple[Any, ...],
    plan: JsonObject,
    seen: dict[tuple[Any, ...], list[JsonObject]],
) -> tuple[str, object] | None:
    """Classify one planned cell against the measured results."""
    if key not in seen:
        return "missing", plan
    rows = seen[key]
    if len(rows) != 1:
        return "duplicates", len(rows)
    row = rows[0]
    if not _geometry_matches(plan, row):
        return "invalid", row
    expected = plan.get("status")
    actual = "pass" if row.get("status") == "pass" else "fail"
    if expected in ("pass", "fail") and expected != actual:
        return "mismatched", actual
    return None


def reconcile_plan(rows: list[JsonObject], plan_rows: list[JsonObject]) -> JsonObject:
    """Reconcile measured rows with the plan and report every discrepancy."""
    measured = [
        row for row in rows if not row.get("warmup") and row.get("status") != "skip"
    ]
    planned = {plan_key(row): row for row in plan_rows}
    duplicate_plan = (
        _duplicate_plan_rows(plan_rows) if len(planned) != len(plan_rows) else []
    )
    seen = _measured_by_plan(measured)
    missing: list[JsonObject] = []
    mismatched: list[tuple[JsonObject, object]] = []
    invalid: list[tuple[JsonObject, JsonObject]] = []
    duplicates: list[tuple[JsonObject, int]] = []
    for key, plan in planned.items():
        if plan.get("status") == "skip":
            continue
        result = _reconcile_plan_cell(key, plan, seen)
        if result is None:
            continue
        kind, payload = result
        if kind == "missing":
            missing.append(plan)
        elif kind == "duplicates":
            duplicates.append((plan, cast("int", payload)))
        elif kind == "invalid":
            invalid.append((plan, cast("JsonObject", payload)))
        else:
            mismatched.append((plan, payload))
    unplanned = [values[0] for key, values in seen.items() if key not in planned]
    skipped = [plan for plan in plan_rows if plan.get("status") == "skip"]
    return {
        "missing": missing,
        "mismatched": mismatched,
        "invalid": invalid,
        "duplicates": duplicates,
        "duplicate_plan": duplicate_plan,
        "unplanned": unplanned,
        "planned": plan_rows,
        "skipped": skipped,
    }


def write_csv(path: Path, fieldnames: list[str], rows: list[JsonObject]) -> None:
    """Write summary rows as a CSV with the requested field order."""
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames, extrasaction="ignore")
        writer.writeheader()
        for row in rows:
            writer.writerow({field: fmt(row.get(field)) for field in fieldnames})


def markdown_table(handle: TextIO, columns: list[str], rows: list[JsonObject]) -> None:
    """Write one Markdown table with escaped cell values."""
    handle.write("| " + " | ".join(columns) + " |\n")
    handle.write("|" + "---|" * len(columns) + "\n")
    for row in rows:
        values = []
        for column in columns:
            value = fmt(row.get(column))
            values.append(str(value).replace("|", "\\|"))
        handle.write("| " + " | ".join(values) + " |\n")


def _write_single_section(handle: TextIO, rows: list[JsonObject]) -> None:
    """Write the 1P1C single-stream table or its empty marker."""
    handle.write("## 1P1C single-stream\n\n")
    if not rows:
        handle.write("No single-stream measured rows.\n")
        return
    markdown_table(
        handle,
        [
            "adapter",
            "kind",
            "track",
            "bytes",
            "chunk",
            "window",
            "slots",
            "prezero",
            "reps",
            "fails",
            "median_ms",
            "gib_s",
            "server_cpu_ms",
            "server_rss_end_mib",
            "payload_bound",
            "config",
        ],
        rows,
    )


def _write_aggregate_section(handle: TextIO, rows: list[JsonObject]) -> None:
    """Write the four-stream aggregate table or its empty marker."""
    handle.write("\n## Four independent streams (aggregate)\n\n")
    handle.write(
        "Each row is four independent 1P1C streams started behind one "
        "barrier. `makespan_ms = max(finished_ns) - min(started_ns)`; "
        "`bytes` is four objects and `aggregate_gib_s` uses that "
        "makespan. `chunks`, `window`, and `slots` are per stream; "
        "`per_stream_*` repeats them explicitly. Component rows below are "
        "grouped by `stream_index` and are not a ranking.\n\n"
    )
    if not rows:
        handle.write("No four-stream aggregate rows.\n")
        return
    markdown_table(
        handle,
        [
            "adapter",
            "kind",
            "track",
            "bytes",
            "chunk",
            "window",
            "slots",
            "prezero",
            "reps",
            "fails",
            "makespan_ms",
            "aggregate_gib_s",
            "start_skew_ms",
            "max_start_skew_ms",
            "release_to_start_ms",
            "server_cpu_ms",
            "server_rss_end_mib",
            "config",
        ],
        rows,
    )


def _write_component_section(handle: TextIO, rows: list[JsonObject]) -> None:
    """Write the four-stream component table or its empty marker."""
    handle.write("\n## Four-stream per-stream components (not for ranking)\n\n")
    if not rows:
        handle.write("No four-stream component rows.\n")
        return
    markdown_table(
        handle,
        [
            "adapter",
            "kind",
            "track",
            "bytes",
            "chunk",
            "window",
            "slots",
            "streams",
            "stream_index",
            "reps",
            "fails",
            "median_ms",
            "gib_s",
            "config",
        ],
        rows,
    )


def _write_paired_section(handle: TextIO, rows: list[JsonObject]) -> None:
    """Write the paired mpmc-vs-iceoryx2 table or its empty marker."""
    handle.write("\n## Paired mpmc vs iceoryx2 (1P1C)\n\n")
    handle.write(
        "Delta is `mpmc_ms - iceoryx2_ms` (negative means mpmc finished "
        "sooner); ratio is `mpmc_ms / iceoryx2_ms` (below 1 means mpmc "
        "faster); percent is the per-pair relative effect. Pairs match "
        "kind/track/bytes/chunk/window/prezero/rep and stream id; physical "
        "ring slots are adapter-specific and are reported separately, "
        "never used to split a comparable cell. Bootstrap 95% intervals "
        "of the paired delta and paired percentage are shown only with "
        "n >= 11 and a fixed seed. `material` is `yes` only when the "
        "median paired percentage is at least 2% and its interval excludes "
        "zero; otherwise the row is provisional, not material.\n\n"
    )
    if not rows:
        handle.write("No matching paired cells.\n")
        return
    markdown_table(
        handle,
        [
            "kind",
            "track",
            "bytes",
            "chunk",
            "window",
            "slots_mpmc",
            "slots_iceoryx2",
            "n",
            "median_delta_ms",
            "median_ratio",
            "median_delta_percent",
            "ci_low_ms",
            "ci_high_ms",
            "ci_low_percent",
            "ci_high_percent",
            "material",
            "reason",
        ],
        rows,
    )


def _write_reconciliation(handle: TextIO, reconciliation: JsonObject) -> None:
    """Write the plan-reconciliation section of the Markdown summary."""
    handle.write("\n## Plan reconciliation\n\n")
    handle.write(
        f"Planned cells: {len(reconciliation['planned'])}; "
        f"skipped: {len(reconciliation['skipped'])}; "
        f"missing: {len(reconciliation['missing'])}; "
        f"status mismatches: {len(reconciliation['mismatched'])}; "
        f"unplanned measured rows: "
        f"{len(reconciliation['unplanned'])}.\n\n"
    )
    handle.writelines(
        f"- missing: {plan.get('cell_id', plan_key(plan))}\n"
        for plan in reconciliation["missing"]
    )
    handle.writelines(
        f"- plan/result mismatch: "
        f"{plan.get('cell_id', plan_key(plan))}: "
        f"plan={plan.get('status')} result={actual}\n"
        for plan, actual in reconciliation["mismatched"]
    )
    handle.writelines(
        f"- unplanned measured row: {row.get('run_id', result_plan_key(row))}\n"
        for row in reconciliation["unplanned"]
    )
    skipped_reasons: dict[str, int] = {}
    for plan in reconciliation["skipped"]:
        reason = str(plan.get("reason", "skipped"))
        skipped_reasons[reason] = skipped_reasons.get(reason, 0) + 1
    handle.writelines(
        f"- skipped {count} cell(s): {reason}\n"
        for reason, count in sorted(skipped_reasons.items())
    )


def write_markdown(
    path: Path,
    summary: JsonObject,
    paired: list[JsonObject],
    reconciliation: JsonObject | None,
) -> None:
    """Write the complete Markdown summary with its tables and errors."""
    with path.open("w", encoding="utf-8") as handle:
        handle.write("# Large-object comparison summary\n\n")
        handle.write(
            "GiB/s is derived from the median completion time, never by "
            "averaging per-run GiB/s. Failed measured runs are counted and "
            "kept; a failed row is never replaced. `N/A` means the harness "
            "did not report that metric, not zero.\n\n"
        )
        handle.write(
            "RSS: `producer_rss_peak_mib` and `consumer_rss_peak_mib` are "
            "lifetime high-water marks (`ru_maxrss`). "
            "`server_rss_end_mib` is a broker sample taken at the end of the "
            "run (macOS `phys_footprint`; Linux `VmRSS`, an end sample). They "
            "are different estimators and are named separately.\n\n"
        )
        _write_single_section(handle, summary["single"])
        _write_aggregate_section(handle, summary["aggregate"])
        _write_component_section(handle, summary["component"])
        _write_paired_section(handle, paired)
        if reconciliation is not None:
            _write_reconciliation(handle, reconciliation)
        if summary["errors"]:
            handle.write("\n## Failures and skips\n\n")
            for error in summary["errors"]:
                handle.write(f"- {error}\n")


@dataclass(frozen=True)
class SelfTestCell:
    """One synthetic row for the paired-cell regression check."""

    adapter: str
    slots: int
    prezero: bool
    rep: int
    ms: float
    window: int = 2


def _append_selftest_row(rows: list[JsonObject], cell: SelfTestCell) -> None:
    """Append one synthetic passing row for the paired-cell regression check."""
    rows.append(
        {
            "adapter": cell.adapter,
            "family": "shared-memory",
            "kind": "document",
            "track": "object",
            "bytes": 8388608,
            "chunk": 1048576,
            "chunks": 8,
            "window": cell.window,
            "slots": cell.slots,
            "prezero": cell.prezero,
            "rep": cell.rep,
            "stream_id": (
                f"0x{0x1000 + cell.rep:016x}"
                if cell.adapter == "iceoryx2"
                else f"0x{0x1000 + cell.rep:x}"
            ),
            "warmup": False,
            "status": "pass",
            "completion_ns": int(cell.ms * 1e6),
            "config": {
                "adapter_specific": cell.adapter,
                "service": f"service-{cell.rep}",
                "ack_service": f"ack-service-{cell.rep}",
            },
        }
    )


def _selftest_pairs_errors() -> list[str]:
    """Return paired-cell regression failures for slots, prezero, and the CI."""
    rows: list[JsonObject] = []
    for rep in range(SELFTEST_REPS):
        _append_selftest_row(
            rows,
            SelfTestCell(
                "mpmc",
                SELFTEST_MPMC_SLOTS,
                prezero=False,
                rep=rep,
                ms=100.0 + rep * 0.1,
            ),
        )
        _append_selftest_row(
            rows,
            SelfTestCell(
                "iceoryx2",
                SELFTEST_ICEORYX_SLOTS,
                prezero=False,
                rep=rep,
                ms=110.0 + rep * 0.1,
            ),
        )
    for rep in range(SELFTEST_REPS):
        _append_selftest_row(
            rows,
            SelfTestCell(
                "mpmc",
                SELFTEST_MPMC_SLOTS,
                prezero=True,
                rep=rep,
                ms=300.0,
                window=4,
            ),
        )
        _append_selftest_row(
            rows,
            SelfTestCell(
                "iceoryx2",
                SELFTEST_ICEORYX_SLOTS,
                prezero=False,
                rep=rep,
                ms=310.0,
                window=4,
            ),
        )

    pairs = pair_rows(rows)
    stats = paired_summary(pairs)
    errors: list[str] = []
    if len(pairs) != SELFTEST_REPS:
        errors.append(f"expected {SELFTEST_REPS} pairs, got {len(pairs)}")
    if len(stats) != 1:
        errors.append(f"expected 1 paired group, got {len(stats)}")
        return errors
    group = stats[0]
    if (
        group["n"] != SELFTEST_REPS
        or group["slots_mpmc"] != SELFTEST_MPMC_SLOTS
        or group["slots_iceoryx2"] != SELFTEST_ICEORYX_SLOTS
    ):
        errors.append(f"wrong paired group: {group}")
    if group["prezero_mpmc"] is not False:
        errors.append("paired group mixed prezero modes")
    if (
        group["ci_low_ms"] is None
        or group["ci_high_ms"] is None
        or group["ci_low_percent"] is None
        or group["ci_high_percent"] is None
    ):
        errors.append(f"n={SELFTEST_REPS} did not produce a bootstrap CI")
    return errors


def _selftest_reconcile_errors() -> list[str]:
    """Return plan-reconciliation failures for duplicate and wrong-window rows."""
    plan_row: JsonObject = {
        "adapter": "mpmc",
        "kind": "document",
        "track": "object",
        "bytes": 8388608,
        "chunk": 1048576,
        "window": 2,
        "prezero": False,
        "rep": 0,
        "streams": 1,
        "status": "pass",
    }
    result_row: JsonObject = {
        "adapter": "mpmc",
        "family": "shared-memory",
        "kind": "document",
        "track": "object",
        "bytes": 8388608,
        "chunk": 1048576,
        "window": 2,
        "prezero": False,
        "rep": 0,
        "streams": 1,
        "aggregate": False,
        "component": False,
        "status": "pass",
        "warmup": False,
        "completion_ns": 1000000,
    }
    errors: list[str] = []
    duplicate = reconcile_plan([result_row, result_row], [plan_row])
    if len(duplicate["duplicates"]) != 1:
        errors.append("duplicate measured result was accepted")
    wrong_window = dict(result_row)
    wrong_window["window"] = 4
    invalid = reconcile_plan([wrong_window], [plan_row])
    if len(invalid["invalid"]) != 1:
        errors.append("wrong-window result was accepted")
    return errors


def _four_stream_fixture() -> tuple[JsonObject, list[JsonObject]]:
    """Return the valid aggregate and component rows for the four-stream check."""
    base_id = 0x2000
    aggregate: JsonObject = {
        "schema": "large_compare/1",
        "run_id": "synthetic-four-aggregate",
        "label": "synthetic-four",
        "adapter": "mpmc",
        "kind": "document",
        "track": "object",
        "prezero": False,
        "bytes": 4 * 8388608,
        "per_stream_bytes": 8388608,
        "chunk": 1048576,
        "chunks": 8,
        "window": 2,
        "slots": 4,
        "streams": 4,
        "stream_count": 4,
        "stream_index": None,
        "aggregate": True,
        "component": False,
        "status": "pass",
        "warmup": False,
        "started_ns": 1000,
        "finished_ns": 3003,
        "completion_ns": 2003,
        "gib_s": (4 * 8388608) / (2003 * 1e-9 * GIB),
        "rep": 0,
        "stream_id": f"0x{base_id:016x}",
    }
    components: list[JsonObject] = [
        {
            "schema": "large_compare/1",
            "label": f"synthetic-four-s{index}",
            "adapter": "mpmc",
            "kind": "document",
            "track": "object",
            "prezero": False,
            "bytes": 8388608,
            "chunk": 1048576,
            "chunks": 8,
            "window": 2,
            "slots": 4,
            "streams": 4,
            "stream_count": 4,
            "stream_index": index,
            "aggregate": False,
            "component": True,
            "status": "pass",
            "warmup": False,
            "started_ns": 1000 + index,
            "finished_ns": 3000 + index,
            "completion_ns": 2000,
            "stream_id": f"0x{base_id + index:016x}",
            "rep": 0,
        }
        for index in range(FOUR_STREAMS)
    ]
    return aggregate, components


def _selftest_four_errors() -> list[str]:
    """Return four-stream validation failures for each tampered fixture case."""
    aggregate, components = _four_stream_fixture()
    valid_four = [aggregate, *components]
    errors: list[str] = []
    if four_stream_errors(valid_four):
        errors.append(
            f"valid four-stream group rejected: {four_stream_errors(valid_four)}"
        )
    for name, changed in (
        ("missing component", valid_four[:-1]),
        ("wrong aggregate bytes", [dict(aggregate, bytes=1), *components]),
        (
            "negative completion",
            [dict(aggregate, completion_ns=-1), *components],
        ),
        ("invalid seed", [dict(aggregate, stream_id="0x1"), *components]),
        ("invalid aggregate bytes", [dict(aggregate, bytes=None), *components]),
        (
            "orphan component",
            [
                aggregate,
                *components,
                {
                    "label": "orphan-component",
                    "adapter": "mpmc",
                    "kind": "document",
                    "track": "object",
                    "streams": 4,
                    "status": "pass",
                },
            ],
        ),
    ):
        if not four_stream_errors(changed):
            errors.append(f"four-stream {name} was accepted")
    return errors


def summarizer_selftest() -> int:
    """Run the paired-cell, reconciliation, and four-stream regression checks.

    mpmc and iceoryx2 reserve different physical slot counts for the same
    credit window. The pair must still form, and a cell whose two rows carry
    different prezero modes must not pair. Returns 0 when every check passes.
    """
    errors = [
        *_selftest_pairs_errors(),
        *_selftest_reconcile_errors(),
        *_selftest_four_errors(),
    ]
    if errors:
        for error in errors:
            print(f"selftest: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        f"summarizer selftest: ok; paired group n={SELFTEST_REPS} with slots "
        f"{SELFTEST_MPMC_SLOTS} vs {SELFTEST_ICEORYX_SLOTS}, "
        "unpadded stream id paired, prezero-mismatch excluded, duplicate and "
        "wrong-window results rejected, four-stream tampering rejected"
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    """Return the summarizer's argument parser."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", type=Path, nargs="?")
    parser.add_argument("--csv", type=Path, default=None)
    parser.add_argument("--md", type=Path, default=None)
    parser.add_argument("--paired-csv", type=Path, default=None)
    parser.add_argument("--plan", type=Path, default=None)
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the paired-cell regression check and exit",
    )
    return parser


def load_plan(args: argparse.Namespace) -> list[JsonObject] | None:
    """Load the explicit plan or the sibling plan.jsonl, when present."""
    plan_path = args.plan
    if plan_path is None:
        candidate = Path(args.jsonl).parent / "plan.jsonl"
        plan_path = candidate if candidate.exists() else None
    if plan_path is None:
        return None
    return load(Path(plan_path))


def append_reconciliation_errors(errors: list[str], reconciliation: JsonObject) -> None:
    """Append one error message per plan-reconciliation discrepancy."""
    errors.extend(
        f"missing planned cell: {plan.get('cell_id', plan_key(plan))}"
        for plan in reconciliation["missing"]
    )
    errors.extend(
        f"plan/result mismatch: "
        f"{plan.get('cell_id', plan_key(plan))}: "
        f"plan={plan.get('status')} result={actual}"
        for plan, actual in reconciliation["mismatched"]
    )
    errors.extend(
        f"duplicate measured rows for planned cell "
        f"{plan.get('cell_id', plan_key(plan))}: {count}"
        for plan, count in reconciliation["duplicates"]
    )
    errors.extend(
        f"result geometry/configuration mismatch for planned cell "
        f"{plan.get('cell_id', plan_key(plan))}: "
        f"window={row.get('window')} prezero={row.get('prezero')}"
        for plan, row in reconciliation["invalid"]
    )
    errors.extend(
        f"duplicate plan entry: {plan.get('cell_id', plan_key(plan))}"
        for plan in reconciliation["duplicate_plan"]
    )
    if reconciliation["unplanned"]:
        errors.append(
            f"{len(reconciliation['unplanned'])} measured row(s) have no plan entry"
        )
    skipped_count = len(reconciliation["skipped"])
    if skipped_count:
        errors.append(f"{skipped_count} planned cell(s) skipped")


def write_outputs(
    args: argparse.Namespace,
    summary: JsonObject,
    paired: list[JsonObject],
    reconciliation: JsonObject | None,
) -> None:
    """Write the requested CSV, paired, Markdown, or stdout artifacts."""
    if args.csv:
        write_csv(args.csv, FIELDS, summary["single"])
        write_csv(
            args.csv.with_name("summary-four-stream.csv"),
            AGGREGATE_FIELDS,
            summary["aggregate"],
        )
        write_csv(
            args.csv.with_name("summary-four-stream-components.csv"),
            COMPONENT_FIELDS,
            summary["component"],
        )
    paired_path = args.paired_csv
    if paired_path is None and args.md is not None:
        paired_path = args.md.parent / "paired.csv"
    if paired_path is not None:
        write_csv(paired_path, PAIRED_FIELDS, paired)
    if args.md:
        write_markdown(args.md, summary, paired, reconciliation)
    if not args.csv and not args.md:
        writer = csv.DictWriter(sys.stdout, fieldnames=FIELDS)
        writer.writeheader()
        for row in summary["single"]:
            writer.writerow({field: fmt(row.get(field)) for field in FIELDS})


def main() -> int:
    """Summarize the input JSONL, reconcile its plan, and write artifacts."""
    parser = build_parser()
    args = parser.parse_args()
    if args.selftest:
        return summarizer_selftest()
    if args.jsonl is None:
        parser.error("jsonl is required unless --selftest is used")
    rows = load(args.jsonl)
    plan_rows = load_plan(args)

    structure_errors = four_stream_errors(rows)
    if structure_errors:
        for error in structure_errors:
            print(error, file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    summary, errors = summarize(rows)
    paired = paired_summary(pair_rows(rows))
    reconciliation = reconcile_plan(rows, plan_rows) if plan_rows is not None else None
    if reconciliation is not None:
        append_reconciliation_errors(errors, reconciliation)
    elif summary["skips"]:
        errors.append(f"{len(summary['skips'])} row(s) skipped")

    write_outputs(args, summary, paired, reconciliation)
    for error in errors:
        print(error, file=sys.stderr)  # noqa: T201 - CLI output
    if not summary["single"] and not summary["aggregate"]:
        print("no passing measured rows", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
