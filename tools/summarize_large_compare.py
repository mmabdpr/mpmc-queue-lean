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
import io
import json
import math
import random
import runpy
import statistics
import sys
import tempfile
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, Any, TextIO, TypeAlias, cast

if TYPE_CHECKING:
    from collections.abc import Callable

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
        median_percent = cast("float", median(percents))
        material = "no"
        if n < MIN_BOOTSTRAP_SAMPLES:
            reason = f"n<{MIN_BOOTSTRAP_SAMPLES}: no bootstrap CI"
            ci_low = ci_high = None
            ci_low_percent = ci_high_percent = None
        else:
            # n >= MIN_BOOTSTRAP_SAMPLES makes both bootstrap intervals exist.
            delta_low, delta_high = cast("tuple[float, float]", bootstrap_ci(deltas))
            percent_low, percent_high = cast(
                "tuple[float, float]", bootstrap_ci(percents)
            )
            ci_low, ci_high = delta_low, delta_high
            ci_low_percent, ci_high_percent = percent_low, percent_high
            if ci_low_percent <= 0.0 <= ci_high_percent:
                reason = "95% CI of the paired percentage includes zero"
            elif abs(median_percent) < MATERIAL_PERCENT:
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
    base = parse_stream_id(aggregate.get("stream_id"))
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
    # The check above rejects None, so these casts keep the comparisons and
    # arithmetic precise without an unreachable list filter.
    return cast("list[int]", starts), cast("list[int]", finishes)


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


SELFTEST_JSON_BYTES = 1 << 20
SELFTEST_JSON_CHUNK = 1 << 19
SELFTEST_COMPLETION_NS = 2_000_000
SELFTEST_WARMUP_XOR = FOUR_WARMUP_XOR
SELFTEST_PAIR_SAMPLES = 12
SELFTEST_PERCENT_LIMIT = 2.0
SELFTEST_TWO = 2
SELFTEST_THREE = 3
SELFTEST_FOUR = 4
SELFTEST_SEVEN = 7
SELFTEST_EIGHT = 8
SELFTEST_TWELVE = 12
SELFTEST_TOLERANCE = 1e-9
SELFTEST_MEDIAN = 2.0
SELFTEST_FILTERED_MEDIAN = 4.5
SELFTEST_STREAM_ID = 5
SELFTEST_STREAM_ID_HEX = 16
SELFTEST_PER_STREAM_BYTES = 123


def _expect(failures: list[str], *, condition: bool, message: str) -> None:
    """Record one failed self-test expectation."""
    if not condition:
        failures.append(message)


def _invoke(action: Callable[[], object]) -> tuple[int, str, str]:
    """Run one CLI action and capture its status and output."""
    out = io.StringIO()
    err = io.StringIO()
    status = 0
    with redirect_stdout(out), redirect_stderr(err):
        try:
            result = action()
        except SystemExit as error:
            status = error.code if isinstance(error.code, int) else 1
        else:
            status = result if isinstance(result, int) else 0
    return status, out.getvalue(), err.getvalue()


def _pass_row(**overrides: object) -> JsonObject:
    """Return one synthetic passing single-stream row."""
    row: JsonObject = {
        "adapter": "mpmc",
        "family": "shared-memory",
        "kind": "document",
        "track": "object",
        "bytes": SELFTEST_JSON_BYTES,
        "chunk": SELFTEST_JSON_CHUNK,
        "chunks": 2,
        "window": 2,
        "slots": 4,
        "prezero": False,
        "streams": 1,
        "warmup": False,
        "status": "pass",
        "completion_ns": SELFTEST_COMPLETION_NS,
        "config": {"adapter_specific": "mpmc", "service": "volatile"},
    }
    row.update(overrides)
    return row


def _plan_row(rep: int, *, status: str = "pass", **overrides: object) -> JsonObject:
    """Return one synthetic plan row."""
    row: JsonObject = {
        "adapter": "mpmc",
        "kind": "document",
        "track": "object",
        "bytes": SELFTEST_JSON_BYTES,
        "chunk": SELFTEST_JSON_CHUNK,
        "window": 2,
        "prezero": False,
        "rep": rep,
        "streams": 1,
        "status": status,
        "cell_id": f"selftest-cell-{rep}",
    }
    row.update(overrides)
    return row


def _pair_fixture(
    mpmc_ms: float,
    iceoryx_ms: float,
    *,
    prezero: bool = False,
    slots_mpmc: int = 4,
    slots_iceoryx: int = 3,
) -> JsonObject:
    """Return one synthetic paired-delta row."""
    return {
        "kind": "document",
        "track": "object",
        "bytes": SELFTEST_JSON_BYTES,
        "chunk": SELFTEST_JSON_CHUNK,
        "window": 2,
        "prezero": prezero,
        "rep": 0,
        "slots_mpmc": slots_mpmc,
        "slots_iceoryx2": slots_iceoryx,
        "prezero_mpmc": prezero,
        "prezero_iceoryx2": prezero,
        "config_mpmc": "mpmc-config",
        "config_iceoryx2": "iceoryx-config",
        "delta_ms": mpmc_ms - iceoryx_ms,
        "ratio": mpmc_ms / iceoryx_ms,
        "percent": (mpmc_ms - iceoryx_ms) / iceoryx_ms * 100.0,
    }


def _selftest_primitives() -> list[str]:
    """Return failures of the primitive parsing and classification helpers."""
    failures: list[str] = []
    _expect(failures, condition=median([]) is None, message="median([]) is not None")
    _expect(
        failures,
        condition=median([1.0, 3.0, 2.0]) == SELFTEST_MEDIAN,
        message="median did not return the middle value",
    )
    _expect(
        failures,
        condition=median_or_none([0, 0, 0]) is None,
        message="median_or_none kept only zero values",
    )
    _expect(
        failures,
        condition=median_or_none([0, 5, 4]) == SELFTEST_FILTERED_MEDIAN,
        message="median_or_none did not drop zeros",
    )
    _expect(failures, condition=fmt(None) == "N/A", message="fmt(None) is not N/A")
    _expect(
        failures,
        condition=fmt(1.23456) == "1.235",
        message="fmt did not round a float",
    )
    _expect(failures, condition=fmt(7) == "7", message="fmt did not stringify an int")
    _expect(
        failures,
        condition=parse_stream_id(5) == SELFTEST_STREAM_ID,
        message="parse_stream_id rejected an int",
    )
    _expect(
        failures,
        condition=parse_stream_id("0x10") == SELFTEST_STREAM_ID_HEX,
        message="parse_stream_id rejected a numeric string",
    )
    _expect(
        failures,
        condition=parse_stream_id("nope") is None,
        message="parse_stream_id accepted a non-numeric string",
    )
    _expect(
        failures,
        condition=parse_stream_id(1.5) is None,
        message="parse_stream_id accepted a non-int value",
    )
    signature = config_signature(
        {"config": {"service": "volatile", "slots": 4, "data_key": "x"}}
    )
    _expect(
        failures,
        condition=signature == '{"slots":4}',
        message=f"config_signature kept volatile keys: {signature}",
    )
    _expect(
        failures,
        condition=config_signature({"config": []}) == "",
        message="config_signature accepted a non-object config",
    )
    key = group_key({"adapter": "mpmc"})
    _expect(
        failures,
        condition=key
        == ("mpmc", None, None, None, None, 0, 0, False, 1, False, False, "", 0),
        message=f"group_key defaults changed: {key}",
    )
    _expect(
        failures,
        condition=row_role({"aggregate": True}) == "aggregate",
        message="row_role did not identify an aggregate",
    )
    _expect(
        failures,
        condition=row_role({"streams": "four"}) == "single",
        message="row_role accepted a non-integer stream count",
    )
    _expect(
        failures,
        condition=row_role({"streams": float("inf")}) == "single",
        message="row_role accepted an infinite stream count",
    )
    _expect(
        failures,
        condition=row_role({"streams": FOUR_STREAMS}) == "component",
        message="row_role did not identify a component by stream count",
    )
    _expect(
        failures,
        condition=row_role({"component": True}) == "component",
        message="row_role did not identify a component by flag",
    )
    _expect(
        failures,
        condition=row_role({"streams": 1}) == "single",
        message="row_role did not identify a single row",
    )
    _expect(
        failures,
        condition=expected_window(4, 1) == SELFTEST_TWO,
        message="expected_window did not clamp small chunk counts",
    )
    _expect(
        failures,
        condition=expected_window(64, 1) == SELFTEST_EIGHT,
        message="expected_window did not clamp large chunk counts",
    )
    _expect(
        failures,
        condition=expected_window(1, 1) == 1,
        message="expected_window did not clamp to the chunk count",
    )
    _expect(
        failures,
        condition=plan_key({"adapter": "a"})[0] == "a",
        message="plan_key lost the adapter",
    )
    single_key = result_plan_key(_pass_row())
    _expect(
        failures,
        condition=single_key is not None and single_key[0] == "mpmc",
        message="result_plan_key rejected a single row",
    )
    _expect(
        failures,
        condition=result_plan_key(_pass_row(aggregate=True)) is None,
        message="result_plan_key accepted a single-stream aggregate",
    )
    _expect(
        failures,
        condition=result_plan_key(_pass_row(streams=4, component=True)) is None,
        message="result_plan_key accepted a four-stream component",
    )
    aggregate_key = result_plan_key(
        _pass_row(streams=4, aggregate=True, per_stream_bytes=123)
    )
    _expect(
        failures,
        condition=aggregate_key is not None
        and aggregate_key[3] == SELFTEST_PER_STREAM_BYTES,
        message="result_plan_key ignored per_stream_bytes",
    )
    fallback_key = result_plan_key(_pass_row(streams=4, aggregate=True))
    _expect(
        failures,
        condition=fallback_key is not None and fallback_key[3] == SELFTEST_JSON_BYTES,
        message="result_plan_key did not fall back to bytes",
    )
    _expect(
        failures,
        condition=_int_field({"value": None}, "value") is None,
        message="_int_field accepted None",
    )
    _expect(
        failures,
        condition=_int_field({"value": True}, "value") is None,
        message="_int_field accepted a bool",
    )
    _expect(
        failures,
        condition=_int_field({"value": "12"}, "value") == SELFTEST_TWELVE,
        message="_int_field rejected a numeric string",
    )
    _expect(
        failures,
        condition=_int_field({"value": 3.9}, "value") == SELFTEST_THREE,
        message="_int_field did not truncate a float",
    )
    bad_values: tuple[object, ...] = ("nope", {}, float("inf"))
    for bad in bad_values:
        _expect(
            failures,
            condition=_int_field({"value": bad}, "value") is None,
            message=f"_int_field accepted {bad!r}",
        )
    return failures


def _selftest_loading(root: Path) -> list[str]:
    """Return failures of the JSONL loader's success and rejection paths."""
    failures: list[str] = []
    good = root / "good.jsonl"
    good.write_text('\n{"a": 1}\n\n{"b": 2}\n', encoding="utf-8")
    _expect(
        failures,
        condition=load(good) == [{"a": 1}, {"b": 2}],
        message="load did not read the valid rows",
    )
    for name, text in (
        ("syntax", "{not json}\n"),
        ("constant", "NaN\n"),
        ("shape", "[1, 2]\n"),
    ):
        path = root / f"{name}.jsonl"
        path.write_text(text, encoding="utf-8")
        message = ""
        try:
            load(path)
        except SystemExit as error:
            message = str(error)
        _expect(
            failures,
            condition=str(path) in message,
            message=f"load accepted the {name} fixture: {message}",
        )
    empty = root / "empty.jsonl"
    empty.write_text("\n\n", encoding="utf-8")
    _expect(failures, condition=load(empty) == [], message="load read blank rows")
    return failures


def _selftest_summarize_groups() -> list[str]:
    """Return failures of grouping, role classification, and payload bounds."""
    failures: list[str] = []
    transport = _pass_row(
        track="transport",
        producer_cpu_ns=1_000_000,
        consumer_cpu_ns=2_000_000,
        server_cpu_ns=3_000_000,
        producer_rss_bytes=1 << 20,
        consumer_rss_bytes=2 << 20,
        server_rss_bytes=3 << 20,
        fill_p50_ns=10,
        validate_p50_ns=20,
        latency_p50_ns=30,
        start_skew_ns=40,
        started_ns=2000,
        barrier_go_ns=1000,
    )
    transport_second = _pass_row(
        track="transport",
        completion_ns=4_000_000,
        started_ns=500,
        barrier_go_ns=1000,
    )
    base_two = _pass_row(track="transport", bytes=2 * SELFTEST_JSON_BYTES)
    base_three = _pass_row(track="transport", bytes=3 * SELFTEST_JSON_BYTES)
    base_four = _pass_row(track="transport", bytes=4 * SELFTEST_JSON_BYTES)
    base_five = _pass_row(track="transport", bytes=5 * SELFTEST_JSON_BYTES)
    object_yes = _pass_row(
        bytes=SELFTEST_JSON_BYTES,
        fill_p50_ns=1_000_000_000,
        validate_p50_ns=1_000_000_000,
    )
    object_no = _pass_row(
        bytes=2 * SELFTEST_JSON_BYTES,
        fill_p50_ns=1,
        validate_p50_ns=1,
    )
    object_no_base = _pass_row(bytes=3 * SELFTEST_JSON_BYTES)
    object_no_fill = _pass_row(bytes=4 * SELFTEST_JSON_BYTES, fill_p50_ns=0)
    object_no_validate = _pass_row(bytes=5 * SELFTEST_JSON_BYTES, fill_p50_ns=10)
    aggregate = _pass_row(
        bytes=4 * SELFTEST_JSON_BYTES,
        chunks=8,
        streams=FOUR_STREAMS,
        aggregate=True,
        per_stream_bytes=SELFTEST_JSON_BYTES,
        stream_index=None,
    )
    component = _pass_row(
        streams=FOUR_STREAMS,
        component=True,
        stream_index=1,
    )
    mixed_pass = _pass_row(bytes=6 * SELFTEST_JSON_BYTES)
    mixed_fail = _pass_row(bytes=6 * SELFTEST_JSON_BYTES, status="fail")
    all_fail = _pass_row(bytes=7 * SELFTEST_JSON_BYTES, status="fail")
    warmup_fail = _pass_row(
        bytes=8 * SELFTEST_JSON_BYTES,
        status="fail",
        warmup=True,
        error="warmup exploded",
    )
    skip = _pass_row(bytes=9 * SELFTEST_JSON_BYTES, status="skip", scope="adapter")
    rows = [
        transport,
        transport_second,
        base_two,
        base_three,
        base_four,
        base_five,
        object_yes,
        object_no,
        object_no_base,
        object_no_fill,
        object_no_validate,
        aggregate,
        component,
        mixed_pass,
        mixed_fail,
        all_fail,
        warmup_fail,
        skip,
    ]
    summary, errors = summarize(rows)
    _expect(
        failures,
        condition=len(summary["single"]) == SELFTEST_TWELVE,
        message="wrong single count",
    )
    _expect(
        failures,
        condition=len(summary["aggregate"]) == 1,
        message="wrong aggregate count",
    )
    _expect(
        failures,
        condition=len(summary["component"]) == 1,
        message="wrong component count",
    )
    _expect(
        failures,
        condition=errors == summary["errors"],
        message="summarize returned inconsistent errors",
    )
    _expect(
        failures,
        condition=sum("failed measured run" in error for error in errors)
        == SELFTEST_TWO,
        message=f"wrong failure errors: {errors}",
    )
    _expect(
        failures,
        condition=any("warmup failed" in error for error in errors),
        message="warmup failure was not reported",
    )
    _expect(
        failures,
        condition=len(summary["failures"]) == SELFTEST_THREE,
        message="wrong failures",
    )
    _expect(failures, condition=len(summary["skips"]) == 1, message="wrong skips")
    bounds = {
        row["bytes"]: row["payload_bound"]
        for row in summary["single"]
        if row["track"] == "object"
    }
    _expect(
        failures,
        condition=bounds[SELFTEST_JSON_BYTES] == "yes",
        message=f"payload_bound yes missing: {bounds}",
    )
    _expect(
        failures,
        condition=bounds[2 * SELFTEST_JSON_BYTES] == "no",
        message=f"payload_bound no missing: {bounds}",
    )
    for missing in (3, 4, 5):
        _expect(
            failures,
            condition=bounds[missing * SELFTEST_JSON_BYTES] == "N/A",
            message=f"payload_bound N/A missing for {missing}: {bounds}",
        )
    aggregate_summary = summary["aggregate"][0]
    _expect(
        failures,
        condition=aggregate_summary["makespan_ms"] == aggregate_summary["median_ms"],
        message="aggregate makespan was not derived from the median",
    )
    _expect(
        failures,
        condition=aggregate_summary["aggregate_gib_s"] is not None,
        message="aggregate GiB/s was not computed",
    )
    all_fail_summary = next(
        row for row in summary["single"] if row["bytes"] == 7 * SELFTEST_JSON_BYTES
    )
    _expect(
        failures,
        condition=all_fail_summary["median_ms"] is None,
        message="an all-failed group reported a median",
    )
    _expect(
        failures,
        condition=all_fail_summary["max_start_skew_ms"] is None,
        message="an all-failed group reported a skew",
    )
    return failures


def _selftest_pairing_math() -> list[str]:
    """Return failures of the pairing keys, deltas, and bootstrap interval."""
    failures: list[str] = []
    base = _pass_row(stream_id="0x10")
    _expect(
        failures,
        condition=_pair_cell(_pass_row(warmup=True)) is None,
        message="a warmup row was paired",
    )
    _expect(
        failures,
        condition=_pair_cell(_pass_row(status="fail")) is None,
        message="a failed row was paired",
    )
    _expect(
        failures,
        condition=_pair_cell(_pass_row(component=True, streams=4)) is None,
        message="a component row was paired",
    )
    _expect(
        failures,
        condition=_pair_cell(_pass_row(adapter="redis")) is None,
        message="a brokered adapter was paired",
    )
    pair_key = _pair_cell(base)
    _expect(
        failures,
        condition=pair_key is not None,
        message="a single row was not paired",
    )
    key = cast("tuple[Any, ...]", pair_key)
    mpmc = _pass_row(stream_id="0x10", completion_ns=100_000_000, config={"a": 1})
    iceoryx = _pass_row(
        adapter="iceoryx2",
        stream_id="0x0000000000000010",
        completion_ns=110_000_000,
        config={"a": 1},
    )
    paired = _paired_row(
        (
            "document",
            "object",
            SELFTEST_JSON_BYTES,
            SELFTEST_JSON_CHUNK,
            2,
            False,
            0,
        ),
        mpmc,
        iceoryx,
    )
    _expect(failures, condition=paired is not None, message="a valid pair was rejected")
    paired_row = cast("JsonObject", paired)
    _expect(
        failures,
        condition=abs(paired_row["delta_ms"] + 10.0) < SELFTEST_TOLERANCE,
        message="the paired delta is wrong",
    )
    _expect(
        failures,
        condition=_paired_row(
            key, _pass_row(stream_id="0x10"), _pass_row(stream_id="0x10", prezero=True)
        )
        is None,
        message="a prezero-mismatched pair was accepted",
    )
    _expect(
        failures,
        condition=_paired_row(key, _pass_row(stream_id={}), iceoryx) is None,
        message="a pair without a stream id was accepted",
    )
    _expect(
        failures,
        condition=_paired_row(key, _pass_row(stream_id="0x10"), _pass_row(stream_id={}))
        is None,
        message="a pair with a bad iceoryx stream id was accepted",
    )
    _expect(
        failures,
        condition=_paired_row(
            key, _pass_row(stream_id="0x10"), _pass_row(stream_id="0x11")
        )
        is None,
        message="a stream-id-mismatched pair was accepted",
    )
    _expect(
        failures,
        condition=_paired_row(
            key, _pass_row(stream_id="0x10", completion_ns=0), iceoryx
        )
        is None,
        message="a non-positive completion was paired",
    )
    duplicate_rows = [
        _pass_row(stream_id="0x20"),
        _pass_row(stream_id="0x20"),
        _pass_row(adapter="iceoryx2", stream_id="0x20"),
        _pass_row(rep=1, stream_id="0x1"),
        _pass_row(adapter="iceoryx2", rep=1, stream_id="0x2"),
        _pass_row(rep=2, stream_id="0x30"),
        _pass_row(adapter="iceoryx2", rep=2, stream_id="0x0000000000000030"),
        _pass_row(warmup=True),
        _pass_row(adapter="redis"),
    ]
    pairs = pair_rows(duplicate_rows)
    _expect(failures, condition=len(pairs) == 1, message=f"pair_rows produced {pairs}")
    _expect(
        failures,
        condition=bootstrap_ci([1.0] * 10) is None,
        message="bootstrap_ci produced an interval below eleven samples",
    )
    interval = bootstrap_ci([float(value) for value in range(11)])
    _expect(
        failures,
        condition=interval is not None and interval[0] <= interval[1],
        message=f"bootstrap_ci produced {interval}",
    )
    return failures


def _selftest_paired_groups() -> list[str]:
    """Return failures of paired-group materiality and mixed metadata."""
    failures: list[str] = []
    material_pairs = [_pair_fixture(100.0, 110.0) for _ in range(SELFTEST_PAIR_SAMPLES)]
    zero_pairs = [
        _pair_fixture(101.0 if index % 2 else 99.0, 100.0)
        for index in range(SELFTEST_PAIR_SAMPLES)
    ]
    below_pairs = [_pair_fixture(101.0, 100.0) for _ in range(SELFTEST_PAIR_SAMPLES)]
    short_pairs = [
        _pair_fixture(100.0, 100.0, prezero=False, slots_mpmc=4),
        _pair_fixture(100.0, 100.0, prezero=False, slots_mpmc=8),
    ]
    for pairs, chunk in (
        (material_pairs, SELFTEST_JSON_CHUNK),
        (zero_pairs, 2 * SELFTEST_JSON_CHUNK),
        (below_pairs, 3 * SELFTEST_JSON_CHUNK),
        (short_pairs, 4 * SELFTEST_JSON_CHUNK),
    ):
        for pair in pairs:
            pair["chunk"] = chunk
    short_pairs[1]["prezero_mpmc"] = True
    for pair in short_pairs:
        pair["rep"] = len(failures)
    stats = {
        (row["n"], row["material"], row["reason"]): row
        for row in paired_summary(
            material_pairs + zero_pairs + below_pairs + short_pairs
        )
    }
    _expect(
        failures,
        condition=len(stats) == SELFTEST_FOUR,
        message=f"wrong paired groups: {stats}",
    )
    material = next(
        (
            row
            for (n, flag, _), row in stats.items()
            if n == SELFTEST_TWELVE and flag == "yes"
        ),
        None,
    )
    _expect(failures, condition=material is not None, message="no material group")
    zero = next(
        (
            row
            for (n, flag, reason), row in stats.items()
            if n == SELFTEST_TWELVE and "CI" in reason
        ),
        None,
    )
    _expect(failures, condition=zero is not None, message="no CI-includes-zero group")
    below = next(
        (
            row
            for (n, flag, reason), row in stats.items()
            if n == SELFTEST_TWELVE and "2%" in reason
        ),
        None,
    )
    _expect(failures, condition=below is not None, message="no below-threshold group")
    short = next(
        (row for (n, _, _), row in stats.items() if n == SELFTEST_TWO),
        {},
    )
    _expect(failures, condition=bool(short), message="no short group")
    _expect(
        failures,
        condition=short.get("prezero_mpmc") == "mixed",
        message="mixed prezero metadata was not reported",
    )
    _expect(
        failures,
        condition=short.get("slots_mpmc") == "mixed",
        message="mixed slot metadata was not reported",
    )
    _expect(
        failures,
        condition="n<11" in str(short.get("reason", "")),
        message="the short group did not explain its missing CI",
    )
    return failures


def _component_rows(
    aggregate: JsonObject, components: list[JsonObject]
) -> list[JsonObject]:
    """Return fresh aggregate and component rows."""
    return [dict(aggregate), *(dict(component) for component in components)]


def _changed_component_rows(
    aggregate_row: JsonObject,
    components: list[JsonObject],
    index: int,
    **changes: object,
) -> list[JsonObject]:
    """Return rows with one component changed."""
    return [
        dict(aggregate_row),
        *(
            dict(component, **changes) if position == index else dict(component)
            for position, component in enumerate(components)
        ),
    ]


def _selftest_four_stream_branches() -> list[str]:
    """Return failures for every four-stream validation branch."""
    failures: list[str] = []
    aggregate, components = _four_stream_fixture()
    valid = _component_rows(aggregate, components)
    valid_errors = four_stream_errors(valid)
    _expect(
        failures,
        condition=valid_errors == [],
        message=f"the valid four-stream group was rejected: {valid_errors}",
    )
    cases: list[tuple[str, list[JsonObject], str]] = [
        (
            "invalid status",
            _component_rows(dict(aggregate, status="skip"), components),
            "invalid aggregate status",
        ),
        (
            "aggregate component",
            _component_rows(dict(aggregate, component=True), components),
            "aggregate is also marked component",
        ),
        (
            "run id",
            _component_rows(dict(aggregate, run_id="wrong"), components),
            "aggregate run_id does not match its label",
        ),
        (
            "streams",
            _component_rows(dict(aggregate, streams=3), components),
            "aggregate is not a four-stream row",
        ),
        (
            "stream index",
            _component_rows(dict(aggregate, stream_index=0), components),
            "aggregate has a stream_index",
        ),
        (
            "warmup flag",
            _component_rows(dict(aggregate, warmup="no"), components),
            "aggregate warmup flag is not boolean",
        ),
        (
            "component geometry",
            _changed_component_rows(aggregate, components, 0, bytes=0),
            "component bytes/chunk are invalid",
        ),
        (
            "component stream index",
            _changed_component_rows(aggregate, components, 0, stream_index=9),
            "stream_index=9",
        ),
        (
            "component streams",
            _changed_component_rows(aggregate, components, 0, streams=2),
            "stream 0 is not four-stream",
        ),
        (
            "component warmup",
            _changed_component_rows(aggregate, components, 0, warmup=True),
            "stream 0 warmup flag differs",
        ),
        (
            "component adapter",
            _changed_component_rows(aggregate, components, 0, adapter="redis"),
            "stream 0 adapter=",
        ),
        (
            "component chunk",
            _changed_component_rows(aggregate, components, 1, chunk=42),
            "stream 1 chunk=",
        ),
        (
            "component chunks",
            _changed_component_rows(aggregate, components, 0, chunks=42),
            "stream 0 chunks=",
        ),
        (
            "component window",
            _changed_component_rows(aggregate, components, 0, window=42),
            "stream 0 window=",
        ),
        (
            "component prezero",
            _changed_component_rows(aggregate, components, 0, prezero=True),
            "stream 0 prezero=",
        ),
        (
            "component rep",
            _changed_component_rows(aggregate, components, 0, rep=4),
            "stream 0 rep=",
        ),
        (
            "component bytes",
            _changed_component_rows(aggregate, components, 1, bytes=123),
            "stream 1 byte count differs",
        ),
        (
            "component slots",
            _changed_component_rows(aggregate, components, 0, slots=0),
            "stream 0 slots are invalid",
        ),
        (
            "component completion",
            _changed_component_rows(aggregate, components, 0, completion_ns=1),
            "completion_ns is not finished_ns-started_ns",
        ),
        (
            "aggregate per-stream bytes",
            _component_rows(dict(aggregate, per_stream_bytes=1), components),
            "per_stream_bytes differs",
        ),
        (
            "aggregate chunk",
            _component_rows(dict(aggregate, chunk=42), components),
            "aggregate chunk differs",
        ),
        (
            "aggregate chunks",
            _component_rows(dict(aggregate, chunks=42), components),
            "aggregate chunks differ",
        ),
        (
            "aggregate window",
            _component_rows(dict(aggregate, window=42), components),
            "aggregate window differs",
        ),
        (
            "aggregate slots",
            _component_rows(dict(aggregate, slots=0), components),
            "aggregate slots are invalid",
        ),
        (
            "component slot mismatch",
            _changed_component_rows(aggregate, components, 0, slots=8),
            "component slots differ from the aggregate",
        ),
        (
            "aggregate stream id",
            _component_rows(dict(aggregate, stream_id="oops"), components),
            "aggregate stream_id is invalid",
        ),
        (
            "component stream id",
            _changed_component_rows(aggregate, components, 0, stream_id="0x1"),
            "stream 0 stream_id=1 expected",
        ),
        (
            "non-passing component",
            _changed_component_rows(aggregate, components, 0, status="fail"),
            "a passing aggregate has a non-passing component",
        ),
        (
            "component timestamps",
            _changed_component_rows(aggregate, components, 0, started_ns=None),
            "component timestamps are invalid",
        ),
        (
            "component finish order",
            _changed_component_rows(aggregate, components, 0, finished_ns=1000),
            "component finish is not after start",
        ),
        (
            "component duration",
            _changed_component_rows(aggregate, components, 0, completion_ns=0),
            "completion_ns is not positive",
        ),
        (
            "aggregate started",
            _component_rows(dict(aggregate, started_ns=999), components),
            "aggregate started_ns is not min",
        ),
        (
            "aggregate finished",
            _component_rows(dict(aggregate, finished_ns=1), components),
            "aggregate finished_ns is not max",
        ),
        (
            "aggregate completion",
            _component_rows(dict(aggregate, completion_ns=1), components),
            "aggregate completion_ns is not makespan",
        ),
        (
            "aggregate skew",
            _component_rows(dict(aggregate, start_skew_ns=99), components),
            "aggregate start_skew_ns is inconsistent",
        ),
        (
            "aggregate gib bool",
            _component_rows(dict(aggregate, gib_s=True), components),
            "aggregate GiB/s does not match",
        ),
        (
            "aggregate gib missing",
            _component_rows(dict(aggregate, gib_s=None), components),
            "aggregate GiB/s does not match",
        ),
        (
            "aggregate gib infinite",
            _component_rows(dict(aggregate, gib_s=float("inf")), components),
            "aggregate GiB/s does not match",
        ),
        (
            "aggregate gib wrong",
            _component_rows(dict(aggregate, gib_s=1.0), components),
            "aggregate GiB/s does not match",
        ),
        (
            "aggregate bytes invalid",
            _component_rows(dict(aggregate, bytes=0), components),
            "aggregate bytes are invalid",
        ),
    ]
    for name, rows, needle in cases:
        errors = four_stream_errors(rows)
        _expect(
            failures,
            condition=any(needle in error for error in errors),
            message=f"four-stream {name} produced {errors}, expected {needle!r}",
        )
    role_errors = _single_component_errors(
        "synthetic-four",
        aggregate,
        dict(components[0], aggregate=True),
        0,
        (8388608, 1048576, 8, 2),
    )
    _expect(
        failures,
        condition=any(
            "does not have the component role" in error for error in role_errors
        ),
        message=f"a component with the aggregate flag produced {role_errors}",
    )
    duplicate_aggregate = [
        dict(aggregate),
        dict(aggregate),
        *(dict(component) for component in components),
    ]
    _expect(
        failures,
        condition=any(
            "duplicate aggregate label" in error
            for error in four_stream_errors(duplicate_aggregate)
        ),
        message="a duplicate aggregate label was accepted",
    )
    _expect(
        failures,
        condition=any(
            "aggregate row has no string label" in error
            for error in four_stream_errors(
                _component_rows(dict(aggregate, label=7), components)
            )
        ),
        message="an aggregate without a string label was accepted",
    )
    duplicate_component = [
        dict(aggregate),
        *(dict(component) for component in components),
        dict(components[0]),
    ]
    _expect(
        failures,
        condition=any(
            "component rows; expected exactly one" in error
            for error in four_stream_errors(duplicate_component)
        ),
        message="duplicate component rows were accepted",
    )
    _expect(
        failures,
        condition=any(
            "aggregate components are" in error
            for error in four_stream_errors(valid[:-1])
        ),
        message="a missing component was accepted",
    )
    orphan = dict(
        components[0],
        label="orphan-component",
        stream_id=seed_hex_for_selftest(0x9999),
    )
    _expect(
        failures,
        condition=any(
            "has no matching aggregate" in error
            for error in four_stream_errors([*valid, orphan])
        ),
        message="an orphan component was accepted",
    )
    _expect(
        failures,
        condition=any(
            "component row has no string label" in error
            for error in four_stream_errors(
                _component_rows(
                    aggregate, [dict(components[0], label=3), *components[1:]]
                )
            )
        ),
        message="a component without a string label was accepted",
    )
    flagged = {
        "label": "bad-flag",
        "adapter": "mpmc",
        "kind": "document",
        "track": "object",
        "aggregate": "yes",
        "streams": 1,
        "status": "pass",
    }
    both = dict(flagged, aggregate=True, component=True)
    bad_streams = dict(flagged, aggregate=False, component=True, streams="four")
    for name, row, needle in (
        ("non-boolean flag", flagged, "aggregate is not boolean"),
        ("both role flags", both, "both aggregate and component flags are set"),
        ("non-integer streams", bad_streams, "streams is not an integer"),
    ):
        _expect(
            failures,
            condition=any(
                needle in error for error in four_stream_errors([*valid, row])
            ),
            message=f"four-stream {name} was accepted",
        )
    adapter_skip = {
        "label": "adapter-skip",
        "adapter": "redis",
        "kind": "document",
        "track": "object",
        "aggregate": False,
        "component": False,
        "streams": 1,
        "status": "skip",
        "scope": "adapter",
    }
    _expect(
        failures,
        condition=four_stream_errors([*valid, adapter_skip]) == [],
        message="an adapter-scope skip row was validated as a result",
    )
    _expect(
        failures,
        condition=four_stream_errors([*valid, {"adapter": "mpmc"}]) == [],
        message="a row without a stream count was validated",
    )
    failed_aggregate = _component_rows(dict(aggregate, status="fail"), components)
    _expect(
        failures,
        condition=four_stream_errors(failed_aggregate) == [],
        message="a valid failed aggregate was rejected",
    )
    warmup_id = 0xFFFFFFFFFFFFFFFF
    wrapped = [
        dict(
            aggregate,
            stream_id=f"0x{warmup_id:016x}",
        ),
        *(
            dict(
                component,
                stream_id=f"0x{((warmup_id + index) & 0xFFFFFFFFFFFFFFFF) or 1:016x}",
            )
            for index, component in enumerate(components)
        ),
    ]
    wrapped_errors = four_stream_errors(wrapped)
    _expect(
        failures,
        condition=not any("stream_id=" in error for error in wrapped_errors),
        message=f"the zero-wrapped stream ids were rejected: {wrapped_errors}",
    )
    warm_aggregate, warm_components = _four_stream_fixture()
    warm_rows = [
        dict(warm_aggregate, warmup=True),
        *(
            dict(
                component,
                warmup=True,
                stream_id=f"0x{((0x2000 + index) ^ SELFTEST_WARMUP_XOR):016x}",
            )
            for index, component in enumerate(warm_components)
        ),
    ]
    _expect(
        failures,
        condition=four_stream_errors(warm_rows) == [],
        message=f"the warmup stream ids were rejected: {four_stream_errors(warm_rows)}",
    )
    return failures


def seed_hex_for_selftest(value: int) -> str:
    """Format a stream id the way the fixture rows do."""
    return f"0x{value:016x}"


def _selftest_reconciliation() -> list[str]:  # noqa: PLR0915 - one fixture per branch
    """Return failures of plan reconciliation and its discrepancy reports."""
    failures: list[str] = []
    good = _plan_row(0)
    missing = _plan_row(1)
    duplicate_a = _plan_row(2)
    duplicate_b = _plan_row(2)
    skipped = _plan_row(3, status="skip")
    invalid = _plan_row(4)
    mismatched = _plan_row(5, status="pass")
    planned = _plan_row(6, status="planned")
    duplicate_result = _plan_row(7)
    plans = [
        good,
        missing,
        duplicate_a,
        duplicate_b,
        skipped,
        invalid,
        mismatched,
        planned,
        duplicate_result,
    ]
    rows = [
        _pass_row(rep=0),
        _pass_row(rep=4, window=4),
        _pass_row(rep=5, status="fail"),
        _pass_row(rep=6),
        _pass_row(rep=7),
        _pass_row(rep=7),
        _pass_row(rep=8),
        _pass_row(rep=9, warmup=True),
        _pass_row(rep=10, status="skip", scope="adapter"),
    ]
    reconciliation = reconcile_plan(rows, plans)
    _expect(
        failures,
        condition=len(reconciliation["missing"]) == SELFTEST_TWO,
        message=f"wrong missing plans: {reconciliation['missing']}",
    )
    _expect(
        failures,
        condition=len(reconciliation["mismatched"]) == 1,
        message=f"wrong mismatched plans: {reconciliation['mismatched']}",
    )
    _expect(
        failures,
        condition=len(reconciliation["invalid"]) == 1,
        message=f"wrong invalid results: {reconciliation['invalid']}",
    )
    _expect(
        failures,
        condition=len(reconciliation["duplicates"]) == 1,
        message=f"wrong duplicate results: {reconciliation['duplicates']}",
    )
    _expect(
        failures,
        condition=len(reconciliation["duplicate_plan"]) == SELFTEST_TWO,
        message=f"wrong duplicate plans: {reconciliation['duplicate_plan']}",
    )
    _expect(
        failures,
        condition=len(reconciliation["unplanned"]) == 1,
        message=f"wrong unplanned rows: {reconciliation['unplanned']}",
    )
    _expect(
        failures,
        condition=len(reconciliation["skipped"]) == 1,
        message=f"wrong skipped plans: {reconciliation['skipped']}",
    )
    _expect(
        failures,
        condition=reconciliation["planned"] == plans,
        message="the reconciliation did not preserve the plan",
    )
    duplicate_plan_rows = _duplicate_plan_rows(plans)
    _expect(
        failures,
        condition=len(duplicate_plan_rows) == SELFTEST_TWO,
        message="duplicate plan rows were not reported",
    )
    measured = _measured_by_plan(rows)
    _expect(
        failures,
        condition=len(measured) == SELFTEST_EIGHT,
        message=f"the measured plan index has {len(measured)} cells",
    )
    mixed_keys = _measured_by_plan([_pass_row(), _pass_row(aggregate=True)])
    _expect(
        failures,
        condition=len(mixed_keys) == 1,
        message=f"a row without a plan key was indexed: {mixed_keys}",
    )
    _expect(
        failures,
        condition=_geometry_matches(
            {"window": 2, "prezero": False},
            _pass_row(),
        ),
        message="identical geometry did not match",
    )
    _expect(
        failures,
        condition=not _geometry_matches({"window": 2}, _pass_row(window=4)),
        message="a wrong result window matched",
    )
    _expect(
        failures,
        condition=not _geometry_matches({"window": 4}, _pass_row()),
        message="a wrong plan window matched",
    )
    _expect(
        failures,
        condition=not _geometry_matches({"prezero": True}, _pass_row()),
        message="a wrong prezero mode matched",
    )
    _expect(
        failures,
        condition=not _geometry_matches({}, _pass_row(bytes=None)),
        message="a result without bytes matched",
    )
    _expect(
        failures,
        condition=not _geometry_matches({}, _pass_row(chunk=None)),
        message="a result without a chunk matched",
    )
    _expect(
        failures,
        condition=not _geometry_matches({}, _pass_row(bytes="nope")),
        message="a malformed result byte count matched",
    )
    aggregate = _pass_row(
        streams=FOUR_STREAMS,
        aggregate=True,
        per_stream_bytes=SELFTEST_JSON_BYTES,
    )
    _expect(
        failures,
        condition=_geometry_matches({"window": 2}, aggregate),
        message="an aggregate per-stream geometry did not match",
    )
    key = plan_key(good)
    _expect(
        failures,
        condition=_reconcile_plan_cell(key, good, {}) == ("missing", good),
        message="a missing plan cell was not classified",
    )
    _expect(
        failures,
        condition=_reconcile_plan_cell(key, good, {key: [dict(rows[0]), dict(rows[0])]})
        == ("duplicates", 2),
        message="a duplicate result was not classified",
    )
    _expect(
        failures,
        condition=_reconcile_plan_cell(key, good, {key: [dict(rows[0], window=4)]})
        == ("invalid", dict(rows[0], window=4)),
        message="an invalid result was not classified",
    )
    _expect(
        failures,
        condition=_reconcile_plan_cell(key, good, {key: [dict(rows[0], status="fail")]})
        == ("mismatched", "fail"),
        message="a status mismatch was not classified",
    )
    _expect(
        failures,
        condition=_reconcile_plan_cell(
            key, dict(good, status="fail"), {key: [dict(rows[0], status="fail")]}
        )
        is None,
        message="a matching fail status was classified as a mismatch",
    )
    _expect(
        failures,
        condition=_reconcile_plan_cell(key, planned, {key: [dict(rows[0])]}) is None,
        message="an unconstrained plan status was classified as a mismatch",
    )
    errors: list[str] = []
    append_reconciliation_errors(errors, reconciliation)
    for needle in (
        "missing planned cell",
        "plan/result mismatch",
        "duplicate measured rows for planned cell",
        "result geometry/configuration mismatch",
        "duplicate plan entry",
        "measured row(s) have no plan entry",
        "planned cell(s) skipped",
    ):
        _expect(
            failures,
            condition=any(needle in error for error in errors),
            message=f"reconciliation error {needle!r} was not reported: {errors}",
        )
    clean = reconcile_plan([_pass_row()], [_plan_row(0)])
    clean_errors: list[str] = []
    append_reconciliation_errors(clean_errors, clean)
    _expect(
        failures,
        condition=clean_errors == [],
        message=f"a clean reconciliation reported {clean_errors}",
    )
    return failures


def _selftest_artifacts(root: Path) -> list[str]:  # noqa: PLR0915 - one fixture per writer
    """Return failures of the table, CSV, Markdown, and plan writers."""
    failures: list[str] = []
    directory = root / "artifacts"
    directory.mkdir()
    csv_path = directory / "summary.csv"
    rows = [_pass_row(), _pass_row(gib_s=None, adapter="iceoryx2")]
    write_csv(csv_path, ["adapter", "gib_s"], rows)
    text = csv_path.read_text(encoding="utf-8")
    _expect(failures, condition=text.startswith("adapter,gib_s"), message="CSV header")
    _expect(failures, condition="N/A" in text, message="CSV did not format N/A")
    table = io.StringIO()
    markdown_table(
        table,
        ["adapter", "gib_s"],
        [{"adapter": "a|b", "gib_s": 1.5}, {}],
    )
    rendered = table.getvalue()
    _expect(
        failures,
        condition="a\\|b" in rendered,
        message=f"Markdown did not escape a pipe: {rendered}",
    )
    _expect(failures, condition="| N/A |" in rendered, message="Markdown N/A")
    empty_single = io.StringIO()
    _write_single_section(empty_single, [])
    _expect(
        failures,
        condition="No single-stream" in empty_single.getvalue(),
        message="the empty single-stream marker is missing",
    )
    single = io.StringIO()
    _write_single_section(single, rows)
    _expect(
        failures,
        condition="1P1C single-stream" in single.getvalue(),
        message="the single-stream table is missing",
    )
    empty_aggregate = io.StringIO()
    _write_aggregate_section(empty_aggregate, [])
    _expect(
        failures,
        condition="No four-stream aggregate" in empty_aggregate.getvalue(),
        message="the empty aggregate marker is missing",
    )
    aggregate = io.StringIO()
    _write_aggregate_section(aggregate, [_pass_row(aggregate=True)])
    _expect(
        failures,
        condition="aggregate_gib_s" in aggregate.getvalue(),
        message="the aggregate table is missing",
    )
    empty_component = io.StringIO()
    _write_component_section(empty_component, [])
    _expect(
        failures,
        condition="No four-stream component" in empty_component.getvalue(),
        message="the empty component marker is missing",
    )
    component = io.StringIO()
    _write_component_section(component, [_pass_row(component=True, streams=4)])
    _expect(
        failures,
        condition="stream_index" in component.getvalue(),
        message="the component table is missing",
    )
    empty_paired = io.StringIO()
    _write_paired_section(empty_paired, [])
    _expect(
        failures,
        condition="No matching paired" in empty_paired.getvalue(),
        message="the empty paired marker is missing",
    )
    paired = io.StringIO()
    _write_paired_section(paired, [_pair_fixture(100.0, 110.0)])
    _expect(
        failures,
        condition="slots_mpmc" in paired.getvalue(),
        message="the paired table is missing",
    )
    reconciliation = {
        "planned": [_plan_row(0)],
        "skipped": [
            _plan_row(1, status="skip", reason="operator"),
            _plan_row(2, status="skip"),
        ],
        "missing": [_plan_row(3)],
        "mismatched": [(_plan_row(4), "fail")],
        "unplanned": [_pass_row(rep=9)],
    }
    reconcile_text = io.StringIO()
    _write_reconciliation(reconcile_text, reconciliation)
    rendered_reconciliation = reconcile_text.getvalue()
    for needle in (
        "missing:",
        "plan/result mismatch",
        "unplanned measured row",
        "skipped",
    ):
        _expect(
            failures,
            condition=needle in rendered_reconciliation,
            message=f"reconciliation output is missing {needle!r}",
        )
    summary = {
        "single": rows,
        "aggregate": [_pass_row(aggregate=True)],
        "component": [_pass_row(component=True, streams=4)],
        "errors": ["boom"],
    }
    markdown_path = directory / "summary.md"
    write_markdown(markdown_path, summary, [], reconciliation)
    markdown = markdown_path.read_text(encoding="utf-8")
    for needle in ("# Large-object comparison summary", "Failures and skips", "- boom"):
        _expect(
            failures,
            condition=needle in markdown,
            message=f"Markdown is missing {needle!r}",
        )
    lean_path = directory / "lean.md"
    write_markdown(lean_path, {**summary, "errors": []}, [], None)
    lean = lean_path.read_text(encoding="utf-8")
    _expect(
        failures,
        condition="Plan reconciliation" not in lean and "Failures" not in lean,
        message="an empty summary wrote extra sections",
    )
    parser = build_parser()
    csv_args = parser.parse_args([str(root / "rows.jsonl"), "--csv", str(csv_path)])
    write_outputs(csv_args, summary, [], None)
    for name in (
        "summary.csv",
        "summary-four-stream.csv",
        "summary-four-stream-components.csv",
    ):
        _expect(
            failures,
            condition=(directory / name).exists(),
            message=f"the CSV writer did not create {name}",
        )
    markdown_args = parser.parse_args(
        [str(root / "rows.jsonl"), "--md", str(directory / "out.md")]
    )
    write_outputs(markdown_args, summary, [], None)
    _expect(
        failures,
        condition=(directory / "out.md").exists(),
        message="the Markdown writer did not create its file",
    )
    _expect(
        failures,
        condition=(directory / "paired.csv").exists(),
        message="the default paired CSV was not written",
    )
    paired_args = parser.parse_args(
        [
            str(root / "rows.jsonl"),
            "--paired-csv",
            str(directory / "explicit-paired.csv"),
        ]
    )
    _invoke(lambda: write_outputs(paired_args, summary, [], None))
    _expect(
        failures,
        condition=(directory / "explicit-paired.csv").exists(),
        message="the explicit paired CSV was not written",
    )
    stdout_args = parser.parse_args([str(root / "rows.jsonl")])
    status, out, err = _invoke(
        lambda: write_outputs(stdout_args, {"single": rows}, [], None)
    )
    _expect(
        failures,
        condition=status == 0 and "adapter" in out and err == "",
        message=f"the stdout CSV writer produced {out!r} {err!r}",
    )
    explicit_plan = _plan_row(0)
    plan_path = directory / "plan.jsonl"
    plan_path.write_text(json.dumps(explicit_plan) + "\n", encoding="utf-8")
    _expect(
        failures,
        condition=load_plan(
            parser.parse_args([str(root / "rows.jsonl"), "--plan", str(plan_path)])
        )
        == [explicit_plan],
        message="load_plan did not read the explicit plan",
    )
    sibling_dir = root / "sibling"
    sibling_dir.mkdir()
    sibling_rows = sibling_dir / "rows.jsonl"
    sibling_rows.write_text(json.dumps(_pass_row()) + "\n", encoding="utf-8")
    (sibling_dir / "plan.jsonl").write_text(
        json.dumps(_plan_row(0)) + "\n", encoding="utf-8"
    )
    _expect(
        failures,
        condition=load_plan(parser.parse_args([str(sibling_rows)])) == [_plan_row(0)],
        message="load_plan did not read the sibling plan",
    )
    other_dir = root / "other"
    other_dir.mkdir()
    other_rows = other_dir / "rows.jsonl"
    other_rows.write_text(json.dumps(_pass_row()) + "\n", encoding="utf-8")
    _expect(
        failures,
        condition=load_plan(parser.parse_args([str(other_rows)])) is None,
        message="load_plan invented a plan",
    )
    with redirect_stderr(io.StringIO()):
        failed_report = _report_selftest(["probe"])
    _expect(
        failures,
        condition=failed_report == 1,
        message="the failure report returned success",
    )
    return failures


def _selftest_cli(root: Path) -> list[str]:  # noqa: PLR0915 - one fixture per path
    """Return failures of the summarizer's command-line dispatch."""
    failures: list[str] = []
    directory = root / "cli"
    directory.mkdir()
    rows_path = directory / "rows.jsonl"
    rows_path.write_text(json.dumps(_pass_row()) + "\n", encoding="utf-8")
    status, out, err = _invoke(lambda: main([]))
    _expect(
        failures,
        condition=status == SELFTEST_TWO and "jsonl" not in out and "required" in err,
        message=f"the missing input did not fail as expected: {status} {err}",
    )
    status, out, err = _invoke(lambda: main([str(rows_path)]))
    _expect(
        failures,
        condition=status == 0 and "adapter" in out and err == "",
        message=f"a clean run returned {status}: {out!r} {err!r}",
    )
    skip_path = directory / "skip.jsonl"
    skip_path.write_text(
        json.dumps(_pass_row(status="skip", scope="adapter")) + "\n",
        encoding="utf-8",
    )
    status, _, err = _invoke(lambda: main([str(skip_path)]))
    _expect(
        failures,
        condition=status == 1 and "row(s) skipped" in err,
        message=f"an unplanned skip returned {status}: {err!r}",
    )
    structure_path = directory / "structure.jsonl"
    structure_path.write_text(
        json.dumps(_pass_row(aggregate=True, streams=FOUR_STREAMS, label="lonely"))
        + "\n",
        encoding="utf-8",
    )
    status, _, err = _invoke(lambda: main([str(structure_path)]))
    _expect(
        failures,
        condition=status == 1 and "aggregate components are" in err,
        message=f"a structural error returned {status}: {err!r}",
    )
    missing_plan = directory / "missing-plan.jsonl"
    missing_plan.write_text(
        json.dumps(_plan_row(0, bytes=2 * SELFTEST_JSON_BYTES)) + "\n",
        encoding="utf-8",
    )
    status, _, err = _invoke(
        lambda: main([str(rows_path), "--plan", str(missing_plan)])
    )
    _expect(
        failures,
        condition=status == 1 and "missing planned cell" in err,
        message=f"a missing plan cell returned {status}: {err!r}",
    )
    good_dir = directory / "good"
    good_dir.mkdir()
    good_rows = good_dir / "rows.jsonl"
    good_rows.write_text(json.dumps(_pass_row()) + "\n", encoding="utf-8")
    (good_dir / "plan.jsonl").write_text(
        json.dumps(_plan_row(0)) + "\n", encoding="utf-8"
    )
    status, _, err = _invoke(lambda: main([str(good_rows)]))
    _expect(
        failures,
        condition=status == 0 and err == "",
        message=f"a reconciled run returned {status}: {err!r}",
    )
    csv_path = directory / "out.csv"
    md_path = directory / "out.md"
    status, _, err = _invoke(
        lambda: main([str(rows_path), "--csv", str(csv_path), "--md", str(md_path)])
    )
    _expect(
        failures,
        condition=status == 0 and csv_path.exists() and md_path.exists(),
        message=f"the artifact run returned {status}: {err!r}",
    )
    paired_path = directory / "explicit-paired.csv"
    status, _, err = _invoke(
        lambda: main([str(rows_path), "--paired-csv", str(paired_path)])
    )
    _expect(
        failures,
        condition=status == 0 and paired_path.exists(),
        message=f"the explicit paired run returned {status}: {err!r}",
    )
    failing_path = directory / "failing.jsonl"
    failing_path.write_text(
        json.dumps(_pass_row(status="fail")) + "\n", encoding="utf-8"
    )
    status, _, err = _invoke(lambda: main([str(failing_path)]))
    _expect(
        failures,
        condition=status == 1 and "failed measured run" in err,
        message=f"a failed measured run returned {status}: {err!r}",
    )
    status, _, err = _invoke(lambda: main([str(skip_path)]))
    _expect(
        failures,
        condition=status == 1 and "no passing measured rows" in err,
        message=f"an empty summary returned {status}: {err!r}",
    )

    def fake_main(_argv: list[str] | None = None) -> int:
        return 7

    original = globals()["main"]
    globals()["main"] = fake_main
    try:
        status, _, _ = _invoke(cli)
    finally:
        globals()["main"] = original
    _expect(
        failures,
        condition=status == SELFTEST_SEVEN,
        message=f"cli did not translate the exit status: {status}",
    )
    return failures


def _with_patched(
    name: str, replacement: object, action: Callable[[], object]
) -> object:
    """Run `action` with one module global temporarily replaced."""
    namespace = globals()
    original = namespace[name]
    namespace[name] = replacement
    try:
        return action()
    finally:
        namespace[name] = original


def _selftest_failure_paths() -> list[str]:
    """Return failures for the legacy self-test reporting paths."""
    failures: list[str] = []
    recorded: list[str] = []
    _expect(recorded, condition=False, message="probe")
    _expect(
        failures,
        condition=recorded == ["probe"],
        message="a failed expectation was not recorded",
    )

    def no_pairs(_rows: list[JsonObject]) -> list[JsonObject]:
        """Return no paired rows."""
        return []

    empty_pairs = cast(
        "list[str]",
        _with_patched("pair_rows", no_pairs, _selftest_pairs_errors),
    )
    _expect(
        failures,
        condition=bool(empty_pairs),
        message="a missing paired row was not reported",
    )
    bad_group: JsonObject = {
        "n": 0,
        "slots_mpmc": 0,
        "slots_iceoryx2": 0,
        "prezero_mpmc": True,
        "ci_low_ms": None,
        "ci_high_ms": None,
        "ci_low_percent": None,
        "ci_high_percent": None,
    }

    def bad_stats(_pairs: list[JsonObject]) -> list[JsonObject]:
        """Return one deliberately wrong paired group."""
        return [bad_group]

    wrong_group = cast(
        "list[str]",
        _with_patched("paired_summary", bad_stats, _selftest_pairs_errors),
    )
    _expect(
        failures,
        condition=bool(wrong_group),
        message="a wrong paired group was not reported",
    )

    def empty_reconciliation(
        _rows: list[JsonObject], _plans: list[JsonObject]
    ) -> JsonObject:
        """Return a reconciliation without duplicate or invalid cells."""
        return {"duplicates": [], "invalid": []}

    reconcile_errors = cast(
        "list[str]",
        _with_patched(
            "reconcile_plan", empty_reconciliation, _selftest_reconcile_errors
        ),
    )
    _expect(
        failures,
        condition=bool(reconcile_errors),
        message="an accepted duplicate or invalid result was not reported",
    )

    def probe_four(_rows: list[JsonObject]) -> list[str]:
        """Return one deliberate four-stream diagnostic."""
        return ["probe"]

    def accept_four(_rows: list[JsonObject]) -> list[str]:
        """Accept every four-stream fixture."""
        return []

    rejected_valid = cast(
        "list[str]",
        _with_patched("four_stream_errors", probe_four, _selftest_four_errors),
    )
    accepted_tampered = cast(
        "list[str]",
        _with_patched("four_stream_errors", accept_four, _selftest_four_errors),
    )
    _expect(
        failures,
        condition=bool(rejected_valid) and bool(accepted_tampered),
        message="a four-stream reporting path was not exercised",
    )
    return failures


def _selftest_import_guard() -> list[str]:
    """Return failures of the non-main import guard."""
    failures: list[str] = []
    namespace = runpy.run_path(
        str(Path(__file__).resolve()),
        run_name="summarize_large_compare_selftest",
    )
    _expect(
        failures,
        condition=namespace.get("__name__") == "summarize_large_compare_selftest",
        message="the import guard did not preserve the module name",
    )
    return failures


def _report_selftest(errors: list[str]) -> int:
    """Print self-test failures or the success line and return the exit status."""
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


def summarizer_selftest() -> int:
    """Run the paired-cell, reconciliation, and four-stream regression checks.

    mpmc and iceoryx2 reserve different physical slot counts for the same
    credit window. The pair must still form, and a cell whose two rows carry
    different prezero modes must not pair. Returns 0 when every check passes.
    """
    with tempfile.TemporaryDirectory(prefix="summarize-selftest-") as tmp:
        root = Path(tmp)
        errors = [
            *_selftest_pairs_errors(),
            *_selftest_reconcile_errors(),
            *_selftest_four_errors(),
            *_selftest_primitives(),
            *_selftest_loading(root),
            *_selftest_summarize_groups(),
            *_selftest_pairing_math(),
            *_selftest_paired_groups(),
            *_selftest_four_stream_branches(),
            *_selftest_reconciliation(),
            *_selftest_artifacts(root),
            *_selftest_cli(root),
            *_selftest_failure_paths(),
            *_selftest_import_guard(),
        ]
    return _report_selftest(errors)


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


def main(argv: list[str] | None = None) -> int:
    """Summarize the input JSONL, reconcile its plan, and write artifacts."""
    parser = build_parser()
    args = parser.parse_args(argv)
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


def cli() -> None:
    """Run the command-line entry point and translate its exit status."""
    raise SystemExit(main())


if __name__ == "__main__":
    cli()
