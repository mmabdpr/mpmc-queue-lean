#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Summarize large-object comparison JSONL rows.

The summary is derived from per-run wall times. GiB/s is computed from the
median time, never by averaging per-run GiB/s. Failed measured rows are never
dropped; they are counted and reported.
"""

from __future__ import annotations

import argparse
import csv
import json
import statistics
import sys
from pathlib import Path

GIB = 1 << 30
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
    "producer_rss_mib",
    "consumer_rss_mib",
    "server_rss_mib",
    "payload_bound",
]


def load(path: Path) -> list[dict]:
    rows = []
    with path.open(encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError as error:
                raise SystemExit(f"{path}:{number}: {error}") from error
    return rows


def median(values: list[float]) -> float:
    return float(statistics.median(values)) if values else 0.0


def summarize(rows: list[dict]) -> tuple[list[dict], list[str]]:
    measured = [
        row
        for row in rows
        if not row.get("warmup") and row.get("status") != "skip"
    ]
    failures = [row for row in rows if row.get("status") == "fail"]
    skips = [row for row in rows if row.get("status") == "skip"]
    groups: dict[tuple, list[dict]] = {}
    for row in measured:
        key = (
            row.get("adapter"),
            row.get("kind"),
            row.get("track"),
            row.get("bytes"),
            row.get("chunk"),
            row.get("window", 0),
            row.get("slots", 0),
            bool(row.get("prezero", False)),
        )
        groups.setdefault(key, []).append(row)

    summary = []
    errors = []
    for key, members in sorted(groups.items()):
        passes = [row for row in members if row.get("status") == "pass"]
        fails = len(members) - len(passes)
        if fails:
            errors.append(
                f"{key[0]} {key[1]} {key[2]} {key[3]}B/{key[4]}B: "
                f"{fails} failed measured run(s)"
            )
        if not passes:
            continue
        times = [row["completion_ns"] for row in passes]
        median_ns = median(times)
        first = passes[0]
        summary.append(
            {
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
                "reps": len(passes),
                "fails": fails,
                "median_ms": median_ns / 1e6,
                "min_ms": min(times) / 1e6,
                "max_ms": max(times) / 1e6,
                "gib_s": key[3] / (median_ns * 1e-9 * GIB) if median_ns else 0.0,
                "fill_p50_ns": median([row.get("fill_p50_ns", 0) for row in passes]),
                "validate_p50_ns": median(
                    [row.get("validate_p50_ns", 0) for row in passes]
                ),
                "latency_p50_ns": median(
                    [row.get("latency_p50_ns", 0) for row in passes]
                ),
                "producer_cpu_ms": median(
                    [row.get("producer_cpu_ns", 0) for row in passes]
                )
                / 1e6,
                "consumer_cpu_ms": median(
                    [row.get("consumer_cpu_ns", 0) for row in passes]
                )
                / 1e6,
                "server_cpu_ms": median(
                    [row.get("server_cpu_ns", 0) for row in passes]
                )
                / 1e6,
                "producer_rss_mib": median(
                    [row.get("producer_rss_bytes", 0) for row in passes]
                )
                / (1 << 20),
                "consumer_rss_mib": median(
                    [row.get("consumer_rss_bytes", 0) for row in passes]
                )
                / (1 << 20),
                "server_rss_mib": median(
                    [row.get("server_rss_bytes", 0) for row in passes]
                )
                / (1 << 20),
                "payload_bound": "n/a",
            }
        )

    transport = {
        (
            row["adapter"],
            row["kind"],
            row["bytes"],
            row["chunk"],
            row["window"],
            row["slots"],
            row["prezero"],
        ): row["gib_s"]
        for row in summary
        if row["track"] == "transport"
    }
    for row in summary:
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
            )
        )
        if not base or not row["fill_p50_ns"] or not row["validate_p50_ns"]:
            continue
        fill_rate = row["chunk"] / (row["fill_p50_ns"] * 1e-9 * GIB)
        validate_rate = row["chunk"] / (row["validate_p50_ns"] * 1e-9 * GIB)
        row["payload_bound"] = (
            "yes" if min(fill_rate, validate_rate) < 3.0 * base else "no"
        )
    for row in failures:
        if row.get("warmup"):
            errors.append(
                f"{row.get('adapter')} {row.get('kind')} {row.get('track')} "
                f"warmup failed: {row.get('error', 'failed')}"
            )
    if skips:
        errors.append(f"{len(skips)} row(s) skipped; see results.jsonl")
    return summary, errors


def write_csv(path: Path, summary: list[dict]) -> None:
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=FIELDS)
        writer.writeheader()
        for row in summary:
            writer.writerow({field: row[field] for field in FIELDS})


def write_markdown(path: Path, summary: list[dict], errors: list[str]) -> None:
    columns = [
        "adapter",
        "kind",
        "track",
        "bytes",
        "chunk",
        "window",
        "prezero",
        "reps",
        "fails",
        "median_ms",
        "gib_s",
        "server_cpu_ms",
        "server_rss_mib",
    ]
    with path.open("w", encoding="utf-8") as handle:
        handle.write("# Large-object comparison summary\n\n")
        handle.write(
            "GiB/s is derived from the median completion time. "
            "Failed measured runs are counted, never dropped.\n\n"
        )
        handle.write("| " + " | ".join(columns) + " |\n")
        handle.write("|" + "---|" * len(columns) + "\n")
        for row in summary:
            values = []
            for column in columns:
                value = row[column]
                if isinstance(value, float):
                    value = f"{value:.3f}"
                values.append(str(value))
            handle.write("| " + " | ".join(values) + " |\n")
        if errors:
            handle.write("\n## Failures and skips\n\n")
            for error in errors:
                handle.write(f"- {error}\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", type=Path)
    parser.add_argument("--csv", type=Path, default=None)
    parser.add_argument("--md", type=Path, default=None)
    args = parser.parse_args()
    rows = load(args.jsonl)
    summary, errors = summarize(rows)
    if args.csv:
        write_csv(args.csv, summary)
    if args.md:
        write_markdown(args.md, summary, errors)
    if not summary:
        print("no passing measured rows", file=sys.stderr)
        return 1
    if not args.csv and not args.md:
        writer = csv.DictWriter(sys.stdout, fieldnames=FIELDS)
        writer.writeheader()
        for row in summary:
            writer.writerow({field: row[field] for field in FIELDS})
    for error in errors:
        print(error, file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
