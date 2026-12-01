#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Run the large-object comparison matrix.

This runner owns the artifact directory, the command log, the environment
record, and the summary. It never deletes a failed row. Adapters that are not
available are recorded as skipped, not silently omitted.

The harness itself is `bench/large_compare/large_compare`. The iceoryx2
adapter is a Rust binary built by this runner; Redis and NATS endpoints are
passed with `--redis-socket` and `--nats-port`.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shlex
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

SIZES = ["64M", "256M", "1G"]
LARGE_SIZES = ["4G", "8G"]
CHUNKS = ["1M", "4M"]


def parse_list(text: str) -> list[str]:
    return [item.strip() for item in text.split(",") if item.strip()]


def environment() -> dict:
    env = {
        "timestamp": datetime.now(timezone.utc).isoformat(),
        "platform": platform.platform(),
        "machine": platform.machine(),
        "processor": platform.processor(),
        "python": platform.python_version(),
        "cpu_count": os.cpu_count(),
        "git_head": subprocess.run(
            ["git", "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.strip(),
        "git_status": subprocess.run(
            ["git", "status", "--porcelain"],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.splitlines(),
    }
    if os.path.exists("/proc/meminfo"):
        with open("/proc/meminfo", encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("MemTotal:"):
                    env["mem_total"] = line.split()[1] + " kB"
                    break
    if os.path.isdir("/dev/shm"):
        stats = os.statvfs("/dev/shm")
        env["dev_shm_bytes"] = stats.f_bavail * stats.f_frsize
    env["env"] = {
        key: os.environ[key]
        for key in sorted(os.environ)
        if key.startswith(("MPMC_", "LARGE_", "BAZEL_", "CC", "CXX"))
    }
    return env


def build_harness() -> Path:
    result = subprocess.run(
        ["bazel", "build", "-c", "opt", "//bench/large_compare:large_compare"],
        check=False,
    )
    if result.returncode != 0:
        raise SystemExit("could not build the comparison harness")
    path = Path("bazel-bin/bench/large_compare/large_compare")
    if not path.exists():
        raise SystemExit(f"harness not found at {path}")
    return path.resolve()


def build_iceoryx2() -> Path | None:
    manifest = "bench/large_compare/iceoryx2/Cargo.toml"
    try:
        result = subprocess.run(
            ["cargo", "build", "--release", "--manifest-path", manifest],
            check=False,
        )
    except FileNotFoundError:
        return None
    if result.returncode != 0:
        return None
    binary = Path("bench/large_compare/iceoryx2/target/release/large_compare_iceoryx2")
    return binary.resolve() if binary.exists() else None


def append_command(path: Path, command: list[str]) -> None:
    with path.open("a", encoding="utf-8") as handle:
        handle.write(shlex.join(command) + "\n")


def run_row(
    harness: Path,
    adapter: str,
    size: str,
    chunk: str,
    kind: str,
    track: str,
    reps: int,
    warmup: int,
    deadline_ms: int,
    out_dir: Path,
    jsonl: Path,
    commands: Path,
    extra_args: list[str],
) -> int:
    label = f"{adapter}-{kind}-{track}-{size}-{chunk}"
    run_dir = out_dir / "runs" / label
    run_dir.mkdir(parents=True, exist_ok=True)
    log_path = out_dir / "logs" / f"{label}.log"
    command = [
        str(harness),
        "run",
        f"--adapter={adapter}",
        f"--bytes={size}",
        f"--chunk={chunk}",
        f"--kind={kind}",
        f"--track={track}",
        f"--reps={reps}",
        f"--warmup={warmup}",
        f"--deadline-ms={deadline_ms}",
        f"--jsonl={jsonl}",
        f"--artifacts={run_dir}",
        f"--label={label}",
    ] + extra_args
    append_command(commands, command)
    print(f"==> {label}", flush=True)
    before = jsonl.stat().st_size if jsonl.exists() else 0
    started = time.monotonic()
    with log_path.open("a", encoding="utf-8") as log:
        log.write("# " + shlex.join(command) + "\n")
        log.flush()
        result = subprocess.run(command, stdout=log, stderr=log, check=False)
    elapsed = time.monotonic() - started
    after = jsonl.stat().st_size if jsonl.exists() else 0
    if result.returncode != 0 and after == before:
        row = {
            "schema": "large_compare/1",
            "run_id": f"no-row-{label}",
            "adapter": adapter,
            "status": "fail",
            "warmup": False,
            "error": "harness exited without a result row",
            "completion_ns": 0,
            "bytes": 0,
            "chunk": 0,
            "chunks": 0,
            "window": 0,
            "slots": 0,
            "stream_id": "0x0",
            "rep": 0,
            "kind": kind,
            "track": track,
            "family": "",
            "gib_s": 0.0,
        }
        with jsonl.open("a", encoding="utf-8") as handle:
            handle.write(json.dumps(row, sort_keys=True) + "\n")
    print(f"    exit={result.returncode} elapsed={elapsed:.2f}s", flush=True)
    return result.returncode


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adapters", default="mpmc")
    parser.add_argument("--sizes", default=",".join(SIZES))
    parser.add_argument("--chunks", default=",".join(CHUNKS))
    parser.add_argument("--kinds", default="document")
    parser.add_argument("--tracks", default="object,transport")
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--warmup", type=int, default=1)
    parser.add_argument(
        "--prezero",
        action="store_true",
        help="zero the mpmc payload before fill to match the iceoryx2 loan cost",
    )
    parser.add_argument("--deadline-ms", type=int, default=120_000)
    parser.add_argument("--large", action="store_true",
                        help="add 4 GiB and 8 GiB rows at 4 MiB chunks")
    parser.add_argument("--redis-socket", default=os.environ.get("REDIS_SOCKET", ""))
    parser.add_argument("--redis-pid", type=int, default=int(os.environ.get("REDIS_PID", "0")))
    parser.add_argument("--nats-host", default=os.environ.get("NATS_HOST", "127.0.0.1"))
    parser.add_argument("--nats-port", type=int, default=int(os.environ.get("NATS_PORT", "0")))
    parser.add_argument("--nats-pid", type=int, default=int(os.environ.get("NATS_PID", "0")))
    parser.add_argument("--no-build", action="store_true")
    parser.add_argument("--out", type=Path, default=Path(".bench/large-compare"))
    args = parser.parse_args()

    adapters = parse_list(args.adapters)
    sizes = parse_list(args.sizes)
    chunks = parse_list(args.chunks)
    kinds = parse_list(args.kinds)
    tracks = parse_list(args.tracks)
    if args.large:
        sizes += LARGE_SIZES
        if args.deadline_ms == 120_000:
            args.deadline_ms = 600_000

    harness = (
        Path("bazel-bin/bench/large_compare/large_compare").resolve()
        if args.no_build
        else build_harness()
    )
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    out_dir = (args.out / f"{stamp}-{os.getpid()}").resolve()
    for sub in ("logs", "histograms", "runs"):
        (out_dir / sub).mkdir(parents=True, exist_ok=True)

    jsonl = out_dir / "results.jsonl"
    commands = out_dir / "commands.txt"
    manifest = out_dir / "manifest.txt"
    manifest.write_text(
        "\n".join(
            [
                f"harness={harness}",
                f"adapters={','.join(adapters)}",
                f"sizes={','.join(sizes)}",
                f"chunks={','.join(chunks)}",
                f"kinds={','.join(kinds)}",
                f"tracks={','.join(tracks)}",
                f"reps={args.reps}",
                f"warmup={args.warmup}",
                f"prezero={args.prezero}",
                f"large={args.large}",
            ]
        )
        + "\n",
        encoding="utf-8",
    )
    (out_dir / "env.json").write_text(
        json.dumps(environment(), indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )

    iceoryx_binary = build_iceoryx2() if "iceoryx2" in adapters else None

    available = []
    failures = 0
    skipped = 0
    for adapter in adapters:
        reason = ""
        if adapter == "iceoryx2" and iceoryx_binary is None:
            reason = "could not build the Rust adapter"
        elif adapter == "redis" and not args.redis_socket:
            reason = "no --redis-socket"
        elif adapter == "nats" and args.nats_port == 0:
            reason = "no --nats-port"
        elif adapter not in ("mpmc", "iceoryx2", "redis", "nats"):
            reason = "adapter is not available in this build"
        if reason:
            skipped += 1
            row = {
                "schema": "large_compare/1",
                "run_id": f"skip-{adapter}",
                "adapter": adapter,
                "status": "skip",
                "warmup": False,
                "error": reason,
                "completion_ns": 0,
                "bytes": 0,
                "chunk": 0,
                "chunks": 0,
                "window": 0,
                "slots": 0,
                "stream_id": "0x0",
                "rep": 0,
                "kind": "",
                "track": "",
                "family": "",
                "gib_s": 0.0,
            }
            with jsonl.open("a", encoding="utf-8") as handle:
                handle.write(json.dumps(row, sort_keys=True) + "\n")
            print(f"==> {adapter}: skipped ({reason})", flush=True)
        else:
            available.append(adapter)

    # Interleave adapters within each object/chunk/track row so slow drift does
    # not systematically favor one implementation.
    for size in sizes:
        chunk_list = ["4M"] if size in LARGE_SIZES else chunks
        for chunk in chunk_list:
            for kind in kinds:
                for track in tracks:
                    row_reps = (
                        min(args.reps, 3)
                        if size in LARGE_SIZES
                        else args.reps
                    )
                    # Interleave adapters per repetition, not in adapter
                    # blocks, so thermal drift does not favor one side.
                    for rep in range(row_reps):
                        order = (
                            list(available)
                            if rep % 2 == 0
                            else list(reversed(available))
                        )
                        for adapter in order:
                            if adapter == "iceoryx2":
                                extra = [f"--iceoryx-binary={iceoryx_binary}"]
                            elif adapter == "redis":
                                extra = [f"--redis-socket={args.redis_socket}"]
                                if args.redis_pid:
                                    extra.append(f"--server-pid={args.redis_pid}")
                            elif adapter == "nats":
                                extra = [
                                    f"--nats-host={args.nats_host}",
                                    f"--nats-port={args.nats_port}",
                                ]
                                if args.nats_pid:
                                    extra.append(f"--server-pid={args.nats_pid}")
                            else:
                                extra = []
                            if args.prezero:
                                extra.append("--prezero")
                            extra.append(f"--rep-index={rep}")
                            warmup = args.warmup if rep == 0 else 0
                            code = run_row(
                                harness,
                                adapter,
                                size,
                                chunk,
                                kind,
                                track,
                                1,
                                warmup,
                                args.deadline_ms,
                                out_dir,
                                jsonl,
                                commands,
                                extra,
                            )
                            if code != 0:
                                failures += 1

    summary_csv = out_dir / "summary.csv"
    summary_md = out_dir / "summary.md"
    summary = subprocess.run(
        [
            sys.executable,
            "tools/summarize_large_compare.py",
            str(jsonl),
            "--csv",
            str(summary_csv),
            "--md",
            str(summary_md),
        ],
        check=False,
    )
    print(f"artifacts: {out_dir}")
    print(f"harness rows: {jsonl}")
    print(f"summary: {summary_md}")
    if failures or skipped or summary.returncode != 0:
        print(
            f"failures={failures} skipped={skipped} "
            f"summary_exit={summary.returncode}",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
