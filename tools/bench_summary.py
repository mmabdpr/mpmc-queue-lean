#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Aggregate benchmark JSON files into a human table and a CSV.

This is a *pilot* aggregator.  It reports medians/min/max and a descriptive
verdict using the decision order from docs/design/shared-memory-design.md section 3.
The final gate still requires the preregistered 30-pair bootstrap/Holm
analysis; a point-estimate verdict here is clearly labelled provisional.
"""

import csv
import json
import sys
from pathlib import Path
from typing import Any, TypeAlias

Record: TypeAlias = dict[str, Any]

DELTA = 0.10  # declared in bench/shm/PROTOCOL.md
MARGIN = {64: 0.97, 4096: 0.98, 1048576: 0.97}
LATENCY_MARGIN = 0.03  # upper bound <= 1.03
MEGA_RATE = 1e6
KILO_RATE = 1e3
REQUIRED_ARGUMENTS = 2
BROKER_IMPLEMENTATIONS = {"redis", "nats"}


def load(results_dir: str) -> list[Record]:
    """Load benchmark result files, skipping unreadable or malformed ones."""
    records: list[Record] = []
    results = Path(results_dir)
    for path in sorted(results.glob("*.json")):
        try:
            with path.open() as handle:
                data = json.load(handle)
        except (OSError, json.JSONDecodeError):
            continue
        summary = data.get("summary", {})
        mode = data.get("mode", "?")
        record: Record = {
            "file": path.name,
            "impl": data.get("implementation", "?"),
            "mode": mode,
            "p": data.get("producers"),
            "c": data.get("consumers"),
            "payload": data.get("payload_bytes", 0),
            "verify": data.get("verify", "full" if data.get("payload_bytes") else "-"),
            "batch": data.get("batch"),
            "reps": data.get("reps") or data.get("measured_runs"),
            "failed": summary.get("failed_runs", 0),
        }
        if mode == "throughput":
            record["metric"] = summary.get("msg_per_s_median", 0.0)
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
            record["metric"] = summary.get("half_rtt_ns_median", 0.0)
            record["min"] = summary.get("half_rtt_ns_min", record["metric"])
            record["max"] = summary.get("half_rtt_ns_max", record["metric"])
            record["unit"] = "ns"
            record["gib"] = None
            record["ns"] = record["metric"]
        else:
            record["metric"] = summary.get("msg_per_s_median", 0.0)
            record["min"] = summary.get("msg_per_s_min", record["metric"])
            record["max"] = summary.get("msg_per_s_max", record["metric"])
            record["unit"] = "msg/s"
            record["gib"] = None
            record["ns"] = summary.get("ns_per_transfer_median")
        records.append(record)
    return records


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


def main() -> int:
    """Print the summary table and write `summary.csv` into the results directory."""
    if len(sys.argv) != REQUIRED_ARGUMENTS:
        print("usage: bench_summary.py RESULTS_DIR", file=sys.stderr)
        return 2
    results_dir = sys.argv[1]
    records = load(results_dir)
    records.sort(key=lambda r: (r["mode"], r["impl"], r["payload"], r["p"], r["c"]))

    print("# Benchmark summary\n")
    print(f"Results: `{Path(results_dir).name}`\n")
    print(
        "Verdicts use the design's mutually exclusive order (win, then "
        "non-inferior, otherwise neither) on point estimates only.  They are "
        "**provisional**: the final gate requires the preregistered 30-pair "
        "block bootstrap with Holm adjustment.\n"
    )
    print(
        "| impl | mode | P/C | payload B | verify | median | min | max | "
        "GiB/s | ns | failed | verdict vs mpmc |"
    )
    print("|---|---|---|---|---|---|---|---|---|---|---|---|")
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
        print(
            f"| {record['impl']} | {record['mode']}{batch} | "
            f"{record['p']}P/{record['c']}C | {record['payload']} | "
            f"{record['verify']} | {metric_text} | {min_text} | {max_text} | "
            f"{gib} | {ns} | {record['failed']} | {verdict(reference, record)} |"
        )

    print("\n## Notes\n")
    print(
        "- Redis/NATS are brokers with different delivery and persistence "
        "semantics; their 4P4C rows are separate, not the 1P1C headline."
    )
    print(
        "- iceoryx2 is fan-out/SPSC at 1P1C and has no competing-consumer "
        "4P4C mode, so no iceoryx2 4P4C row exists."
    )
    print(
        "- Descriptor-only rows are never credited with delivered bytes "
        "(GiB/s is 0 by construction).  They are an ablation, not a win."
    )
    print(
        "- macOS `clock_gettime(CLOCK_MONOTONIC)` on this machine reports "
        "1 us steps; serial latency is measured over a whole run, and "
        "per-batch tails are quantized."
    )

    csv_path = Path(results_dir) / "summary.csv"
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
    print(f"\nCSV: `{csv_path}`")
    return 0


if __name__ == "__main__":
    sys.exit(main())
