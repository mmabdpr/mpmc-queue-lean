#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Run the large-object comparison matrix.

This runner owns the artifact directory, the command log, the environment
record, the plan, and the summary. It never deletes a failed row. Adapters that
are not available are recorded as skipped, not silently omitted.

The harness itself is `bench/large_compare/large_compare`. The iceoryx2
adapter is a Rust binary built by this runner with
`cargo build --release --locked`; a build failure is recorded and skips that
adapter. Redis and NATS endpoints are passed with `--redis-socket` and
`--nats-port`.

`--streams=1` keeps the interleaved single-stream matrix: each repetition is a
separate harness invocation. `--streams=4` launches four independent one-rep
`large_compare run` processes per cell behind a 64-byte mmap barrier, waits
for every stream's ready bit, sets `go`, and derives the aggregate from
`max(finished_ns) - min(started_ns)`. A failed stream fails the cell; a
passing subset is never reported as a four-stream result. `--warmup>0` runs a
separate four-stream warmup cell (`--reps=0 --warmup=1`) and never mixes it
into the measured aggregate. The per-worker endpoint pre-touch remains setup,
not a result row.

The runner exits nonzero on any failed attempt, any skipped requested adapter,
or a summary error, including an unreconciled plan.
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import mmap
import os
import platform
import re
import shlex
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import suppress
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, BinaryIO, TextIO

# Parsed JSON rows are field-checked at their boundary, so their values stay
# dynamic while the container shape is fixed.
type JsonObject = dict[str, Any]

SIZES = ["64M", "256M", "1G"]
LARGE_SIZES = ["4G", "8G"]
CHUNKS = ["1M", "4M"]

BARRIER_MAGIC = 0x4C43424152524931
BARRIER_VERSION = 1
BARRIER_BYTES = 4096
BARRIER_OFF_MAGIC = 0
BARRIER_OFF_VERSION = 8
BARRIER_OFF_COUNT = 12
BARRIER_OFF_READY = 16
BARRIER_OFF_GO = 24
BARRIER_OFF_ABORT = 32


def parse_list(text: str) -> list[str]:
    return [item.strip() for item in text.split(",") if item.strip()]


def parse_size(text: str) -> int:
    """Match bench/large_compare/common/stats.h parse_size_arg."""
    match = re.fullmatch(r"([0-9]+)([kKmMgG]?)([iI]?)([bB]?)", text)
    if not match:
        raise ValueError(f"invalid size: {text}")
    value = int(match.group(1))
    if value == 0:
        raise ValueError(f"invalid size: {text}")
    suffix = match.group(2).lower()
    multiplier = {"": 1, "k": 1 << 10, "m": 1 << 20, "g": 1 << 30}[suffix]
    return value * multiplier


def next_pow2(value: int) -> int:
    if value <= 1:
        return 1
    return 1 << (value - 1).bit_length()


def credit_window(chunks: int) -> int:
    window = max(2, chunks // 4)
    window = min(window, 8)
    return min(window, chunks)


def slots_for(window: int) -> int:
    return max(2, next_pow2(window + 1))


def fnv1a64(text: str) -> int:
    value = 0xCBF29CE484222325
    for byte in text.encode("utf-8"):
        value ^= byte
        value = (value * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def cell_seed(
    bytes_: int, chunk: int, kind: str, track: str, prezero: bool, rep: int
) -> int:
    """Adapter- and PID-independent seed for a paired cell."""
    key = f"large_compare|{bytes_}|{chunk}|{kind}|{track}|{int(prezero)}|{rep}"
    value = fnv1a64(key)
    return value or 1


WARMUP_SEED_XOR = 0x5BD1E9955BD1E995


def stream_seed(base: int, index: int) -> int:
    value = (base + index) & 0xFFFFFFFFFFFFFFFF
    return value or 1


def measured_or_warmup_seed(base: int, index: int, warmup: bool) -> int:
    value = stream_seed(base, index)
    return (value ^ WARMUP_SEED_XOR) if warmup else value


def seed_hex(value: int) -> str:
    return f"0x{value:016x}"


def parse_stream_id(value: object) -> int | None:
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        try:
            return int(value, 0)
        except ValueError:
            return None
    return None


def command_output(command: list[str], timeout: float = 10.0) -> str | None:
    try:
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            command,
            capture_output=True,
            text=True,
            check=False,
            timeout=timeout,
        )
    except (FileNotFoundError, subprocess.TimeoutExpired):
        return None
    text = (result.stdout or result.stderr or "").strip()
    return text if result.returncode == 0 and text else None


def parse_info_fields(text: str) -> dict[str, str]:
    fields: dict[str, str] = {}
    for line in text.splitlines():
        if not line or line.startswith("#") or ":" not in line:
            continue
        key, value = line.split(":", 1)
        fields[key.strip()] = value.strip()
    return fields


def redis_command(
    socket_path: str, command: bytes, timeout: float = 2.0
) -> bytes | None:
    if not socket_path:
        return None
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(timeout)
            sock.connect(socket_path)
            sock.sendall(command)
            with sock.makefile("rb") as handle:
                line = handle.readline()
                if not line or not line.startswith(b"$"):
                    return None
                length = int(line[1:].strip())
                if length < 0:
                    return b""
                data = handle.read(length)
                handle.read(2)
                return data
    except (OSError, ValueError):
        return None


def redis_environment(socket_path: str) -> JsonObject:
    result: dict[str, object] = {
        "socket": socket_path or "N/A",
        "version": "N/A",
        "used_memory_peak": "N/A",
        "used_memory_peak_human": "N/A",
        "maxmemory": "N/A",
        "maxmemory_policy": "N/A",
        "maxmemory_note": (
            "operator-configured INFO value; not exercised or enforced by this run"
        ),
    }
    if not socket_path:
        result["error"] = "no --redis-socket"
        return result
    server = redis_command(socket_path, b"INFO server\r\n")
    memory = redis_command(socket_path, b"INFO memory\r\n")
    if server is None or memory is None:
        result["error"] = "could not query Redis INFO over the Unix socket"
        return result
    server_fields = parse_info_fields(server.decode("utf-8", "replace"))
    memory_fields = parse_info_fields(memory.decode("utf-8", "replace"))
    result["version"] = server_fields.get("redis_version", "N/A")
    for key in (
        "used_memory_peak",
        "used_memory_peak_human",
        "maxmemory",
        "maxmemory_policy",
    ):
        if key in memory_fields:
            result[key] = memory_fields[key]
    return result


def nats_environment(host: str, port: int) -> JsonObject:
    result: dict[str, object] = {
        "host": host,
        "port": port,
        "version": "N/A",
        "server_id": "N/A",
        "max_payload": "N/A",
        "max_pending": "N/A",
        "max_control_line": "N/A",
        "auth_required": "N/A",
        "tls_required": "N/A",
    }
    if port == 0:
        result["error"] = "no --nats-port"
        return result
    try:
        with socket.create_connection((host, port), timeout=2.0) as sock:
            sock.settimeout(2.0)
            data = b""
            while b"\r\n" not in data:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
    except OSError as error:
        result["error"] = f"could not query NATS INFO: {error}"
        return result
    line = data.split(b"\r\n", 1)[0]
    if not line.startswith(b"INFO "):
        result["error"] = "NATS did not send an INFO line"
        return result
    try:
        info = json.loads(line[5:].decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        result["error"] = f"malformed NATS INFO: {error}"
        return result
    for source, target in (
        ("version", "version"),
        ("server_id", "server_id"),
        ("max_payload", "max_payload"),
        ("max_pending", "max_pending"),
        ("max_control_line", "max_control_line"),
        ("auth_required", "auth_required"),
        ("tls_required", "tls_required"),
    ):
        if source in info:
            result[target] = info[source]
    return result


def file_digest(path: Path) -> str:
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except OSError:
        return "N/A"


def environment(
    redis_socket: str,
    nats_host: str,
    nats_port: int,
    harness: Path,
    iceoryx_build: JsonObject,
) -> JsonObject:
    git_head = command_output(["git", "rev-parse", "HEAD"])
    git_status_text: str | None = None
    git_status_ok = False
    try:
        probe = subprocess.run(
            ["git", "status", "--porcelain"],  # noqa: S607 - git is on PATH
            capture_output=True,
            text=True,
            check=False,
            timeout=10,
        )
    except (FileNotFoundError, subprocess.TimeoutExpired):
        probe = None
    if probe is not None and probe.returncode == 0:
        git_status_ok = True
        git_status_text = (probe.stdout or "").strip()
    cpu_model = "N/A"
    if sys.platform == "darwin":
        cpu_model = (
            command_output(["sysctl", "-n", "machdep.cpu.brand_string"]) or "N/A"
        )
    elif Path("/proc/cpuinfo").exists():
        try:
            with Path("/proc/cpuinfo").open(encoding="utf-8") as handle:
                for line in handle:
                    if line.startswith("model name"):
                        cpu_model = line.split(":", 1)[1].strip()
                        break
        except OSError:
            pass
    governor = "N/A"
    governor_path = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    try:
        if governor_path.exists():
            governor = governor_path.read_text(encoding="utf-8").strip()
    except OSError:
        pass
    affinity: object = "N/A"
    if hasattr(os, "sched_getaffinity"):
        with suppress(OSError):
            affinity = sorted(os.sched_getaffinity(0))
    cc = os.environ.get("CC", "cc")
    try:
        cc_command = shlex.split(cc)
    except ValueError:
        cc_command = ["cc"]
    cc_version = command_output([*cc_command, "--version"])
    if cc_version is None:
        cc_version = command_output(["cc", "--version"])
    env = {
        "timestamp": datetime.now(UTC).isoformat(),
        "platform": platform.platform(),
        "machine": platform.machine(),
        "processor": platform.processor(),
        "python": platform.python_version(),
        "cpu_count": os.cpu_count(),
        "cpu_model": cpu_model,
        "cpu_governor": governor,
        "cpu_affinity": affinity,
        "git_head": git_head or "N/A",
        "git_dirty": (bool(git_status_text) if git_status_ok else None),
        "git_status_query": "ok" if git_status_ok else "failed",
        "git_status": (git_status_text.splitlines() if git_status_text else []),
        "build": {
            "cc": cc_version or "N/A",
            "cargo": command_output(["cargo", "--version"]) or "N/A",
            "bazel": command_output(["bazel", "--version"]) or "N/A",
            "iceoryx2": iceoryx_build,
        },
        "harness": str(harness),
        "harness_sha256": file_digest(harness),
        "broker": {
            "redis": redis_environment(redis_socket),
            "nats": nats_environment(nats_host, nats_port),
        },
        "env": {
            key: os.environ[key]
            for key in sorted(os.environ)
            if key.startswith(("MPMC_", "LARGE_", "BAZEL_", "CC", "CXX"))
        },
    }
    if Path("/proc/meminfo").exists():
        try:
            with Path("/proc/meminfo").open(encoding="utf-8") as handle:
                for line in handle:
                    if line.startswith("MemTotal:"):
                        env["mem_total"] = line.split()[1] + " kB"
                        break
        except OSError:
            pass
    dev_shm = Path("/dev/shm")  # noqa: S108 - fixed shared-memory mount
    if dev_shm.is_dir():
        stats = os.statvfs(dev_shm)
        env["dev_shm_bytes"] = stats.f_bavail * stats.f_frsize
    return env


def build_harness(out_dir: Path) -> Path:
    log_path = out_dir / "logs" / "build-harness.log"
    command = ["bazel", "build", "-c", "opt", "//bench/large_compare:large_compare"]
    with log_path.open("w", encoding="utf-8") as log:
        log.write("# " + shlex.join(command) + "\n")
        log.flush()
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            command, stdout=log, stderr=log, check=False
        )
    if result.returncode != 0:
        raise SystemExit("could not build the comparison harness")
    path = Path("bazel-bin/bench/large_compare/large_compare")
    if not path.exists():
        raise SystemExit(f"harness not found at {path}")
    return path.resolve()


def build_iceoryx2(
    out_dir: Path, no_build: bool = False
) -> tuple[Path | None, JsonObject]:
    manifest = "bench/large_compare/iceoryx2/Cargo.toml"
    command = ["cargo", "build", "--release", "--locked", "--manifest-path", manifest]
    binary = Path("bench/large_compare/iceoryx2/target/release/large_compare_iceoryx2")
    record: dict[str, object]
    if no_build:
        record = {
            "command": "none (--no-build)",
            "returncode": None,
            "status": "prebuilt" if binary.exists() else "prebuilt binary missing",
        }
        if not binary.exists():
            return None, record
        record["binary_sha256"] = file_digest(binary)
        return binary.resolve(), record
    record = {
        "command": shlex.join(command),
        "returncode": None,
        "status": "not built",
    }
    log_path = out_dir / "logs" / "build-iceoryx2.log"
    try:
        with log_path.open("w", encoding="utf-8") as log:
            log.write("# " + shlex.join(command) + "\n")
            log.flush()
            result = subprocess.run(  # noqa: S603 - fixed argv, no shell
                command, stdout=log, stderr=log, check=False
            )
    except FileNotFoundError:
        record["status"] = "cargo not found"
        return None, record
    record["returncode"] = result.returncode
    if result.returncode != 0:
        record["status"] = f"build failed with exit {result.returncode}"
        return None, record
    if not binary.exists():
        record["status"] = f"binary missing at {binary}"
        return None, record
    record["status"] = "ok"
    record["binary_sha256"] = file_digest(binary)
    return binary.resolve(), record


def append_command(path: Path, command: list[str]) -> None:
    with path.open("a", encoding="utf-8") as handle:
        handle.write(shlex.join(command) + "\n")


def read_appended(path: Path, offset: int) -> list[JsonObject]:
    if not path.exists():
        return []
    with path.open("rb") as handle:
        handle.seek(offset)
        data = handle.read()
    rows = []
    for number, line in enumerate(data.splitlines(), 1):
        if not line.strip():
            continue
        try:
            parsed = json.loads(
                line,
                parse_constant=lambda value: (_ for _ in ()).throw(
                    ValueError(f"non-finite JSON constant {value}")
                ),
            )
        except (json.JSONDecodeError, UnicodeDecodeError, ValueError) as error:
            # A killed stream can leave a torn trailing line. Preserve the
            # parsed rows, report the damage, and let plan reconciliation fail
            # the cell instead of aborting the whole matrix.
            print(
                f"warning: {path}: appended line {number}: {error}",
                file=sys.stderr,
            )
            rows.append(
                {
                    "schema": "large_compare/1",
                    "status": "fail",
                    "warmup": False,
                    "error": f"malformed JSONL line {number}: {error}",
                    "malformed": True,
                }
            )
            continue
        if not isinstance(parsed, dict):
            rows.append(
                {
                    "schema": "large_compare/1",
                    "status": "fail",
                    "warmup": False,
                    "error": f"JSONL line {number} is not an object",
                    "malformed": True,
                }
            )
            continue
        rows.append(parsed)
    return rows


def expected_geometry(bytes_: int, chunk: int) -> tuple[int, int]:
    chunks = (bytes_ + chunk - 1) // chunk
    return chunks, credit_window(chunks)


def row_identity_problems(
    row: JsonObject,
    adapter: str,
    kind: str,
    track: str,
    bytes_: int,
    chunk: int,
    rep: int,
    seed: int,
    prezero: bool,
    streams: int,
    index: int = 0,
    warmup: bool = False,
) -> list[str]:
    """Check a harness row before its metadata is normalized or rewritten."""
    expected_chunks, expected_window = expected_geometry(bytes_, chunk)
    problems = []
    for field, expected in (
        ("schema", "large_compare/1"),
        ("adapter", adapter),
        ("kind", kind),
        ("track", track),
        ("bytes", bytes_),
        ("chunk", chunk),
        ("chunks", expected_chunks),
        ("window", expected_window),
        ("prezero", bool(prezero)),
        ("stream_count", streams),
        ("stream_index", index),
        ("rep", rep),
    ):
        if field not in row:
            problems.append(f"{field} is missing; expected {expected}")
        elif row[field] != expected:
            problems.append(f"{field}={row[field]} expected {expected}")
    slots = row.get("slots")
    if not isinstance(slots, int) or isinstance(slots, bool) or slots <= 0:
        problems.append(f"slots={slots!r} is not a positive integer")
    raw_seed = row.get("stream_id")
    if "stream_id" not in row:
        problems.append(f"stream_id is missing; expected {seed_hex(seed)}")
    elif parse_stream_id(raw_seed) != seed:
        problems.append(f"stream_id={raw_seed} expected {seed_hex(seed)}")
    if "warmup" not in row or not isinstance(row["warmup"], bool):
        problems.append(f"warmup is missing or not boolean; expected {warmup}")
    elif row["warmup"] != warmup:
        problems.append(f"warmup={row['warmup']} expected {warmup}")
    return problems


def base_row(
    adapter: str,
    kind: str,
    track: str,
    bytes_: int,
    chunk: int,
    rep: int,
    seed: int,
    label: str,
    error: str,
) -> JsonObject:
    chunks = (bytes_ + chunk - 1) // chunk
    window = credit_window(chunks)
    return {
        "schema": "large_compare/1",
        "run_id": f"no-row-{label}",
        "label": label,
        "adapter": adapter,
        "family": (
            "shared-memory" if adapter in ("mpmc", "iceoryx2") else "brokered-socket"
        ),
        "kind": kind,
        "track": track,
        "prezero": False,
        "bytes": bytes_,
        "chunk": chunk,
        "chunks": chunks,
        "window": window,
        "slots": slots_for(window),
        "stream_id": seed_hex(seed),
        "rep": rep,
        "warmup": False,
        "status": "fail",
        "error": error,
        "completion_ns": 0,
        "gib_s": 0.0,
        "config": {},
    }


def append_validated_rows(path: Path, rows: list[JsonObject]) -> None:
    """Append only validated rows, with signals blocked during the write."""
    old_mask = None
    if hasattr(signal, "pthread_sigmask"):
        old_mask = signal.pthread_sigmask(
            signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM}
        )
    try:
        with path.open("a", encoding="utf-8") as handle:
            for row in rows:
                handle.write(json.dumps(row, sort_keys=True, allow_nan=False) + "\n")
    except (OSError, ValueError) as error:
        raise RuntimeError(
            f"could not append validated rows to {path}: {error}"
        ) from error
    finally:
        if old_mask is not None:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


def run_row(
    harness: Path,
    adapter: str,
    size: str,
    chunk: str,
    kind: str,
    track: str,
    rep: int,
    warmup: int,
    deadline_ms: int,
    seed: int,
    prezero: bool,
    out_dir: Path,
    jsonl: Path,
    commands: Path,
    extra_args: list[str],
) -> bool:
    bytes_ = parse_size(size)
    chunk_bytes = parse_size(chunk)
    label = f"{adapter}-{kind}-{track}-{size}-{chunk}-r{rep}"
    run_dir = out_dir / "runs" / label
    run_dir.mkdir(parents=True, exist_ok=True)
    attempt_jsonl = run_dir / "attempt.jsonl"
    if attempt_jsonl.exists():
        attempt_jsonl.unlink()
    log_path = out_dir / "logs" / f"{label}.log"
    command = [
        str(harness),
        "run",
        f"--adapter={adapter}",
        f"--bytes={bytes_}",
        f"--chunk={chunk_bytes}",
        f"--kind={kind}",
        f"--track={track}",
        "--reps=1",
        f"--warmup={warmup}",
        f"--deadline-ms={deadline_ms}",
        f"--jsonl={attempt_jsonl}",
        f"--artifacts={run_dir}",
        f"--label={label}",
        f"--rep-index={rep}",
        f"--stream-id={seed_hex(seed)}",
        *extra_args,
    ]
    append_command(commands, command)
    print(f"==> {label}", flush=True)
    started = time.monotonic()
    with log_path.open("a", encoding="utf-8") as log:
        log.write("# " + shlex.join(command) + "\n")
        log.flush()
        processes: list[subprocess.Popen[bytes]] = []
        try:
            process = spawn_tracked(command, log, log, processes)
            returncode = process.wait()
        except KeyboardInterrupt:
            terminate_group(processes)
            raise
    elapsed = time.monotonic() - started
    appended = read_appended(attempt_jsonl, 0)
    measured = [row for row in appended if not row.get("warmup")]
    warmups = [row for row in appended if row.get("warmup")]
    problems = []
    if len(measured) != 1:
        problems.append(f"wrote {len(measured)} measured rows; expected 1")
    expected_warmups = 1 if warmup else 0
    if len(warmups) != expected_warmups:
        problems.append(
            f"wrote {len(warmups)} warmup rows; expected {expected_warmups}"
        )
    if returncode != 0:
        problems.append(f"worker exited with {returncode}")
    if len(measured) == 1:
        problems.extend(
            row_identity_problems(
                measured[0],
                adapter,
                kind,
                track,
                bytes_,
                chunk_bytes,
                rep,
                seed,
                prezero,
                1,
                0,
                warmup=False,
            )
        )
    if len(warmups) == 1:
        problems.extend(
            row_identity_problems(
                warmups[0],
                adapter,
                kind,
                track,
                bytes_,
                chunk_bytes,
                rep,
                measured_or_warmup_seed(seed, 0, True),
                prezero,
                1,
                0,
                warmup=True,
            )
        )
    for row in measured:
        if row.get("status") != "pass":
            problems.append(f"measured status is {row.get('status')!r}")
        if row.get("error"):
            problems.append(f"measured error is {row.get('error')!r}")
        completion = row.get("completion_ns")
        if (
            not isinstance(completion, int)
            or isinstance(completion, bool)
            or completion <= 0
        ):
            problems.append("measured completion_ns is not a positive integer")
    problems.extend(
        f"warmup status is {row.get('status')!r}"
        for row in warmups
        if row.get("status") not in ("pass", "warmup")
    )
    if problems:
        reason = "row contract: " + "; ".join(problems)
        if attempt_jsonl.exists():
            try:
                rejected = attempt_jsonl.read_bytes()
                if rejected:
                    with (run_dir / "rejected.jsonl").open("ab") as handle:
                        handle.write(rejected)
            except OSError:
                pass
        row = base_row(
            adapter, kind, track, bytes_, chunk_bytes, rep, seed, label, reason
        )
        row["prezero"] = prezero
        row["streams"] = 1
        row["aggregate"] = False
        row["component"] = False
        append_validated_rows(jsonl, [row])
        measured_passed = False
    else:
        append_validated_rows(jsonl, measured + warmups)
        measured_passed = True
    passed = (
        returncode == 0
        and measured_passed
        and len(measured) == 1
        and all(row.get("status") == "pass" for row in measured)
        and all(row.get("status") in ("pass", "warmup") for row in warmups)
    )
    print(f"    exit={returncode} elapsed={elapsed:.2f}s", flush=True)
    return passed


def barrier_create(path: Path, count: int) -> tuple[mmap.mmap, BinaryIO]:
    """Create a barrier file exclusively; a later join must never reuse it."""
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)
    handle = os.fdopen(fd, "r+b", buffering=0)
    try:
        os.ftruncate(handle.fileno(), BARRIER_BYTES)
        mapping = mmap.mmap(handle.fileno(), BARRIER_BYTES)
        mapping[:] = b"\x00" * BARRIER_BYTES
        struct.pack_into("<Q", mapping, BARRIER_OFF_MAGIC, BARRIER_MAGIC)
        struct.pack_into("<I", mapping, BARRIER_OFF_VERSION, BARRIER_VERSION)
        struct.pack_into("<I", mapping, BARRIER_OFF_COUNT, count)
        mapping.flush()
    except BaseException:
        handle.close()
        with suppress(OSError):
            path.unlink()
        raise
    return mapping, handle


def barrier_value(mapping: mmap.mmap, offset: int, fmt: str) -> int:
    return int(struct.unpack_from(fmt, mapping, offset)[0])


def barrier_command(harness: Path, path: Path, count: int, op: str) -> int | None:
    """Use the harness's atomic barrier transition, never a Python store."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            [
                str(harness),
                "barrier",
                "--file",
                str(path),
                "--count",
                str(count),
                "--op",
                op,
            ],
            capture_output=True,
            text=True,
            check=False,
            timeout=10,
        )
    except subprocess.TimeoutExpired as error:
        raise RuntimeError(f"barrier {op} timed out") from error
    if result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip()
        raise RuntimeError(f"barrier {op} failed: {detail or result.returncode}")
    if op == "go":
        try:
            return int(result.stdout.strip())
        except ValueError as error:
            raise RuntimeError("barrier go did not report a timestamp") from error
    return None


def spawn_tracked(
    command: list[str],
    stdout: TextIO,
    stderr: TextIO,
    processes: list[subprocess.Popen[bytes]],
) -> subprocess.Popen[bytes]:
    """Spawn without allowing a signal to leave an unregistered child."""
    blocked = {signal.SIGINT, signal.SIGTERM}
    old_mask = None
    if hasattr(signal, "pthread_sigmask"):
        old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, blocked)
    restore = None
    if old_mask is not None:

        def restore() -> None:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)

    try:
        process = subprocess.Popen(  # noqa: S603 - fixed argv, no shell
            command,
            stdout=stdout,
            stderr=stderr,
            start_new_session=True,
            preexec_fn=restore,  # noqa: PLW1509 - restores the child signal mask
        )
        processes.append(process)
        return process
    finally:
        if old_mask is not None:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


def terminate_group(processes: list[subprocess.Popen[bytes]]) -> None:
    """Block a second interrupt while the supervisor is retired."""
    old_mask = None
    if hasattr(signal, "pthread_sigmask"):
        old_mask = signal.pthread_sigmask(
            signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM}
        )
    try:
        terminate_group_unmasked(processes)
    finally:
        if old_mask is not None:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


def terminate_group_unmasked(processes: list[subprocess.Popen[bytes]]) -> None:
    """Let each supervisor retire endpoints, then force the process group."""
    for process in processes:
        if process.poll() is None:
            with suppress(ProcessLookupError, PermissionError):
                os.kill(process.pid, signal.SIGTERM)
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        if all(process.poll() is not None for process in processes):
            break
        time.sleep(0.02)
    for process in processes:
        with suppress(ProcessLookupError, PermissionError):
            os.killpg(process.pid, signal.SIGTERM)
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        if all(process.poll() is not None for process in processes):
            break
        time.sleep(0.02)
    for process in processes:
        with suppress(ProcessLookupError, PermissionError):
            os.killpg(process.pid, signal.SIGKILL)
    for process in processes:
        with suppress(subprocess.TimeoutExpired):
            process.wait(timeout=5)


def stream_command(
    harness: Path,
    adapter: str,
    bytes_: int,
    chunk: int,
    kind: str,
    track: str,
    rep: int,
    index: int,
    count: int,
    barrier_path: Path,
    seed: int,
    deadline_ms: int,
    reps: int,
    warmup: int,
    jsonl: Path,
    artifacts: Path,
    label: str,
    extra_args: list[str],
) -> list[str]:
    return [
        str(harness),
        "run",
        f"--adapter={adapter}",
        f"--bytes={bytes_}",
        f"--chunk={chunk}",
        f"--kind={kind}",
        f"--track={track}",
        f"--reps={reps}",
        f"--warmup={warmup}",
        f"--deadline-ms={deadline_ms}",
        f"--stream-index={index}",
        f"--stream-count={count}",
        f"--barrier-file={barrier_path}",
        f"--stream-id={seed_hex(seed)}",
        f"--rep-index={rep}",
        f"--jsonl={jsonl}",
        f"--artifacts={artifacts}",
        f"--label={label}",
        *extra_args,
    ]


def aggregate_row(
    adapter: str,
    family: str,
    kind: str,
    track: str,
    prezero: bool,
    bytes_: int,
    chunk: int,
    rep: int,
    label: str,
    base_seed: int,
    rows: list[JsonObject],
    warmup: bool,
    failure: str,
    go_ns: int = 0,
) -> JsonObject:
    chunks = (bytes_ + chunk - 1) // chunk
    window = credit_window(chunks)
    slots = slots_for(window)
    stream0 = rows[0] if rows else {}
    if stream0.get("chunks"):
        chunks = int(stream0["chunks"])
    if stream0.get("window"):
        window = int(stream0["window"])
    if stream0.get("slots"):
        slots = int(stream0["slots"])
    aggregate_bytes = bytes_ * 4
    pass_ = (
        not failure
        and len(rows) == 4
        and all(row.get("status") == "pass" for row in rows)
        and all(bool(row.get("warmup")) == warmup for row in rows)
    )
    started = 0
    finished = 0
    makespan = 0
    barrier_wait = 0
    start_skew = 0
    if pass_:
        starts = [int(row.get("started_ns", 0)) for row in rows]
        finishes = [int(row.get("finished_ns", 0)) for row in rows]
        if min(starts) <= 0 or min(finishes) <= 0 or max(finishes) <= min(starts):
            pass_ = False
            failure = (
                "harness rows are missing started_ns/finished_ns "
                "(four-stream contract mismatch)"
            )
        else:
            started = min(starts)
            finished = max(finishes)
            makespan = finished - started
            start_skew = max(starts) - min(starts)
            barrier_wait = max(int(row.get("barrier_wait_ns", 0)) for row in rows)
    return {
        "schema": "large_compare/1",
        "run_id": f"{label}-aggregate",
        "label": label,
        "adapter": adapter,
        "family": family,
        "kind": kind,
        "track": track,
        "prezero": prezero,
        "bytes": aggregate_bytes,
        "per_stream_bytes": bytes_,
        "per_stream_chunks": chunks,
        "per_stream_window": window,
        "per_stream_slots": slots,
        "geometry_scope": "chunks/window/slots are per stream; bytes is total",
        "chunk": chunk,
        "chunks": chunks,
        "window": window,
        "slots": slots,
        "stream_id": seed_hex(base_seed),
        "rep": rep,
        "warmup": warmup,
        "status": "pass" if pass_ else "fail",
        "error": "" if pass_ else (failure or "four-stream aggregate failed"),
        "completion_ns": makespan,
        "started_ns": started,
        "finished_ns": finished,
        "barrier_go_ns": go_ns,
        "start_skew_ns": start_skew,
        "barrier_wait_ns": barrier_wait,
        "gib_s": (aggregate_bytes / (makespan * 1e-9 * (1 << 30)) if makespan else 0.0),
        "streams": 4,
        "stream_count": 4,
        "aggregate": True,
        "component": False,
        "config": stream0.get("config", {}),
    }


def synthetic_component(
    adapter: str,
    kind: str,
    track: str,
    bytes_: int,
    chunk: int,
    rep: int,
    index: int,
    seed: int,
    label: str,
    error: str,
    prezero: bool,
    warmup: bool,
) -> JsonObject:
    row = base_row(adapter, kind, track, bytes_, chunk, rep, seed, label, error)
    if adapter == "iceoryx2":
        row["slots"] = row["window"] + 1
    row.update(
        {
            "streams": 4,
            "stream_count": 4,
            "stream_index": index,
            "aggregate": False,
            "component": True,
            "prezero": prezero,
            "warmup": warmup,
        }
    )
    return row


def run_four_stream_attempt(
    harness: Path,
    adapter: str,
    size: str,
    chunk: str,
    kind: str,
    track: str,
    rep: int,
    warmup: bool,
    seed_base: int,
    prezero: bool,
    deadline_ms: int,
    barrier_timeout_s: float,
    out_dir: Path,
    commands: Path,
    extra_args: list[str],
) -> tuple[bool, JsonObject, list[JsonObject]]:
    """Run one four-stream attempt and return (passed, aggregate, components)."""
    bytes_ = parse_size(size)
    chunk_bytes = parse_size(chunk)
    suffix = "-warmup" if warmup else ""
    label = f"{adapter}-{kind}-{track}-{size}-{chunk}-r{rep}{suffix}"
    attempt_dir = out_dir / "runs" / label
    attempt_dir.mkdir(parents=True, exist_ok=True)
    barrier_path = attempt_dir / "barrier.bin"
    mapping, handle = barrier_create(barrier_path, 4)
    processors: list[subprocess.Popen[bytes]] = []
    logs: list[TextIO] = []
    jsonls = [attempt_dir / f"stream{index}.jsonl" for index in range(4)]
    for path in jsonls:
        if path.exists():
            path.unlink()
    failure = ""
    go_ns = 0
    released = False
    try:
        for index in range(4):
            artifact_dir = attempt_dir / f"stream{index}"
            artifact_dir.mkdir(parents=True, exist_ok=True)
            seed = stream_seed(seed_base, index)
            command = stream_command(
                harness,
                adapter,
                bytes_,
                chunk_bytes,
                kind,
                track,
                rep,
                index,
                4,
                barrier_path,
                seed,
                deadline_ms,
                0 if warmup else 1,
                1 if warmup else 0,
                jsonls[index],
                artifact_dir,
                f"{label}-s{index}",
                extra_args,
            )
            append_command(commands, command)
            log = (out_dir / "logs" / f"{label}-s{index}.log").open(
                "a", encoding="utf-8"
            )
            log.write("# " + shlex.join(command) + "\n")
            log.flush()
            logs.append(log)
            spawn_tracked(command, log, log, processors)
        print(f"==> {label} (4 streams)", flush=True)

        ready_mask = (1 << 4) - 1
        deadline = time.monotonic() + barrier_timeout_s
        exited = False
        while True:
            if barrier_value(mapping, BARRIER_OFF_READY, "<Q") == ready_mask:
                break
            if any(process.poll() is not None for process in processors):
                failure = "a stream exited before the start barrier"
                exited = True
                break
            if time.monotonic() >= deadline:
                failure = "streams did not become ready before the barrier deadline"
                break
            time.sleep(0.005)
        if not exited and not failure:
            # Abort wins over go; the native helper performs one atomic
            # terminal transition for release versus abort.
            if barrier_value(mapping, BARRIER_OFF_ABORT, "<Q") != 0:
                failure = "a stream aborted before the start barrier"
            else:
                try:
                    released_ns = barrier_command(harness, barrier_path, 4, "go")
                except (OSError, RuntimeError) as error:
                    failure = f"start barrier release failed: {error}"
                else:
                    if released_ns is None:
                        failure = (
                            "start barrier release failed: "
                            "barrier go did not report a timestamp"
                        )
                    else:
                        go_ns = released_ns
                        released = True
        if not failure and not exited:
            deadline = time.monotonic() + (deadline_ms / 1000.0) + 60.0
            while True:
                failed_streams = [
                    process.returncode
                    for process in processors
                    if process.poll() is not None
                    and process.returncode not in (0, None)
                ]
                if failed_streams:
                    failure = "stream process exited with " + ", ".join(
                        str(code) for code in failed_streams
                    )
                    break
                if all(process.poll() is not None for process in processors):
                    break
                if time.monotonic() >= deadline:
                    failure = "streams did not finish before the deadline"
                    break
                time.sleep(0.005)
        elif failure and not released:
            with suppress(OSError, RuntimeError, subprocess.SubprocessError):
                barrier_command(harness, barrier_path, 4, "abort")
        terminate_group(processors)
        for process in processors:
            if process.returncode not in (0, None) and not failure:
                failure = f"stream process exited with {process.returncode}"
    except OSError as error:
        failure = f"four-stream orchestration failed: {error}"
    finally:
        try:
            if not released and any(process.poll() is None for process in processors):
                with suppress(OSError, RuntimeError, subprocess.SubprocessError):
                    barrier_command(harness, barrier_path, 4, "abort")
        finally:
            terminate_group(processors)
            for log_handle in logs:
                with suppress(OSError):
                    log_handle.close()
            mapping.close()
            handle.close()

    rows: list[JsonObject] = []
    for index, path in enumerate(jsonls):
        appended = read_appended(path, 0)
        reason = ""
        row: JsonObject
        if len(appended) != 1:
            reason = f"stream {index} wrote {len(appended)} rows; expected exactly one"
            row = synthetic_component(
                adapter,
                kind,
                track,
                bytes_,
                chunk_bytes,
                rep,
                index,
                measured_or_warmup_seed(seed_base, index, warmup),
                f"{label}-s{index}",
                reason,
                prezero,
                warmup,
            )
        else:
            row = appended[0]
            raw_problems = row_identity_problems(
                row,
                adapter,
                kind,
                track,
                bytes_,
                chunk_bytes,
                rep,
                measured_or_warmup_seed(seed_base, index, warmup),
                prezero,
                4,
                index,
                warmup,
            )
            if bool(row.get("warmup")) != warmup:
                raw_problems.append(
                    f"warmup={bool(row.get('warmup'))} expected {warmup}"
                )
            allowed_status = ("pass", "warmup") if warmup else ("pass",)
            if row.get("status") not in allowed_status:
                raw_problems.append(
                    f"status={row.get('status')} expected {allowed_status}"
                )
            try:
                started_ns = int(row.get("started_ns", 0))
                finished_ns = int(row.get("finished_ns", 0))
                barrier_wait_ns = int(row.get("barrier_wait_ns", 0))
            except (TypeError, ValueError, OverflowError):
                raw_problems.append("non-integer timing fields")
            else:
                if started_ns <= 0 or finished_ns <= started_ns:
                    raw_problems.append("invalid started/finished timestamps")
                if barrier_wait_ns < 0:
                    raw_problems.append("negative barrier_wait_ns")
            if raw_problems:
                reason = (
                    "stream " + str(index) + " row contract: " + "; ".join(raw_problems)
                )
                row = synthetic_component(
                    adapter,
                    kind,
                    track,
                    bytes_,
                    chunk_bytes,
                    rep,
                    index,
                    measured_or_warmup_seed(seed_base, index, warmup),
                    f"{label}-s{index}",
                    reason,
                    prezero,
                    warmup,
                )
        if reason:
            failure = failure or reason
        row["aggregate"] = False
        row["component"] = True
        row["streams"] = 4
        row["stream_count"] = 4
        row["stream_index"] = index
        row["rep"] = rep
        row["warmup"] = warmup
        row["label"] = f"{label}-s{index}"
        if warmup and row.get("status") == "warmup":
            row["status"] = "pass"
        rows.append(row)
    if not failure:
        failures = [
            f"stream {index}: {row.get('error', 'failed')}"
            for index, row in enumerate(rows)
            if row.get("status") != "pass"
        ]
        if failures:
            failure = "; ".join(failures)
    aggregate = aggregate_row(
        adapter,
        "shared-memory" if adapter in ("mpmc", "iceoryx2") else "brokered-socket",
        kind,
        track,
        prezero,
        bytes_,
        chunk_bytes,
        rep,
        label,
        seed_base,
        rows,
        warmup,
        failure,
        go_ns,
    )
    print(
        f"    aggregate={aggregate['status']} "
        f"makespan_ms={aggregate['completion_ns'] / 1e6:.2f}",
        flush=True,
    )
    return aggregate["status"] == "pass", aggregate, rows


def append_jsonl(path: Path, rows: list[JsonObject]) -> None:
    append_validated_rows(path, rows)


def plan_key(
    adapter: str, kind: str, track: str, bytes_: int, chunk: int, rep: int, streams: int
) -> tuple[str, str, str, int, int, int, int]:
    return (adapter, kind, track, bytes_, chunk, rep, streams)


def build_plan(
    adapters: list[str],
    sizes: list[str],
    chunks: list[str],
    kinds: list[str],
    tracks: list[str],
    reps: int,
    streams: int,
    prezero: bool,
    skip_reasons: dict[str, str],
) -> list[JsonObject]:
    plan: list[JsonObject] = []
    for adapter in adapters:
        for size in sizes:
            chunk_list = ["4M"] if size in LARGE_SIZES else chunks
            for chunk in chunk_list:
                bytes_ = parse_size(size)
                chunk_bytes = parse_size(chunk)
                chunks_ = (bytes_ + chunk_bytes - 1) // chunk_bytes
                window = credit_window(chunks_)
                row_reps = min(reps, 3) if size in LARGE_SIZES else reps
                for kind in kinds:
                    for track in tracks:
                        for rep in range(row_reps):
                            reason = skip_reasons.get(adapter, "")
                            plan.append(
                                {
                                    "schema": "large_compare/plan/1",
                                    "cell_id": (
                                        f"{adapter}|{kind}|{track}|{size}|"
                                        f"{chunk}|r{rep}|s{streams}"
                                    ),
                                    "adapter": adapter,
                                    "kind": kind,
                                    "track": track,
                                    "bytes": bytes_,
                                    "chunk": chunk_bytes,
                                    "chunks": chunks_,
                                    "window": window,
                                    "slots": slots_for(window),
                                    "prezero": prezero,
                                    "rep": rep,
                                    "streams": streams,
                                    "warmup": False,
                                    "status": "skip" if reason else "planned",
                                    "reason": reason,
                                }
                            )
    return plan


def write_plan(path: Path, plan: list[JsonObject]) -> None:
    with path.open("w", encoding="utf-8") as handle:
        for row in plan:
            handle.write(json.dumps(row, sort_keys=True) + "\n")


def _interrupt(signum: int, _frame: object) -> None:
    raise KeyboardInterrupt(f"signal {signum}")


def acquire_runner_lock() -> int:
    """Refuse overlapping matrices; concurrent runs contaminate timing."""
    lock_dir = Path("/tmp")  # noqa: S108 - fixed lock path shared by all runs
    if not lock_dir.is_dir():
        lock_dir = Path(tempfile.gettempdir())
    path = lock_dir / f"mpmc-large-compare-{os.getuid()}.lock"
    flags = os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags, 0o600)
    except OSError as exc:
        raise SystemExit(f"cannot open the large_compare runner lock: {exc}") from exc
    info = os.fstat(fd)
    if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid():
        os.close(fd)
        raise SystemExit(
            "the large_compare runner lock is not a regular file owned by this user"
        )
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as error:
        os.close(fd)
        raise SystemExit(
            "another large_compare runner is active; benchmark rows must be serialized"
        ) from error
    return fd


def main() -> int:
    signal.signal(signal.SIGTERM, _interrupt)
    signal.signal(signal.SIGINT, _interrupt)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adapters", default="mpmc")
    parser.add_argument("--sizes", default=",".join(SIZES))
    parser.add_argument("--chunks", default=",".join(CHUNKS))
    parser.add_argument("--kinds", default="document")
    parser.add_argument("--tracks", default="object,transport")
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--warmup", type=int, choices=(0, 1), default=1)
    parser.add_argument(
        "--prezero",
        action="store_true",
        help="zero the mpmc payload before fill to match the iceoryx2 loan cost",
    )
    parser.add_argument("--deadline-ms", type=int, default=120_000)
    parser.add_argument(
        "--streams",
        type=int,
        choices=(1, 4),
        default=1,
        help="1 = interleaved single streams; 4 = synchronized four-stream rows",
    )
    parser.add_argument(
        "--barrier-timeout-s",
        type=float,
        default=120.0,
        help="deadline for all four streams to reach the ready barrier",
    )
    parser.add_argument(
        "--large", action="store_true", help="add 4 GiB and 8 GiB rows at 4 MiB chunks"
    )
    parser.add_argument("--redis-socket", default=os.environ.get("REDIS_SOCKET", ""))
    parser.add_argument(
        "--redis-pid", type=int, default=int(os.environ.get("REDIS_PID", "0"))
    )
    parser.add_argument("--nats-host", default=os.environ.get("NATS_HOST", "127.0.0.1"))
    parser.add_argument(
        "--nats-port", type=int, default=int(os.environ.get("NATS_PORT", "0"))
    )
    parser.add_argument(
        "--nats-pid", type=int, default=int(os.environ.get("NATS_PID", "0"))
    )
    parser.add_argument("--no-build", action="store_true")
    parser.add_argument(
        "--harness",
        type=Path,
        default=None,
        help="override the harness binary (advanced/testing)",
    )
    parser.add_argument(
        "--cleanup-sidecars",
        action="store_true",
        help="run the audit-only sidecar inspection afterwards",
    )
    parser.add_argument("--out", type=Path, default=Path(".bench/large-compare"))
    args = parser.parse_args()
    args.runner_lock = acquire_runner_lock()  # held until process exit

    adapters = parse_list(args.adapters)
    sizes = parse_list(args.sizes)
    chunks = parse_list(args.chunks)
    kinds = parse_list(args.kinds)
    tracks = parse_list(args.tracks)
    if args.large:
        for large_size in LARGE_SIZES:
            if large_size not in sizes:
                sizes.append(large_size)
        if args.deadline_ms == 120_000:
            args.deadline_ms = 600_000
    for size in sizes:
        try:
            parse_size(size)
        except ValueError as error:
            raise SystemExit(str(error)) from error
    for chunk in chunks:
        try:
            parse_size(chunk)
        except ValueError as error:
            raise SystemExit(str(error)) from error

    stamp = datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")
    out_dir = (args.out / f"{stamp}-{os.getpid()}").resolve()
    for sub in ("logs", "histograms", "runs"):
        (out_dir / sub).mkdir(parents=True, exist_ok=True)

    if args.harness is not None:
        harness = args.harness.resolve()
        if not harness.exists():
            raise SystemExit(f"harness not found at {harness}")
    elif args.no_build:
        harness = Path("bazel-bin/bench/large_compare/large_compare").resolve()
        if not harness.exists():
            raise SystemExit(f"harness not found at {harness}")
    else:
        harness = build_harness(out_dir)

    jsonl = out_dir / "results.jsonl"
    commands = out_dir / "commands.txt"
    plan_path = out_dir / "plan.jsonl"

    iceoryx_binary = None
    iceoryx_build: JsonObject = {"status": "not requested"}
    if "iceoryx2" in adapters:
        iceoryx_binary, iceoryx_build = build_iceoryx2(out_dir, args.no_build)
    env = environment(
        args.redis_socket, args.nats_host, args.nats_port, harness, iceoryx_build
    )
    (out_dir / "env.json").write_text(
        json.dumps(env, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    (out_dir / "manifest.txt").write_text(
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
                f"streams={args.streams}",
                f"barrier_timeout_s={args.barrier_timeout_s}",
                f"iceoryx2_build={iceoryx_build.get('status', '')}",
                (
                    "four_stream_warmup="
                    f"{'separate' if args.warmup else 'per-worker pre-touch'}"
                ),
            ]
        )
        + "\n",
        encoding="utf-8",
    )

    skip_reasons: dict[str, str] = {}
    for adapter in adapters:
        reason = ""
        if adapter == "iceoryx2" and iceoryx_binary is None:
            reason = "could not build the Rust adapter: " + str(
                iceoryx_build.get("status", "unknown")
            )
        elif adapter == "redis" and not args.redis_socket:
            reason = "no --redis-socket"
        elif adapter == "nats" and args.nats_port == 0:
            reason = "no --nats-port"
        elif adapter not in ("mpmc", "iceoryx2", "redis", "nats"):
            reason = "adapter is not available in this build"
        if reason:
            skip_reasons[adapter] = reason
            row = base_row(adapter, "", "", 0, 1, 0, 0, f"skip-{adapter}", reason)
            row["status"] = "skip"
            row["scope"] = "adapter"
            row["streams"] = args.streams
            row["aggregate"] = False
            row["component"] = False
            append_jsonl(jsonl, [row])
            print(f"==> {adapter}: skipped ({reason})", flush=True)

    available = [adapter for adapter in adapters if adapter not in skip_reasons]
    plan = build_plan(
        adapters,
        sizes,
        chunks,
        kinds,
        tracks,
        args.reps,
        args.streams,
        args.prezero,
        skip_reasons,
    )
    write_plan(plan_path, plan)
    plan_index = {
        plan_key(
            row["adapter"],
            row["kind"],
            row["track"],
            row["bytes"],
            row["chunk"],
            row["rep"],
            row["streams"],
        ): row
        for row in plan
    }

    failures = 0
    skipped = sum(1 for reason in skip_reasons.values() if reason)
    common_extra: list[str] = []
    if args.prezero:
        common_extra.append("--prezero")

    for size in sizes:
        chunk_list = ["4M"] if size in LARGE_SIZES else chunks
        for chunk in chunk_list:
            for kind in kinds:
                for track in tracks:
                    row_reps = min(args.reps, 3) if size in LARGE_SIZES else args.reps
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
                            extra = extra + common_extra
                            seed = cell_seed(
                                parse_size(size),
                                parse_size(chunk),
                                kind,
                                track,
                                args.prezero,
                                rep,
                            )
                            key = plan_key(
                                adapter,
                                kind,
                                track,
                                parse_size(size),
                                parse_size(chunk),
                                rep,
                                args.streams,
                            )
                            passed = False
                            if args.streams == 1:
                                warmup = args.warmup if rep == 0 else 0
                                passed = run_row(
                                    harness,
                                    adapter,
                                    size,
                                    chunk,
                                    kind,
                                    track,
                                    rep,
                                    warmup,
                                    args.deadline_ms,
                                    seed,
                                    args.prezero,
                                    out_dir,
                                    jsonl,
                                    commands,
                                    extra,
                                )
                                if not passed:
                                    failures += 1
                            else:
                                if args.warmup and rep == 0:
                                    warm_passed, warm_row, warm_rows = (
                                        run_four_stream_attempt(
                                            harness,
                                            adapter,
                                            size,
                                            chunk,
                                            kind,
                                            track,
                                            rep,
                                            True,
                                            seed,
                                            args.prezero,
                                            args.deadline_ms,
                                            args.barrier_timeout_s,
                                            out_dir,
                                            commands,
                                            extra,
                                        )
                                    )
                                    append_jsonl(jsonl, [warm_row, *warm_rows])
                                    if not warm_passed:
                                        failures += 1
                                passed, row, rows = run_four_stream_attempt(
                                    harness,
                                    adapter,
                                    size,
                                    chunk,
                                    kind,
                                    track,
                                    rep,
                                    False,
                                    seed,
                                    args.prezero,
                                    args.deadline_ms,
                                    args.barrier_timeout_s,
                                    out_dir,
                                    commands,
                                    extra,
                                )
                                append_jsonl(jsonl, [row, *rows])
                                if not passed:
                                    failures += 1
                            planned = plan_index.get(key)
                            if planned is not None:
                                planned["status"] = "pass" if passed else "fail"

    # Capture broker memory and limits after the matrix as well as before it.
    # A single pre-run sample cannot show the peak reached by a run.
    env["broker_after"] = {
        "redis": redis_environment(args.redis_socket),
        "nats": nats_environment(args.nats_host, args.nats_port),
    }
    (out_dir / "env.json").write_text(
        json.dumps(env, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    write_plan(plan_path, plan)
    summary_csv = out_dir / "summary.csv"
    summary_md = out_dir / "summary.md"
    paired_csv = out_dir / "paired.csv"
    summary = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            sys.executable,
            str(Path(__file__).resolve().parent / "summarize_large_compare.py"),
            str(jsonl),
            "--csv",
            str(summary_csv),
            "--md",
            str(summary_md),
            "--paired-csv",
            str(paired_csv),
            "--plan",
            str(plan_path),
        ],
        check=False,
    )
    cleanup_ok = True
    if args.cleanup_sidecars:
        cleanup_command = [
            sys.executable,
            str(Path(__file__).resolve().parent / "clean_shm_sidecars.py"),
        ]
        append_command(commands, cleanup_command)
        cleanup_log = out_dir / "logs" / "cleanup-sidecars.log"
        with cleanup_log.open("w", encoding="utf-8") as log:
            log.write("# " + shlex.join(cleanup_command) + "\n")
            log.flush()
            cleanup = subprocess.run(  # noqa: S603 - fixed argv, no shell
                cleanup_command, stdout=log, stderr=log, check=False
            )
        cleanup_ok = cleanup.returncode == 0
        print(
            f"sidecar cleanup: exit={cleanup.returncode} log={cleanup_log}",
            flush=True,
        )
    print(f"artifacts: {out_dir}")
    print(f"harness rows: {jsonl}")
    print(f"plan: {plan_path}")
    print(f"summary: {summary_md}")
    if failures or skipped or summary.returncode != 0 or not cleanup_ok:
        print(
            f"failures={failures} skipped={skipped} "
            f"summary_exit={summary.returncode} cleanup_ok={cleanup_ok}",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt as error:
        print(f"large_compare runner interrupted: {error}", file=sys.stderr)
        # The interrupt is already reported; do not chain a second traceback.
        raise SystemExit(130) from None
