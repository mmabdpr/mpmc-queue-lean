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
from pathlib import Path
from typing import Any, TextIO

# Parsed JSON rows are validated field by field at their boundary, so their
# values stay dynamic while the container shape is fixed.
type JsonObject = dict[str, Any]

GIB = 1 << 30
BOOTSTRAP_SEED = 0x4C434F4D50
BOOTSTRAP_ROUNDS = 10000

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
                raise SystemExit(f"{path}:{number}: {error}") from error
            if not isinstance(parsed, dict):
                raise SystemExit(f"{path}:{number}: row is not a JSON object")
            rows.append(parsed)
    return rows


def median(values: list[float]) -> float | None:
    return float(statistics.median(values)) if values else None


def median_or_none(values: list[float]) -> float | None:
    filtered = [value for value in values if value]
    return median(filtered)


def fmt(value: object, digits: int = 3) -> str:
    if value is None:
        return "N/A"
    if isinstance(value, float):
        return f"{value:.{digits}f}"
    return str(value)


def parse_stream_id(value: object) -> int | None:
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        try:
            return int(value, 0)
        except ValueError:
            return None
    return None


def config_signature(row: JsonObject) -> str:
    config = row.get("config")
    if not isinstance(config, dict):
        return ""
    stable = {
        key: value for key, value in config.items() if key not in VOLATILE_CONFIG_KEYS
    }
    return json.dumps(stable, sort_keys=True, separators=(",", ":"))


def group_key(row: JsonObject) -> tuple[Any, ...]:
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


def pair_rows(rows: list[JsonObject]) -> list[JsonObject]:
    """Paired mpmc-vs-iceoryx2 1P1C statistics."""
    cells: dict[tuple[Any, ...], dict[str, list[JsonObject]]] = {}
    for row in rows:
        if row.get("warmup") or row.get("status") != "pass":
            continue
        if row_role(row) != "single":
            continue
        if row.get("adapter") not in ("mpmc", "iceoryx2"):
            continue
        # The physical ring capacity is adapter-specific: mpmc uses
        # max(2, nextpow2(window + 1)) slots while iceoryx2 may reserve a
        # different number. It is not a comparable cell attribute and must not
        # be part of the pairing key.
        key = (
            row.get("kind"),
            row.get("track"),
            row.get("bytes"),
            row.get("chunk"),
            row.get("window", 0),
            bool(row.get("prezero", False)),
            row.get("rep", 0),
        )
        cells.setdefault(key, {}).setdefault(row["adapter"], []).append(row)

    output = []
    for key, adapters in sorted(cells.items(), key=lambda item: str(item[0])):
        mpmc_rows = adapters.get("mpmc", [])
        iceoryx_rows = adapters.get("iceoryx2", [])
        if len(mpmc_rows) != 1 or len(iceoryx_rows) != 1:
            continue
        mpmc = mpmc_rows[0]
        iceoryx = iceoryx_rows[0]
        # The key already carries prezero; this is a defensive check so a
        # future key change cannot silently mix the matched-zero control with
        # an unmatched run.
        if bool(mpmc.get("prezero", False)) != bool(iceoryx.get("prezero", False)):
            continue
        # A pair is only comparable when both adapters received the same
        # deterministic payload stream. Compare numerically: C++ and Rust may
        # emit the same id with different zero padding.
        mpmc_stream = parse_stream_id(mpmc.get("stream_id"))
        iceoryx_stream = parse_stream_id(iceoryx.get("stream_id"))
        if mpmc_stream is None or iceoryx_stream is None:
            continue
        if mpmc_stream != iceoryx_stream:
            continue
        mpmc_ms = float(mpmc["completion_ns"]) / 1e6
        iceoryx_ms = float(iceoryx["completion_ns"]) / 1e6
        if mpmc_ms <= 0 or iceoryx_ms <= 0:
            continue
        output.append(
            {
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
        )
    return output


def bootstrap_ci(values: list[float]) -> tuple[float, float] | None:
    if len(values) < 11:
        return None
    rng = random.Random(BOOTSTRAP_SEED)  # noqa: S311 - resampling, not crypto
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
        if n < 11:
            reason = "n<11: no bootstrap CI"
        elif percent_interval is None:
            reason = "no bootstrap CI"
        elif (
            ci_low_percent is not None
            and ci_high_percent is not None
            and (ci_low_percent <= 0.0 <= ci_high_percent)
        ):
            reason = "95% CI of the paired percentage includes zero"
        elif median_percent is None or abs(median_percent) < 2.0:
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
    chunks = (bytes_ + chunk - 1) // chunk
    return min(8, max(2, chunks // 4), chunks)


def plan_key(row: JsonObject) -> tuple[Any, ...]:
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


def four_stream_errors(rows: list[JsonObject]) -> list[str]:
    """Require every aggregate to match exactly four validated components."""
    errors: list[str] = []
    components: dict[str, list[JsonObject]] = {}
    for row in rows:
        if row.get("status") == "skip" and row.get("scope") == "adapter":
            continue
        for flag in ("aggregate", "component"):
            if flag in row and not isinstance(row[flag], bool):
                errors.append(
                    f"{row.get('label', '<unlabelled>')}: {flag} is not boolean"
                )
                break
        else:
            flag = ""
        if flag:
            continue
        if row.get("aggregate") and row.get("component"):
            errors.append(
                f"{row.get('label', '<unlabelled>')}: both aggregate and "
                "component flags are set"
            )
            continue
        if "streams" in row:
            value = row["streams"]
            if not isinstance(value, int) or isinstance(value, bool):
                errors.append(
                    f"{row.get('label', '<unlabelled>')}: streams is not an integer"
                )
                continue
        if row_role(row) != "component":
            continue
        label = row.get("label")
        if not isinstance(label, str):
            errors.append("component row has no string label")
            continue
        components.setdefault(label, []).append(row)

    used: set[str] = set()
    seen_aggregates: set[str] = set()
    aggregates = [row for row in rows if row_role(row) == "aggregate"]
    for aggregate in aggregates:
        label = aggregate.get("label")
        if isinstance(label, str):
            if label in seen_aggregates:
                errors.append(f"{label}: duplicate aggregate label")
                continue
            seen_aggregates.add(label)
        if not isinstance(label, str):
            errors.append("aggregate row has no string label")
            continue
        prefix = f"{label}-s"
        expected = [f"{prefix}{index}" for index in range(4)]
        related = sorted(key for key in components if key.startswith(prefix))
        if related != expected:
            errors.append(
                f"{label}: aggregate components are {related}, expected {expected}"
            )
            continue
        group = []
        for component_label in expected:
            values = components[component_label]
            if len(values) != 1:
                errors.append(
                    f"{component_label}: {len(values)} component rows; "
                    "expected exactly one"
                )
                break
            group.append(values[0])
        if len(group) != 4:
            continue
        used.update(expected)

        if aggregate.get("status") not in ("pass", "fail"):
            errors.append(f"{label}: invalid aggregate status")
        if aggregate.get("component"):
            errors.append(f"{label}: aggregate is also marked component")
        if aggregate.get("run_id") != f"{label}-aggregate":
            errors.append(f"{label}: aggregate run_id does not match its label")
        if aggregate.get("streams") != 4 or aggregate.get("stream_count") != 4:
            errors.append(f"{label}: aggregate is not a four-stream row")
        if aggregate.get("stream_index") is not None:
            errors.append(f"{label}: aggregate has a stream_index")
        if aggregate.get("warmup") not in (True, False):
            errors.append(f"{label}: aggregate warmup flag is not boolean")

        cbytes = _int_field(group[0], "bytes")
        chunk = _int_field(group[0], "chunk")
        if cbytes is None or cbytes <= 0 or chunk is None or chunk <= 0:
            errors.append(f"{label}: component bytes/chunk are invalid")
            continue
        chunks = (cbytes + chunk - 1) // chunk
        window = expected_window(cbytes, chunk)
        for index, component in enumerate(group):
            if component.get("stream_index") != index:
                errors.append(
                    f"{label}: stream {index} reports "
                    f"stream_index={component.get('stream_index')}"
                )
            if (
                component.get("aggregate") is not False
                or component.get("component") is not True
            ):
                errors.append(
                    f"{label}: stream {index} does not have the component role"
                )
            if component.get("streams") != 4 or component.get("stream_count") != 4:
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
                    f"{label}: stream {index} completion_ns is not "
                    "finished_ns-started_ns"
                )
        if _int_field(aggregate, "bytes") != 4 * cbytes:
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

        try:
            base = parse_stream_id(aggregate.get("stream_id"))
        except (TypeError, ValueError):
            base = None
        if base is None:
            errors.append(f"{label}: aggregate stream_id is invalid")
        else:
            warmup_xor = FOUR_WARMUP_XOR if aggregate.get("warmup") else 0
            for index, component in enumerate(group):
                raw = parse_stream_id(component.get("stream_id"))
                expected_id = (base + index) & 0xFFFFFFFFFFFFFFFF
                if expected_id == 0:
                    expected_id = 1
                expected_id ^= warmup_xor
                if raw != expected_id:
                    errors.append(
                        f"{label}: stream {index} stream_id={raw} "
                        f"expected {expected_id}"
                    )

        if aggregate.get("status") == "pass":
            allowed = ("pass", "warmup") if aggregate.get("warmup") else ("pass",)
            if any(component.get("status") not in allowed for component in group):
                errors.append(
                    f"{label}: a passing aggregate has a non-passing component"
                )
                continue
            starts = [_int_field(component, "started_ns") for component in group]
            finishes = [_int_field(component, "finished_ns") for component in group]
            if any(value is None or value <= 0 for value in starts + finishes):
                errors.append(f"{label}: component timestamps are invalid")
                continue
            # The check above rejects None, so these filters drop nothing; they
            # give the comparisons and arithmetic a precise non-optional type.
            start_values = [value for value in starts if value is not None]
            finish_values = [value for value in finishes if value is not None]
            if any(
                finish <= start
                for start, finish in zip(start_values, finish_values, strict=True)
            ):
                errors.append(f"{label}: component finish is not after start")
                continue
            for index, component in enumerate(group):
                duration = _int_field(component, "completion_ns")
                if duration is None or duration <= 0:
                    errors.append(
                        f"{label}: stream {index} completion_ns is not positive"
                    )
                elif duration != finish_values[index] - start_values[index]:
                    errors.append(
                        f"{label}: stream {index} completion_ns is not "
                        "finished_ns-started_ns"
                    )
            started = min(start_values)
            finished = max(finish_values)
            completion = finished - started
            skew = max(start_values) - min(start_values)
            reported_skew = _int_field(aggregate, "start_skew_ns")
            if reported_skew is not None and reported_skew != skew:
                errors.append(f"{label}: aggregate start_skew_ns is inconsistent")
            if _int_field(aggregate, "started_ns") != started:
                errors.append(f"{label}: aggregate started_ns is not min(started_ns)")
            if _int_field(aggregate, "finished_ns") != finished:
                errors.append(f"{label}: aggregate finished_ns is not max(finished_ns)")
            if _int_field(aggregate, "completion_ns") != completion:
                errors.append(f"{label}: aggregate completion_ns is not makespan")
            aggregate_bytes = _int_field(aggregate, "bytes")
            if aggregate_bytes is None or aggregate_bytes <= 0:
                errors.append(f"{label}: aggregate bytes are invalid")
                continue
            gib = aggregate_bytes / (completion * 1e-9 * (1 << 30))
            reported = aggregate.get("gib_s")
            if (
                not isinstance(reported, (int, float))
                or isinstance(reported, bool)
                or not math.isfinite(reported)
                or abs(reported - gib) > max(1e-9, gib * 1e-6)
            ):
                errors.append(f"{label}: aggregate GiB/s does not match its makespan")

    errors.extend(
        f"component {label} has no matching aggregate"
        for label in sorted(set(components) - used)
    )
    return errors


def reconcile_plan(rows: list[JsonObject], plan_rows: list[JsonObject]) -> JsonObject:
    measured = [
        row for row in rows if not row.get("warmup") and row.get("status") != "skip"
    ]
    planned = {plan_key(row): row for row in plan_rows}
    if len(planned) != len(plan_rows):
        duplicate_plan = [
            plan
            for plan in plan_rows
            if sum(1 for other in plan_rows if plan_key(other) == plan_key(plan)) > 1
        ]
    else:
        duplicate_plan = []
    seen: dict[tuple[Any, ...], list[JsonObject]] = {}
    for row in measured:
        key = result_plan_key(row)
        if key is not None:
            seen.setdefault(key, []).append(row)
    missing = []
    mismatched = []
    invalid = []
    duplicates = []
    for key, plan in planned.items():
        if plan.get("status") == "skip":
            continue
        if key not in seen:
            missing.append(plan)
            continue
        rows = seen[key]
        if len(rows) != 1:
            duplicates.append((plan, len(rows)))
            continue
        row = rows[0]
        row_bytes = row.get("bytes")
        if int(row.get("streams", 1) or 1) != 1:
            row_bytes = row.get("per_stream_bytes", row_bytes)
        row_chunk = row.get("chunk")
        if row_bytes is None or row_chunk is None:
            invalid.append((plan, row))
            continue
        try:
            window = expected_window(int(row_bytes), int(row_chunk))
        except (TypeError, ValueError):
            invalid.append((plan, row))
            continue
        plan_window = plan.get("window")
        plan_prezero = bool(plan.get("prezero", False))
        if (
            row.get("window") != window
            or (plan_window is not None and plan_window != window)
            or bool(row.get("prezero", False)) != plan_prezero
        ):
            invalid.append((plan, row))
            continue
        expected = plan.get("status")
        actual = "pass" if row.get("status") == "pass" else "fail"
        if expected in ("pass", "fail") and expected != actual:
            mismatched.append((plan, actual))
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
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames, extrasaction="ignore")
        writer.writeheader()
        for row in rows:
            writer.writerow({field: fmt(row.get(field)) for field in fieldnames})


def markdown_table(handle: TextIO, columns: list[str], rows: list[JsonObject]) -> None:
    handle.write("| " + " | ".join(columns) + " |\n")
    handle.write("|" + "---|" * len(columns) + "\n")
    for row in rows:
        values = []
        for column in columns:
            value = fmt(row.get(column))
            values.append(str(value).replace("|", "\\|"))
        handle.write("| " + " | ".join(values) + " |\n")


def write_markdown(
    path: Path,
    summary: JsonObject,
    paired: list[JsonObject],
    reconciliation: JsonObject | None,
) -> None:
    single = summary["single"]
    aggregate = summary["aggregate"]
    component = summary["component"]
    errors = summary["errors"]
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
        handle.write("## 1P1C single-stream\n\n")
        if single:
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
                single,
            )
        else:
            handle.write("No single-stream measured rows.\n")
        handle.write("\n## Four independent streams (aggregate)\n\n")
        handle.write(
            "Each row is four independent 1P1C streams started behind one "
            "barrier. `makespan_ms = max(finished_ns) - min(started_ns)`; "
            "`bytes` is four objects and `aggregate_gib_s` uses that "
            "makespan. `chunks`, `window`, and `slots` are per stream; "
            "`per_stream_*` repeats them explicitly. Component rows below are "
            "grouped by `stream_index` and are not a ranking.\n\n"
        )
        if aggregate:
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
                aggregate,
            )
        else:
            handle.write("No four-stream aggregate rows.\n")
        handle.write("\n## Four-stream per-stream components (not for ranking)\n\n")
        if component:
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
                component,
            )
        else:
            handle.write("No four-stream component rows.\n")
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
        if paired:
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
                paired,
            )
        else:
            handle.write("No matching paired cells.\n")
        if reconciliation is not None:
            handle.write("\n## Plan reconciliation\n\n")
            handle.write(
                f"Planned cells: {len(reconciliation['planned'])}; "
                f"skipped: {len(reconciliation['skipped'])}; "
                f"missing: {len(reconciliation['missing'])}; "
                f"status mismatches: {len(reconciliation['mismatched'])}; "
                f"unplanned measured rows: "
                f"{len(reconciliation['unplanned'])}.\n\n"
            )
            for plan in reconciliation["missing"]:
                handle.write(f"- missing: {plan.get('cell_id', plan_key(plan))}\n")
            for plan, actual in reconciliation["mismatched"]:
                handle.write(
                    f"- plan/result mismatch: "
                    f"{plan.get('cell_id', plan_key(plan))}: "
                    f"plan={plan.get('status')} result={actual}\n"
                )
            for row in reconciliation["unplanned"]:
                handle.write(
                    f"- unplanned measured row: "
                    f"{row.get('run_id', result_plan_key(row))}\n"
                )
            skipped_reasons: dict[str, int] = {}
            for plan in reconciliation["skipped"]:
                reason = str(plan.get("reason", "skipped"))
                skipped_reasons[reason] = skipped_reasons.get(reason, 0) + 1
            for reason, count in sorted(skipped_reasons.items()):
                handle.write(f"- skipped {count} cell(s): {reason}\n")
        if errors:
            handle.write("\n## Failures and skips\n\n")
            for error in errors:
                handle.write(f"- {error}\n")


def summarizer_selftest() -> int:
    """Regression check for the paired-cell key.

    mpmc and iceoryx2 reserve different physical slot counts for the same
    credit window. The pair must still form, and a cell whose two rows carry
    different prezero modes must not pair.
    """
    rows: list[JsonObject] = []

    def add(
        adapter: str, slots: int, prezero: bool, rep: int, ms: float, window: int = 2
    ) -> None:
        rows.append(
            {
                "adapter": adapter,
                "family": "shared-memory",
                "kind": "document",
                "track": "object",
                "bytes": 8388608,
                "chunk": 1048576,
                "chunks": 8,
                "window": window,
                "slots": slots,
                "prezero": prezero,
                "rep": rep,
                "stream_id": (
                    f"0x{0x1000 + rep:016x}"
                    if adapter == "iceoryx2"
                    else f"0x{0x1000 + rep:x}"
                ),
                "warmup": False,
                "status": "pass",
                "completion_ns": int(ms * 1e6),
                "config": {
                    "adapter_specific": adapter,
                    "service": f"service-{rep}",
                    "ack_service": f"ack-service-{rep}",
                },
            }
        )

    for rep in range(12):
        add("mpmc", 4, False, rep, 100.0 + rep * 0.1)
        add("iceoryx2", 3, False, rep, 110.0 + rep * 0.1)
    for rep in range(12):
        add("mpmc", 4, True, rep, 300.0, window=4)
        add("iceoryx2", 3, False, rep, 310.0, window=4)

    pairs = pair_rows(rows)
    stats = paired_summary(pairs)
    if len(pairs) != 12:
        print(f"selftest: expected 12 pairs, got {len(pairs)}", file=sys.stderr)
        return 1
    if len(stats) != 1:
        print(f"selftest: expected 1 paired group, got {len(stats)}", file=sys.stderr)
        return 1
    group = stats[0]
    if group["n"] != 12 or group["slots_mpmc"] != 4 or group["slots_iceoryx2"] != 3:
        print(f"selftest: wrong paired group: {group}", file=sys.stderr)
        return 1
    if group["prezero_mpmc"] is not False:
        print("selftest: paired group mixed prezero modes", file=sys.stderr)
        return 1
    if (
        group["ci_low_ms"] is None
        or group["ci_high_ms"] is None
        or group["ci_low_percent"] is None
        or group["ci_high_percent"] is None
    ):
        print("selftest: n=12 did not produce a bootstrap CI", file=sys.stderr)
        return 1

    plan_row = {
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
    result_row = {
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
    duplicate = reconcile_plan([result_row, result_row], [plan_row])
    if len(duplicate["duplicates"]) != 1:
        print("selftest: duplicate measured result was accepted", file=sys.stderr)
        return 1
    wrong_window = dict(result_row)
    wrong_window["window"] = 4
    invalid = reconcile_plan([wrong_window], [plan_row])
    if len(invalid["invalid"]) != 1:
        print("selftest: wrong-window result was accepted", file=sys.stderr)
        return 1
    base_id = 0x2000
    aggregate_row = {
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
        "gib_s": (4 * 8388608) / (2003 * 1e-9 * (1 << 30)),
        "rep": 0,
        "stream_id": f"0x{base_id:016x}",
    }
    component_rows = [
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
        for index in range(4)
    ]
    valid_four = [aggregate_row, *component_rows]
    if four_stream_errors(valid_four):
        print(
            "selftest: valid four-stream group rejected: "
            f"{four_stream_errors(valid_four)}",
            file=sys.stderr,
        )
        return 1
    for name, changed in (
        ("missing component", valid_four[:-1]),
        ("wrong aggregate bytes", [dict(aggregate_row, bytes=1), *component_rows]),
        (
            "negative completion",
            [dict(aggregate_row, completion_ns=-1), *component_rows],
        ),
        ("invalid seed", [dict(aggregate_row, stream_id="0x1"), *component_rows]),
        ("invalid aggregate bytes", [dict(aggregate_row, bytes=None), *component_rows]),
        (
            "orphan component",
            [
                aggregate_row,
                *component_rows,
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
            print(f"selftest: four-stream {name} was accepted", file=sys.stderr)
            return 1
    print(
        "summarizer selftest: ok; paired group n=12 with slots 4 vs 3, "
        "unpadded stream id paired, prezero-mismatch excluded, duplicate and "
        "wrong-window results rejected, four-stream tampering rejected"
    )
    return 0


def main() -> int:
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
    args = parser.parse_args()
    if args.selftest:
        return summarizer_selftest()
    if args.jsonl is None:
        parser.error("jsonl is required unless --selftest is used")
    rows = load(args.jsonl)

    plan_path = args.plan
    if plan_path is None:
        candidate = args.jsonl.parent / "plan.jsonl"
        if candidate.exists():
            plan_path = candidate
    plan_rows = load(plan_path) if plan_path is not None else None

    structure_errors = four_stream_errors(rows)
    if structure_errors:
        for error in structure_errors:
            print(error, file=sys.stderr)
        return 1
    summary, errors = summarize(rows)
    paired = paired_summary(pair_rows(rows))
    reconciliation = reconcile_plan(rows, plan_rows) if plan_rows is not None else None
    if reconciliation is not None:
        for plan in reconciliation["missing"]:
            errors.append(
                f"missing planned cell: {plan.get('cell_id', plan_key(plan))}"
            )
        for plan, actual in reconciliation["mismatched"]:
            errors.append(
                f"plan/result mismatch: "
                f"{plan.get('cell_id', plan_key(plan))}: "
                f"plan={plan.get('status')} result={actual}"
            )
        for plan, count in reconciliation["duplicates"]:
            errors.append(
                f"duplicate measured rows for planned cell "
                f"{plan.get('cell_id', plan_key(plan))}: {count}"
            )
        for plan, row in reconciliation["invalid"]:
            errors.append(
                f"result geometry/configuration mismatch for planned cell "
                f"{plan.get('cell_id', plan_key(plan))}: "
                f"window={row.get('window')} prezero={row.get('prezero')}"
            )
        for plan in reconciliation["duplicate_plan"]:
            errors.append(
                f"duplicate plan entry: {plan.get('cell_id', plan_key(plan))}"
            )
        if reconciliation["unplanned"]:
            errors.append(
                f"{len(reconciliation['unplanned'])} measured row(s) have no plan entry"
            )
        skipped_count = len(reconciliation["skipped"])
        if skipped_count:
            errors.append(f"{skipped_count} planned cell(s) skipped")
    elif summary["skips"]:
        errors.append(f"{len(summary['skips'])} row(s) skipped")

    if args.csv:
        write_csv(args.csv, FIELDS, summary["single"])
        aggregate_csv = args.csv.with_name("summary-four-stream.csv")
        write_csv(aggregate_csv, AGGREGATE_FIELDS, summary["aggregate"])
        component_csv = args.csv.with_name("summary-four-stream-components.csv")
        write_csv(component_csv, COMPONENT_FIELDS, summary["component"])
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
    for error in errors:
        print(error, file=sys.stderr)
    if not summary["single"] and not summary["aggregate"]:
        print("no passing measured rows", file=sys.stderr)
        return 1
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
