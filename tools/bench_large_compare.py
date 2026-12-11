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
import io
import json
import mmap
import os
import platform
import re
import runpy
import shlex
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import types
from contextlib import redirect_stderr, redirect_stdout, suppress
from dataclasses import dataclass, replace
from datetime import UTC, datetime
from pathlib import Path
from typing import TYPE_CHECKING, Any, BinaryIO, TextIO, TypeAlias, cast
from unittest import mock

if TYPE_CHECKING:
    from collections.abc import Callable, Iterator

# Parsed JSON rows are field-checked at their boundary, so their values stay
# dynamic while the container shape is fixed.
JsonObject: TypeAlias = dict[str, Any]

SIZES = ["64M", "256M", "1G"]
LARGE_SIZES = ["4G", "8G"]
CHUNKS = ["1M", "4M"]
FOUR_STREAMS = 4
DEFAULT_DEADLINE_MS = 120_000
LARGE_DEADLINE_MS = 600_000

BARRIER_MAGIC = 0x4C43424152524931
BARRIER_VERSION = 1
BARRIER_BYTES = 4096
BARRIER_OFF_MAGIC = 0
BARRIER_OFF_VERSION = 8
BARRIER_OFF_COUNT = 12
BARRIER_OFF_READY = 16
BARRIER_OFF_GO = 24
BARRIER_OFF_ABORT = 32


class BenchmarkError(RuntimeError):
    """A comparison run violated its row or orchestration contract."""


class SizeArgumentError(ValueError):
    """A size or chunk argument is not a positive value with an optional unit."""


@dataclass(frozen=True)
class CellIdentity:
    """Stable identity of one measured cell, independent of adapter and PID."""

    bytes_: int
    chunk: int
    kind: str
    track: str
    prezero: bool
    rep: int


@dataclass(frozen=True)
class CellSpec:
    """One measured comparison cell: adapter, payload, geometry, and repetition."""

    adapter: str
    kind: str
    track: str
    size: str
    chunk: str
    rep: int
    seed: int
    prezero: bool

    @property
    def label(self) -> str:
        """Return the artifact label derived from the cell fields."""
        return (
            f"{self.adapter}-{self.kind}-{self.track}-{self.size}-{self.chunk}"
            f"-r{self.rep}"
        )


@dataclass(frozen=True)
class RunContext:
    """Artifact destinations and limits shared by every row in one matrix run."""

    harness: Path
    out_dir: Path
    jsonl: Path
    commands: Path
    deadline_ms: int
    barrier_timeout_s: float


@dataclass(frozen=True)
class RowIdentity:
    """Fields every result row carries for its adapter and cell."""

    adapter: str
    kind: str
    track: str
    bytes_: int
    chunk: int
    rep: int
    seed: int
    prezero: bool


@dataclass(frozen=True)
class RowExpectation:
    """The values one harness row must carry for one stream of a cell."""

    identity: RowIdentity
    streams: int
    index: int = 0
    warmup: bool = False


@dataclass(frozen=True)
class StreamSpec:
    """Paths and process arguments for one stream of a four-stream attempt."""

    index: int
    count: int
    barrier_path: Path
    seed: int
    jsonl: Path
    artifacts: Path
    label: str
    reps: int
    warmup: int


def expected_row(
    cell: CellSpec, *, streams: int = 1, index: int = 0, warmup: bool = False
) -> RowExpectation:
    """Return the values one harness row must carry for one stream of `cell`."""
    identity = RowIdentity(
        cell.adapter,
        cell.kind,
        cell.track,
        parse_size(cell.size),
        parse_size(cell.chunk),
        cell.rep,
        measured_or_warmup_seed(cell.seed, index, warmup=warmup),
        cell.prezero,
    )
    return RowExpectation(identity, streams, index, warmup)


def parse_list(text: str) -> list[str]:
    """Split a comma-separated CLI list, dropping empty items."""
    return [item.strip() for item in text.split(",") if item.strip()]


def parse_size(text: str) -> int:
    """Parse a decimal byte count with an optional K/M/G binary unit.

    Returns the non-zero byte count and matches
    bench/large_compare/common/stats.h parse_size_arg. Raises
    SizeArgumentError (a ValueError) for a zero, negative, or malformed value.
    """
    match = re.fullmatch(r"([0-9]+)([kKmMgG]?)([iI]?)([bB]?)", text)
    if not match:
        msg = f"invalid size: {text}"
        raise SizeArgumentError(msg)
    value = int(match.group(1))
    if value == 0:
        msg = f"invalid size: {text}"
        raise SizeArgumentError(msg)
    suffix = match.group(2).lower()
    multiplier = {"": 1, "k": 1 << 10, "m": 1 << 20, "g": 1 << 30}[suffix]
    return value * multiplier


def next_pow2(value: int) -> int:
    """Return the smallest power of two that is at least `value`."""
    if value <= 1:
        return 1
    return 1 << (value - 1).bit_length()


def credit_window(chunks: int) -> int:
    """Return the harness credit window for a number of chunks."""
    window = max(2, chunks // 4)
    window = min(window, 8)
    return min(window, chunks)


def slots_for(window: int) -> int:
    """Return the ring slot count that holds `window` credits plus one."""
    return max(2, next_pow2(window + 1))


def fnv1a64(text: str) -> int:
    """Return the 64-bit FNV-1a hash of `text` encoded as UTF-8."""
    value = 0xCBF29CE484222325
    for byte in text.encode("utf-8"):
        value ^= byte
        value = (value * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def cell_seed(identity: CellIdentity) -> int:
    """Return the adapter- and PID-independent seed for a paired cell."""
    key = (
        f"large_compare|{identity.bytes_}|{identity.chunk}|{identity.kind}|"
        f"{identity.track}|{int(identity.prezero)}|{identity.rep}"
    )
    value = fnv1a64(key)
    return value or 1


WARMUP_SEED_XOR = 0x5BD1E9955BD1E995


def stream_seed(base: int, index: int) -> int:
    """Return the per-stream seed derived from a cell seed."""
    value = (base + index) & 0xFFFFFFFFFFFFFFFF
    return value or 1


def measured_or_warmup_seed(base: int, index: int, *, warmup: bool) -> int:
    """Return the stream seed, XORed for a warmup stream when requested."""
    value = stream_seed(base, index)
    return (value ^ WARMUP_SEED_XOR) if warmup else value


def seed_hex(value: int) -> str:
    """Format a seed as the 16-digit hexadecimal string rows carry."""
    return f"0x{value:016x}"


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


def command_output(command: list[str], timeout: float = 10.0) -> str | None:
    """Run a probe command and return its combined output, or None on failure."""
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
    """Parse `key: value` lines of a Redis INFO response."""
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
    """Send one Redis command over the Unix socket and return its bulk reply."""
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
    """Return the Redis server and memory fields recorded for the run."""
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
    """Return the NATS INFO fields recorded for the run."""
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
    """Return the SHA-256 hex digest of `path`, or N/A when it cannot be read."""
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except OSError:
        return "N/A"


@dataclass(frozen=True)
class GitState:
    """The repository state recorded with a matrix run."""

    head: str
    dirty: bool | None
    query: str
    status: list[str]


def _git_state() -> GitState:
    """Return the current commit, dirty flag, probe status, and status lines."""
    head = command_output(["git", "rev-parse", "HEAD"]) or "N/A"
    try:
        probe = subprocess.run(
            ["git", "status", "--porcelain"],  # noqa: S607 - git is on PATH
            capture_output=True,
            text=True,
            check=False,
            timeout=10,
        )
    except (FileNotFoundError, subprocess.TimeoutExpired):
        return GitState(head, None, "failed", [])
    if probe.returncode != 0:
        return GitState(head, None, "failed", [])
    status = (probe.stdout or "").strip()
    return GitState(
        head,
        bool(status),
        "ok",
        status.splitlines() if status else [],
    )


def _cpu_model(cpuinfo: Path = Path("/proc/cpuinfo")) -> str:
    """Return the host CPU model string, or N/A when unavailable."""
    if sys.platform == "darwin":
        return command_output(["sysctl", "-n", "machdep.cpu.brand_string"]) or "N/A"
    if not cpuinfo.exists():
        return "N/A"
    try:
        with cpuinfo.open(encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return "N/A"


def _cpu_governor(
    governor_path: Path = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"),
) -> str:
    """Return the scaling governor for cpu0, or N/A when unavailable."""
    try:
        if governor_path.exists():
            return governor_path.read_text(encoding="utf-8").strip()
    except OSError:
        pass
    return "N/A"


def _cpu_affinity() -> object:
    """Return the process CPU affinity, or N/A where the platform lacks it."""
    affinity: object = "N/A"
    if hasattr(os, "sched_getaffinity"):
        with suppress(OSError):
            affinity = sorted(os.sched_getaffinity(0))
    return affinity


def _compiler_version() -> str:
    """Return the selected C compiler's version output, or N/A when unavailable."""
    cc = os.environ.get("CC", "cc")
    try:
        cc_command = shlex.split(cc)
    except ValueError:
        cc_command = ["cc"]
    return (
        command_output([*cc_command, "--version"])
        or command_output(["cc", "--version"])
        or "N/A"
    )


def _mem_total(meminfo: Path = Path("/proc/meminfo")) -> str | None:
    """Return /proc/meminfo MemTotal as a kB string, or None when unavailable."""
    if not meminfo.exists():
        return None
    try:
        with meminfo.open(encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("MemTotal:"):
                    return line.split()[1] + " kB"
    except OSError:
        pass
    return None


def _dev_shm_bytes(
    dev_shm: Path = Path("/dev/shm"),  # noqa: S108 - statvfs probe, no temp file
) -> int | None:
    """Return the available bytes on /dev/shm, or None when it is absent."""
    # Read-only capacity probe of the Linux shared-memory mount; this never
    # creates a temporary file, so S108 is reporting a false positive.
    if not dev_shm.is_dir():
        return None
    stats = os.statvfs(dev_shm)
    return stats.f_bavail * stats.f_frsize


def environment(
    redis_socket: str,
    nats_host: str,
    nats_port: int,
    harness: Path,
    iceoryx_build: JsonObject,
) -> JsonObject:
    """Return the environment record written next to the matrix artifacts."""
    git = _git_state()
    env: JsonObject = {
        "timestamp": datetime.now(UTC).isoformat(),
        "platform": platform.platform(),
        "machine": platform.machine(),
        "processor": platform.processor(),
        "python": platform.python_version(),
        "cpu_count": os.cpu_count(),
        "cpu_model": _cpu_model(),
        "cpu_governor": _cpu_governor(),
        "cpu_affinity": _cpu_affinity(),
        "git_head": git.head,
        "git_dirty": git.dirty,
        "git_status_query": git.query,
        "git_status": git.status,
        "build": {
            "cc": _compiler_version(),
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
    mem_total = _mem_total()
    if mem_total is not None:
        env["mem_total"] = mem_total
    shm_bytes = _dev_shm_bytes()
    if shm_bytes is not None:
        env["dev_shm_bytes"] = shm_bytes
    return env


def build_harness(out_dir: Path, *, binary: Path | None = None) -> Path:
    """Build the comparison harness and return its resolved binary path."""
    log_path = out_dir / "logs" / "build-harness.log"
    command = ["bazel", "build", "-c", "opt", "//bench/large_compare:large_compare"]
    with log_path.open("w", encoding="utf-8") as log:
        log.write("# " + shlex.join(command) + "\n")
        log.flush()
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            command, stdout=log, stderr=log, check=False
        )
    if result.returncode != 0:
        msg = "could not build the comparison harness"
        raise SystemExit(msg)
    path = (
        binary
        if binary is not None
        else Path("bazel-bin/bench/large_compare/large_compare")
    )
    if not path.exists():
        msg = f"harness not found at {path}"
        raise SystemExit(msg)
    return path.resolve()


def build_iceoryx2(
    out_dir: Path, *, no_build: bool = False, binary: Path | None = None
) -> tuple[Path | None, JsonObject]:
    """Build or locate the Rust iceoryx2 adapter and record the build outcome."""
    manifest = "bench/large_compare/iceoryx2/Cargo.toml"
    command = ["cargo", "build", "--release", "--locked", "--manifest-path", manifest]
    if binary is None:
        binary = Path(
            "bench/large_compare/iceoryx2/target/release/large_compare_iceoryx2"
        )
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
    """Append one shell-quoted command line to the run's command log."""
    with path.open("a", encoding="utf-8") as handle:
        handle.write(shlex.join(command) + "\n")


def read_appended(path: Path, offset: int) -> list[JsonObject]:
    """Read JSONL rows appended to `path` after `offset`.

    Malformed or non-object lines become explicit fail rows instead of aborting
    the matrix, so plan reconciliation can report the damaged cell.
    """
    if not path.exists():
        return []
    with path.open("rb") as handle:
        handle.seek(offset)
        data = handle.read()
    rows: list[JsonObject] = []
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
            print(  # noqa: T201 - CLI output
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
    """Return the expected chunk count and credit window for one cell."""
    chunks = (bytes_ + chunk - 1) // chunk
    return chunks, credit_window(chunks)


def adapter_family(adapter: str) -> str:
    """Return the result-family label for an adapter name."""
    return "shared-memory" if adapter in {"mpmc", "iceoryx2"} else "brokered-socket"


def row_identity_problems(row: JsonObject, expected: RowExpectation) -> list[str]:
    """Check a harness row against the expected cell and stream values."""
    identity = expected.identity
    expected_chunks, expected_window = expected_geometry(
        identity.bytes_, identity.chunk
    )
    problems: list[str] = []
    for field, value in (
        ("schema", "large_compare/1"),
        ("adapter", identity.adapter),
        ("kind", identity.kind),
        ("track", identity.track),
        ("bytes", identity.bytes_),
        ("chunk", identity.chunk),
        ("chunks", expected_chunks),
        ("window", expected_window),
        ("prezero", identity.prezero),
        ("stream_count", expected.streams),
        ("stream_index", expected.index),
        ("rep", identity.rep),
    ):
        if field not in row:
            problems.append(f"{field} is missing; expected {value}")
        elif row[field] != value:
            problems.append(f"{field}={row[field]} expected {value}")
    slots = row.get("slots")
    if not isinstance(slots, int) or isinstance(slots, bool) or slots <= 0:
        problems.append(f"slots={slots!r} is not a positive integer")
    raw_seed = row.get("stream_id")
    if "stream_id" not in row:
        problems.append(f"stream_id is missing; expected {seed_hex(identity.seed)}")
    elif parse_stream_id(raw_seed) != identity.seed:
        problems.append(f"stream_id={raw_seed} expected {seed_hex(identity.seed)}")
    if "warmup" not in row or not isinstance(row["warmup"], bool):
        problems.append(f"warmup is missing or not boolean; expected {expected.warmup}")
    elif row["warmup"] != expected.warmup:
        problems.append(f"warmup={row['warmup']} expected {expected.warmup}")
    return problems


def row_identity_for(cell: CellSpec) -> RowIdentity:
    """Return the result-row identity for one cell."""
    return RowIdentity(
        cell.adapter,
        cell.kind,
        cell.track,
        parse_size(cell.size),
        parse_size(cell.chunk),
        cell.rep,
        cell.seed,
        cell.prezero,
    )


def base_row(identity: RowIdentity, label: str, error: str) -> JsonObject:
    """Return the synthetic fail row used when an attempt wrote no valid row."""
    chunks, window = expected_geometry(identity.bytes_, identity.chunk)
    return {
        "schema": "large_compare/1",
        "run_id": f"no-row-{label}",
        "label": label,
        "adapter": identity.adapter,
        "family": adapter_family(identity.adapter),
        "kind": identity.kind,
        "track": identity.track,
        "prezero": False,
        "bytes": identity.bytes_,
        "chunk": identity.chunk,
        "chunks": chunks,
        "window": window,
        "slots": slots_for(window),
        "stream_count": 1,
        "stream_index": 0,
        "stream_id": seed_hex(identity.seed),
        "rep": identity.rep,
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
        msg = f"could not append validated rows to {path}: {error}"
        raise BenchmarkError(msg) from error
    finally:
        if old_mask is not None:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


@dataclass(frozen=True)
class RowAttempt:
    """Paths and label for one single-stream attempt."""

    cell: CellSpec
    run_dir: Path
    attempt_jsonl: Path
    log_path: Path


def prepare_row_attempt(context: RunContext, cell: CellSpec) -> RowAttempt:
    """Create the attempt directory and return its artifact paths."""
    run_dir = context.out_dir / "runs" / cell.label
    run_dir.mkdir(parents=True, exist_ok=True)
    attempt_jsonl = run_dir / "attempt.jsonl"
    if attempt_jsonl.exists():
        attempt_jsonl.unlink()
    log_path = context.out_dir / "logs" / f"{cell.label}.log"
    return RowAttempt(cell, run_dir, attempt_jsonl, log_path)


def single_row_command(
    context: RunContext, attempt: RowAttempt, warmup: int, extra_args: list[str]
) -> list[str]:
    """Build the harness command for one single-stream attempt."""
    cell = attempt.cell
    return [
        str(context.harness),
        "run",
        f"--adapter={cell.adapter}",
        f"--bytes={parse_size(cell.size)}",
        f"--chunk={parse_size(cell.chunk)}",
        f"--kind={cell.kind}",
        f"--track={cell.track}",
        "--reps=1",
        f"--warmup={warmup}",
        f"--deadline-ms={context.deadline_ms}",
        f"--jsonl={attempt.attempt_jsonl}",
        f"--artifacts={attempt.run_dir}",
        f"--label={cell.label}",
        f"--rep-index={cell.rep}",
        f"--stream-id={seed_hex(cell.seed)}",
        *extra_args,
    ]


def run_logged(command: list[str], log_path: Path) -> tuple[int, float]:
    """Run a command with its output logged and return (exit code, elapsed)."""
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
    return returncode, time.monotonic() - started


def _measured_row_problems(rows: list[JsonObject], cell: CellSpec) -> list[str]:
    """Return identity, status, error, and completion violations for measured rows."""
    problems: list[str] = []
    if len(rows) == 1:
        problems.extend(
            row_identity_problems(
                rows[0], expected_row(cell, streams=1, index=0, warmup=False)
            )
        )
    for row in rows:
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
    return problems


def _warmup_row_problems(rows: list[JsonObject], cell: CellSpec) -> list[str]:
    """Return identity, status, and error violations for warmup rows."""
    problems: list[str] = []
    if len(rows) == 1:
        problems.extend(
            row_identity_problems(
                rows[0], expected_row(cell, streams=1, index=0, warmup=True)
            )
        )
    for row in rows:
        if row.get("status") != "warmup":
            problems.append(f"warmup status is {row.get('status')!r}")
        if row.get("error"):
            problems.append(f"warmup error is {row.get('error')!r}")
    return problems


def row_contract_problems(
    measured: list[JsonObject],
    warmups: list[JsonObject],
    returncode: int,
    cell: CellSpec,
    warmup: int,
) -> list[str]:
    """Return every contract violation in one attempt's rows."""
    problems: list[str] = []
    if len(measured) != 1:
        problems.append(f"wrote {len(measured)} measured rows; expected 1")
    expected_warmups = 1 if warmup else 0
    if len(warmups) != expected_warmups:
        problems.append(
            f"wrote {len(warmups)} warmup rows; expected {expected_warmups}"
        )
    if returncode != 0:
        problems.append(f"worker exited with {returncode}")
    problems.extend(_measured_row_problems(measured, cell))
    problems.extend(_warmup_row_problems(warmups, cell))
    return problems


def reject_attempt(attempt: RowAttempt, reason: str, context: RunContext) -> None:
    """Preserve the raw attempt rows and write one synthetic rejected row."""
    if attempt.attempt_jsonl.exists():
        try:
            rejected = attempt.attempt_jsonl.read_bytes()
            if rejected:
                with (attempt.run_dir / "rejected.jsonl").open("ab") as handle:
                    handle.write(rejected)
        except OSError:
            pass
    row = base_row(row_identity_for(attempt.cell), attempt.cell.label, reason)
    row["prezero"] = attempt.cell.prezero
    row["streams"] = 1
    row["aggregate"] = False
    row["component"] = False
    append_validated_rows(context.jsonl, [row])


def run_row(
    context: RunContext, cell: CellSpec, warmup: int, extra_args: list[str]
) -> bool:
    """Run one single-stream attempt, append its rows, and report pass/fail."""
    attempt = prepare_row_attempt(context, cell)
    command = single_row_command(context, attempt, warmup, extra_args)
    append_command(context.commands, command)
    print(f"==> {cell.label}", flush=True)  # noqa: T201 - CLI output
    returncode, elapsed = run_logged(command, attempt.log_path)
    appended = read_appended(attempt.attempt_jsonl, 0)
    measured = [row for row in appended if not row.get("warmup")]
    warmups = [row for row in appended if row.get("warmup")]
    problems = row_contract_problems(measured, warmups, returncode, cell, warmup)
    if problems:
        reject_attempt(attempt, "row contract: " + "; ".join(problems), context)
    else:
        append_validated_rows(context.jsonl, measured + warmups)
    passed = (
        returncode == 0
        and not problems
        and len(measured) == 1
        and all(row.get("status") == "pass" for row in measured)
        and all(row.get("status") == "warmup" for row in warmups)
        and all(not row.get("error") for row in warmups)
    )
    print(f"    exit={returncode} elapsed={elapsed:.2f}s", flush=True)  # noqa: T201 - CLI output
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
    """Read one fixed-width integer field from the barrier mapping."""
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
        msg = f"barrier {op} timed out"
        raise BenchmarkError(msg) from error
    if result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip()
        msg = f"barrier {op} failed: {detail or result.returncode}"
        raise BenchmarkError(msg)
    if op == "go":
        try:
            return int(result.stdout.strip())
        except ValueError as error:
            msg = "barrier go did not report a timestamp"
            raise BenchmarkError(msg) from error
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
            # The supervisor is single-threaded while spawning, and the child
            # must clear the mask inherited from this process before exec;
            # preexec_fn is the only API that can change it at that point.
            preexec_fn=restore,  # noqa: PLW1509 - single-threaded mask restore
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
    context: RunContext, cell: CellSpec, stream: StreamSpec, extra_args: list[str]
) -> list[str]:
    """Build the harness command for one stream of a four-stream attempt."""
    return [
        str(context.harness),
        "run",
        f"--adapter={cell.adapter}",
        f"--bytes={parse_size(cell.size)}",
        f"--chunk={parse_size(cell.chunk)}",
        f"--kind={cell.kind}",
        f"--track={cell.track}",
        f"--reps={stream.reps}",
        f"--warmup={stream.warmup}",
        f"--deadline-ms={context.deadline_ms}",
        f"--stream-index={stream.index}",
        f"--stream-count={stream.count}",
        f"--barrier-file={stream.barrier_path}",
        f"--stream-id={seed_hex(stream.seed)}",
        f"--rep-index={cell.rep}",
        f"--jsonl={stream.jsonl}",
        f"--artifacts={stream.artifacts}",
        f"--label={stream.label}",
        *extra_args,
    ]


@dataclass(frozen=True)
class AggregateState:
    """The attempt outcome recorded on a four-stream aggregate row."""

    warmup: bool
    failure: str
    go_ns: int = 0


def aggregate_row(
    cell: CellSpec,
    label: str,
    rows: list[JsonObject],
    state: AggregateState,
) -> JsonObject:
    """Return the four-stream aggregate row for one attempt."""
    bytes_ = parse_size(cell.size)
    chunk = parse_size(cell.chunk)
    chunks, window = expected_geometry(bytes_, chunk)
    slots = slots_for(window)
    stream0 = rows[0] if rows else {}
    if stream0.get("chunks"):
        chunks = int(stream0["chunks"])
    if stream0.get("window"):
        window = int(stream0["window"])
    if stream0.get("slots"):
        slots = int(stream0["slots"])
    aggregate_bytes = bytes_ * FOUR_STREAMS
    failure = state.failure
    pass_ = (
        not failure
        and len(rows) == FOUR_STREAMS
        and all(
            row.get("status") == ("warmup" if state.warmup else "pass") for row in rows
        )
        and all(bool(row.get("warmup")) == state.warmup for row in rows)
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
        "adapter": cell.adapter,
        "family": adapter_family(cell.adapter),
        "kind": cell.kind,
        "track": cell.track,
        "prezero": cell.prezero,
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
        "stream_id": seed_hex(cell.seed),
        "rep": cell.rep,
        "warmup": state.warmup,
        "status": "pass" if pass_ else "fail",
        "error": "" if pass_ else (failure or "four-stream aggregate failed"),
        "completion_ns": makespan,
        "started_ns": started,
        "finished_ns": finished,
        "barrier_go_ns": state.go_ns,
        "start_skew_ns": start_skew,
        "barrier_wait_ns": barrier_wait,
        "gib_s": (aggregate_bytes / (makespan * 1e-9 * (1 << 30)) if makespan else 0.0),
        "streams": FOUR_STREAMS,
        "stream_count": FOUR_STREAMS,
        "aggregate": True,
        "component": False,
        "config": stream0.get("config", {}),
    }


def synthetic_component(
    cell: CellSpec,
    index: int,
    label: str,
    error: str,
    *,
    warmup: bool,
) -> JsonObject:
    """Return an explicit fail row for a missing or invalid stream result."""
    identity = RowIdentity(
        cell.adapter,
        cell.kind,
        cell.track,
        parse_size(cell.size),
        parse_size(cell.chunk),
        cell.rep,
        measured_or_warmup_seed(cell.seed, index, warmup=warmup),
        cell.prezero,
    )
    row = base_row(identity, label, error)
    if cell.adapter == "iceoryx2":
        row["slots"] = row["window"] + 1
    row.update(
        {
            "streams": FOUR_STREAMS,
            "stream_count": FOUR_STREAMS,
            "stream_index": index,
            "aggregate": False,
            "component": True,
            "prezero": cell.prezero,
            "warmup": warmup,
        }
    )
    return row


@dataclass
class FourStreamAttempt:
    """Live state for one four-stream attempt."""

    cell: CellSpec
    label: str
    directory: Path
    barrier_path: Path
    mapping: mmap.mmap
    handle: BinaryIO
    processes: list[subprocess.Popen[bytes]]
    logs: list[TextIO]
    jsonls: list[Path]


def prepare_four_stream_attempt(
    context: RunContext, cell: CellSpec, *, warmup: bool
) -> FourStreamAttempt:
    """Create the barrier and artifact paths for one four-stream attempt."""
    suffix = "-warmup" if warmup else ""
    label = f"{cell.label}{suffix}"
    directory = context.out_dir / "runs" / label
    directory.mkdir(parents=True, exist_ok=True)
    barrier_path = directory / "barrier.bin"
    mapping, handle = barrier_create(barrier_path, FOUR_STREAMS)
    jsonls = [directory / f"stream{index}.jsonl" for index in range(FOUR_STREAMS)]
    for path in jsonls:
        if path.exists():
            path.unlink()
    return FourStreamAttempt(
        cell=cell,
        label=label,
        directory=directory,
        barrier_path=barrier_path,
        mapping=mapping,
        handle=handle,
        processes=[],
        logs=[],
        jsonls=jsonls,
    )


def start_streams(
    context: RunContext,
    attempt: FourStreamAttempt,
    *,
    warmup: bool,
    extra_args: list[str],
) -> None:
    """Spawn one harness process per stream."""
    cell = attempt.cell
    for index in range(FOUR_STREAMS):
        artifact_dir = attempt.directory / f"stream{index}"
        artifact_dir.mkdir(parents=True, exist_ok=True)
        stream = StreamSpec(
            index=index,
            count=FOUR_STREAMS,
            barrier_path=attempt.barrier_path,
            seed=stream_seed(cell.seed, index),
            jsonl=attempt.jsonls[index],
            artifacts=artifact_dir,
            label=f"{attempt.label}-s{index}",
            reps=0 if warmup else 1,
            warmup=1 if warmup else 0,
        )
        command = stream_command(context, cell, stream, extra_args)
        append_command(context.commands, command)
        log = (context.out_dir / "logs" / f"{attempt.label}-s{index}.log").open(
            "a", encoding="utf-8"
        )
        log.write("# " + shlex.join(command) + "\n")
        log.flush()
        attempt.logs.append(log)
        spawn_tracked(command, log, log, attempt.processes)


def await_ready(attempt: FourStreamAttempt, timeout: float) -> str:
    """Wait for every stream to set its ready bit; return a failure reason."""
    ready_mask = (1 << FOUR_STREAMS) - 1
    deadline = time.monotonic() + timeout
    while True:
        if barrier_value(attempt.mapping, BARRIER_OFF_READY, "<Q") == ready_mask:
            return ""
        if any(process.poll() is not None for process in attempt.processes):
            return "a stream exited before the start barrier"
        if time.monotonic() >= deadline:
            return "streams did not become ready before the barrier deadline"
        time.sleep(0.005)


def release_barrier(context: RunContext, attempt: FourStreamAttempt) -> tuple[str, int]:
    """Release the start barrier after checking for an abort."""
    if barrier_value(attempt.mapping, BARRIER_OFF_ABORT, "<Q") != 0:
        return "a stream aborted before the start barrier", 0
    try:
        released_ns = barrier_command(
            context.harness, attempt.barrier_path, FOUR_STREAMS, "go"
        )
    except (OSError, RuntimeError) as error:
        return f"start barrier release failed: {error}", 0
    if released_ns is None:
        return (
            "start barrier release failed: barrier go did not report a timestamp",
            0,
        )
    return "", released_ns


def await_finish(attempt: FourStreamAttempt, deadline_ms: int) -> str:
    """Wait for every stream to exit; return a failure reason."""
    deadline = time.monotonic() + (deadline_ms / 1000.0) + 60.0
    while True:
        failed_streams = [
            process.returncode
            for process in attempt.processes
            if process.poll() is not None and process.returncode not in (0, None)
        ]
        if failed_streams:
            return "stream process exited with " + ", ".join(
                str(code) for code in failed_streams
            )
        if all(process.poll() is not None for process in attempt.processes):
            return ""
        if time.monotonic() >= deadline:
            return "streams did not finish before the deadline"
        time.sleep(0.005)


def abort_barrier(context: RunContext, attempt: FourStreamAttempt) -> None:
    """Ask the harness to abort a barrier that was never released."""
    with suppress(OSError, RuntimeError, subprocess.SubprocessError):
        barrier_command(context.harness, attempt.barrier_path, FOUR_STREAMS, "abort")


def stream_exit_failure(attempt: FourStreamAttempt) -> str:
    """Return a failure reason for a stream that exited nonzero, if any."""
    for process in attempt.processes:
        if process.returncode not in (0, None):
            return f"stream process exited with {process.returncode}"
    return ""


def component_label(attempt: FourStreamAttempt, index: int) -> str:
    """Return the result-row label for one stream of an attempt."""
    return f"{attempt.label}-s{index}"


def component_problems(
    row: JsonObject, cell: CellSpec, index: int, *, warmup: bool
) -> list[str]:
    """Return every row-contract violation for one four-stream component."""
    problems = row_identity_problems(
        row, expected_row(cell, streams=FOUR_STREAMS, index=index, warmup=warmup)
    )
    if bool(row.get("warmup")) != warmup:
        problems.append(f"warmup={bool(row.get('warmup'))} expected {warmup}")
    expected_status = "warmup" if warmup else "pass"
    if row.get("status") != expected_status:
        problems.append(f"status={row.get('status')} expected {expected_status!r}")
    if row.get("error"):
        problems.append(f"error={row.get('error')!r}")
    try:
        started_ns = int(row.get("started_ns", 0))
        finished_ns = int(row.get("finished_ns", 0))
        barrier_wait_ns = int(row.get("barrier_wait_ns", 0))
    except (TypeError, ValueError, OverflowError):
        problems.append("non-integer timing fields")
    else:
        if started_ns <= 0 or finished_ns <= started_ns:
            problems.append("invalid started/finished timestamps")
        if barrier_wait_ns < 0:
            problems.append("negative barrier_wait_ns")
    return problems


def collect_component(
    attempt: FourStreamAttempt, index: int, *, warmup: bool
) -> tuple[JsonObject, str]:
    """Return one validated component row and its failure reason, if any."""
    cell = attempt.cell
    label = component_label(attempt, index)
    appended = read_appended(attempt.jsonls[index], 0)
    if len(appended) != 1:
        reason = f"stream {index} wrote {len(appended)} rows; expected exactly one"
        return synthetic_component(cell, index, label, reason, warmup=warmup), reason
    row = appended[0]
    problems = component_problems(row, cell, index, warmup=warmup)
    if not problems:
        return row, ""
    reason = "stream " + str(index) + " row contract: " + "; ".join(problems)
    return synthetic_component(cell, index, label, reason, warmup=warmup), reason


def finalize_components(
    attempt: FourStreamAttempt, *, warmup: bool
) -> tuple[list[JsonObject], str]:
    """Validate every component row and return (rows, combined failure reason)."""
    rows: list[JsonObject] = []
    failure = ""
    for index in range(FOUR_STREAMS):
        row, reason = collect_component(attempt, index, warmup=warmup)
        if reason:
            failure = failure or reason
        row["aggregate"] = False
        row["component"] = True
        row["streams"] = FOUR_STREAMS
        row["stream_count"] = FOUR_STREAMS
        row["stream_index"] = index
        row["rep"] = attempt.cell.rep
        row["warmup"] = warmup
        row["label"] = component_label(attempt, index)
        rows.append(row)
    return rows, failure


def component_failures(rows: list[JsonObject]) -> str:
    """Return the combined failure of non-passing component rows."""
    failures = [
        f"stream {index}: {row.get('error', 'failed')}"
        for index, row in enumerate(rows)
        if row.get("status") not in ("pass", "warmup")
    ]
    return "; ".join(failures)


def run_four_stream_attempt(
    context: RunContext,
    cell: CellSpec,
    *,
    warmup: bool,
    extra_args: list[str],
) -> tuple[bool, JsonObject, list[JsonObject]]:
    """Run one four-stream attempt and return (passed, aggregate, components)."""
    attempt = prepare_four_stream_attempt(context, cell, warmup=warmup)
    released = False
    go_ns = 0
    failure = ""
    try:
        try:
            start_streams(context, attempt, warmup=warmup, extra_args=extra_args)
            print(f"==> {attempt.label} ({FOUR_STREAMS} streams)", flush=True)  # noqa: T201 - CLI output
            failure = await_ready(attempt, context.barrier_timeout_s)
            if not failure:
                failure, go_ns = release_barrier(context, attempt)
                released = not failure
            if not failure:
                failure = await_finish(attempt, context.deadline_ms)
        except OSError as error:
            failure = f"four-stream orchestration failed: {error}"
        if failure and not released:
            abort_barrier(context, attempt)
        terminate_group(attempt.processes)
        if not failure:
            failure = stream_exit_failure(attempt)
    finally:
        try:
            if not released and any(
                process.poll() is None for process in attempt.processes
            ):
                abort_barrier(context, attempt)
        finally:
            terminate_group(attempt.processes)
            for log_handle in attempt.logs:
                with suppress(OSError):
                    log_handle.close()
            attempt.mapping.close()
            attempt.handle.close()

    rows, component_failure = finalize_components(attempt, warmup=warmup)
    failure = failure or component_failure
    if not failure:
        failure = component_failures(rows)
    aggregate = aggregate_row(
        cell,
        attempt.label,
        rows,
        AggregateState(warmup=warmup, failure=failure, go_ns=go_ns),
    )
    print(  # noqa: T201 - CLI output
        f"    aggregate={aggregate['status']} "
        f"makespan_ms={aggregate['completion_ns'] / 1e6:.2f}",
        flush=True,
    )
    return aggregate["status"] == "pass", aggregate, rows


def append_jsonl(path: Path, rows: list[JsonObject]) -> None:
    """Append validated rows to a result JSONL file."""
    append_validated_rows(path, rows)


@dataclass(frozen=True)
class PlanRequest:
    """The selections that define one matrix plan."""

    adapters: list[str]
    sizes: list[str]
    chunks: list[str]
    kinds: list[str]
    tracks: list[str]
    reps: int
    streams: int
    prezero: bool
    skip_reasons: dict[str, str]


def plan_key(row: JsonObject) -> tuple[str, str, str, int, int, int, int]:
    """Return the plan-cell tuple for a plan row or a lookup mapping."""
    return (
        str(row["adapter"]),
        str(row["kind"]),
        str(row["track"]),
        int(row["bytes"]),
        int(row["chunk"]),
        int(row["rep"]),
        int(row["streams"]),
    )


def cell_plan_key(
    cell: CellSpec, streams: int
) -> tuple[str, str, str, int, int, int, int]:
    """Return the plan key for one cell at a stream count."""
    return plan_key(
        {
            "adapter": cell.adapter,
            "kind": cell.kind,
            "track": cell.track,
            "bytes": parse_size(cell.size),
            "chunk": parse_size(cell.chunk),
            "rep": cell.rep,
            "streams": streams,
        }
    )


def build_plan(request: PlanRequest) -> list[JsonObject]:
    """Return every planned cell for one matrix selection."""
    plan: list[JsonObject] = []
    for adapter in request.adapters:
        for size in request.sizes:
            chunk_list = ["4M"] if size in LARGE_SIZES else request.chunks
            for chunk in chunk_list:
                bytes_ = parse_size(size)
                chunk_bytes = parse_size(chunk)
                chunks_ = (bytes_ + chunk_bytes - 1) // chunk_bytes
                window = credit_window(chunks_)
                row_reps = min(request.reps, 3) if size in LARGE_SIZES else request.reps
                for kind in request.kinds:
                    for track in request.tracks:
                        for rep in range(row_reps):
                            reason = request.skip_reasons.get(adapter, "")
                            plan.append(
                                {
                                    "schema": "large_compare/plan/1",
                                    "cell_id": (
                                        f"{adapter}|{kind}|{track}|{size}|"
                                        f"{chunk}|r{rep}|s{request.streams}"
                                    ),
                                    "adapter": adapter,
                                    "kind": kind,
                                    "track": track,
                                    "bytes": bytes_,
                                    "chunk": chunk_bytes,
                                    "chunks": chunks_,
                                    "window": window,
                                    "slots": slots_for(window),
                                    "prezero": request.prezero,
                                    "rep": rep,
                                    "streams": request.streams,
                                    "warmup": False,
                                    "status": "skip" if reason else "planned",
                                    "reason": reason,
                                }
                            )
    return plan


def write_plan(path: Path, plan: list[JsonObject]) -> None:
    """Write the plan as one sorted JSON object per line."""
    with path.open("w", encoding="utf-8") as handle:
        for row in plan:
            handle.write(json.dumps(row, sort_keys=True) + "\n")


def _interrupt(signum: int, _frame: object) -> None:
    """Translate SIGINT/SIGTERM into KeyboardInterrupt for a clean shutdown."""
    msg = f"signal {signum}"
    raise KeyboardInterrupt(msg)


def acquire_runner_lock() -> int:
    """Refuse overlapping matrices; concurrent runs contaminate timing."""
    # The per-user temporary directory keeps the lock off a shared world-
    # writable location while still being shared by every run for this user.
    lock_dir = Path(tempfile.gettempdir())
    if not lock_dir.is_dir():
        msg = f"the large_compare runner lock directory is unavailable: {lock_dir}"
        raise SystemExit(msg)
    path = lock_dir / f"mpmc-large-compare-{os.getuid()}.lock"
    flags = os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags, 0o600)
    except OSError as exc:
        msg = f"cannot open the large_compare runner lock: {exc}"
        raise SystemExit(msg) from exc
    info = os.fstat(fd)
    if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid():
        os.close(fd)
        msg = "the large_compare runner lock is not a regular file owned by this user"
        raise SystemExit(msg)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as error:
        os.close(fd)
        msg = (
            "another large_compare runner is active; benchmark rows must be serialized"
        )
        raise SystemExit(msg) from error
    return fd


@dataclass(frozen=True)
class RunSelection:
    """Normalized matrix selections shared by plan building and execution."""

    adapters: list[str]
    sizes: list[str]
    chunks: list[str]
    kinds: list[str]
    tracks: list[str]
    reps: int
    warmup: int
    prezero: bool
    streams: int
    large: bool
    deadline_ms: int
    barrier_timeout_s: float
    redis_socket: str
    redis_pid: int
    nats_host: str
    nats_port: int
    nats_pid: int
    no_build: bool
    cleanup_sidecars: bool


def build_parser() -> argparse.ArgumentParser:
    """Return the matrix runner's argument parser."""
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
    parser.add_argument("--deadline-ms", type=int, default=DEFAULT_DEADLINE_MS)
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
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline row-contract self-test and exit",
    )
    return parser


def validate_size(text: str) -> None:
    """Exit with the parser's message when a size argument is invalid."""
    try:
        parse_size(text)
    except SizeArgumentError as error:
        raise SystemExit(str(error)) from error


def selection_from(args: argparse.Namespace) -> RunSelection:
    """Return the normalized matrix selection and validate its size arguments."""
    sizes = parse_list(args.sizes)
    if args.large:
        for large_size in LARGE_SIZES:
            if large_size not in sizes:
                sizes.append(large_size)
    deadline_ms = (
        LARGE_DEADLINE_MS
        if args.large and args.deadline_ms == DEFAULT_DEADLINE_MS
        else args.deadline_ms
    )
    for size in sizes:
        validate_size(size)
    chunks = parse_list(args.chunks)
    for chunk in chunks:
        validate_size(chunk)
    return RunSelection(
        adapters=parse_list(args.adapters),
        sizes=sizes,
        chunks=chunks,
        kinds=parse_list(args.kinds),
        tracks=parse_list(args.tracks),
        reps=args.reps,
        warmup=args.warmup,
        prezero=args.prezero,
        streams=args.streams,
        large=args.large,
        deadline_ms=deadline_ms,
        barrier_timeout_s=args.barrier_timeout_s,
        redis_socket=args.redis_socket,
        redis_pid=args.redis_pid,
        nats_host=args.nats_host,
        nats_port=args.nats_port,
        nats_pid=args.nats_pid,
        no_build=args.no_build,
        cleanup_sidecars=args.cleanup_sidecars,
    )


def output_dir(args: argparse.Namespace) -> Path:
    """Return the fresh artifact directory for this run."""
    stamp = datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")
    out_dir = (Path(args.out) / f"{stamp}-{os.getpid()}").resolve()
    for sub in ("logs", "histograms", "runs"):
        (out_dir / sub).mkdir(parents=True, exist_ok=True)
    return out_dir


def resolve_harness(
    selection: RunSelection, out_dir: Path, override: Path | None
) -> Path:
    """Return the harness binary, building it unless overridden or --no-build."""
    if override is not None:
        harness = override.resolve()
    elif selection.no_build:
        harness = Path("bazel-bin/bench/large_compare/large_compare").resolve()
    else:
        return build_harness(out_dir)
    if not harness.exists():
        msg = f"harness not found at {harness}"
        raise SystemExit(msg)
    return harness


def write_environment(out_dir: Path, env: JsonObject) -> None:
    """Write the environment record as sorted, indented JSON."""
    (out_dir / "env.json").write_text(
        json.dumps(env, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )


def write_manifest(
    out_dir: Path,
    selection: RunSelection,
    harness: Path,
    iceoryx_build: JsonObject,
) -> None:
    """Write the human-readable manifest for this matrix run."""
    (out_dir / "manifest.txt").write_text(
        "\n".join(
            [
                f"harness={harness}",
                f"adapters={','.join(selection.adapters)}",
                f"sizes={','.join(selection.sizes)}",
                f"chunks={','.join(selection.chunks)}",
                f"kinds={','.join(selection.kinds)}",
                f"tracks={','.join(selection.tracks)}",
                f"reps={selection.reps}",
                f"warmup={selection.warmup}",
                f"prezero={selection.prezero}",
                f"large={selection.large}",
                f"streams={selection.streams}",
                f"barrier_timeout_s={selection.barrier_timeout_s}",
                f"iceoryx2_build={iceoryx_build.get('status', '')}",
                (
                    "four_stream_warmup="
                    f"{'separate' if selection.warmup else 'per-worker pre-touch'}"
                ),
            ]
        )
        + "\n",
        encoding="utf-8",
    )


def adapter_skip_reason(
    selection: RunSelection,
    adapter: str,
    iceoryx_binary: Path | None,
    iceoryx_build: JsonObject,
) -> str:
    """Return why a requested adapter is unavailable, or "" when it is ready."""
    if adapter == "iceoryx2" and iceoryx_binary is None:
        return "could not build the Rust adapter: " + str(
            iceoryx_build.get("status", "unknown")
        )
    if adapter == "redis" and not selection.redis_socket:
        return "no --redis-socket"
    if adapter == "nats" and selection.nats_port == 0:
        return "no --nats-port"
    if adapter not in ("mpmc", "iceoryx2", "redis", "nats"):
        return "adapter is not available in this build"
    return ""


def skip_row(adapter: str, selection: RunSelection, reason: str) -> JsonObject:
    """Return the adapter-scope skip row recorded in results.jsonl."""
    identity = RowIdentity(adapter, "", "", 0, 1, 0, 0, prezero=False)
    row = base_row(identity, f"skip-{adapter}", reason)
    row["status"] = "skip"
    row["scope"] = "adapter"
    row["streams"] = selection.streams
    row["aggregate"] = False
    row["component"] = False
    return row


def record_skips(
    selection: RunSelection,
    iceoryx_binary: Path | None,
    iceoryx_build: JsonObject,
    jsonl: Path,
) -> dict[str, str]:
    """Record and print a skip row for every unavailable requested adapter."""
    skip_reasons: dict[str, str] = {}
    for adapter in selection.adapters:
        reason = adapter_skip_reason(selection, adapter, iceoryx_binary, iceoryx_build)
        if not reason:
            continue
        skip_reasons[adapter] = reason
        append_jsonl(jsonl, [skip_row(adapter, selection, reason)])
        print(f"==> {adapter}: skipped ({reason})", flush=True)  # noqa: T201 - CLI output
    return skip_reasons


def adapter_extra_args(
    selection: RunSelection, adapter: str, iceoryx_binary: Path | None
) -> list[str]:
    """Return the adapter-specific harness arguments for one cell."""
    extra: list[str] = []
    if adapter == "iceoryx2":
        extra.append(f"--iceoryx-binary={iceoryx_binary}")
    elif adapter == "redis":
        extra.append(f"--redis-socket={selection.redis_socket}")
        if selection.redis_pid:
            extra.append(f"--server-pid={selection.redis_pid}")
    elif adapter == "nats":
        extra.extend(
            [
                f"--nats-host={selection.nats_host}",
                f"--nats-port={selection.nats_port}",
            ]
        )
        if selection.nats_pid:
            extra.append(f"--server-pid={selection.nats_pid}")
    if selection.prezero:
        extra.append("--prezero")
    return extra


def iter_cells(selection: RunSelection, available: list[str]) -> Iterator[CellSpec]:
    """Yield every cell in adapter-alternating execution order."""
    for size in selection.sizes:
        chunk_list = ["4M"] if size in LARGE_SIZES else selection.chunks
        for chunk in chunk_list:
            for kind in selection.kinds:
                for track in selection.tracks:
                    row_reps = (
                        min(selection.reps, 3)
                        if size in LARGE_SIZES
                        else selection.reps
                    )
                    for rep in range(row_reps):
                        order = (
                            list(available)
                            if rep % 2 == 0
                            else list(reversed(available))
                        )
                        for adapter in order:
                            identity = CellIdentity(
                                parse_size(size),
                                parse_size(chunk),
                                kind,
                                track,
                                selection.prezero,
                                rep,
                            )
                            yield CellSpec(
                                adapter,
                                kind,
                                track,
                                size,
                                chunk,
                                rep,
                                cell_seed(identity),
                                selection.prezero,
                            )


def run_cell(
    context: RunContext,
    selection: RunSelection,
    cell: CellSpec,
    plan_index: dict[tuple[str, str, str, int, int, int, int], JsonObject],
    extra_args: list[str],
) -> int:
    """Run one cell's warmup and measured attempts and return its failure count."""
    failures = 0
    if selection.streams == 1:
        warmup = selection.warmup if cell.rep == 0 else 0
        passed = run_row(context, cell, warmup, extra_args)
        if not passed:
            failures += 1
    else:
        if selection.warmup and cell.rep == 0:
            warm_passed, warm_row, warm_rows = run_four_stream_attempt(
                context, cell, warmup=True, extra_args=extra_args
            )
            append_jsonl(context.jsonl, [warm_row, *warm_rows])
            if not warm_passed:
                failures += 1
        passed, row, rows = run_four_stream_attempt(
            context, cell, warmup=False, extra_args=extra_args
        )
        append_jsonl(context.jsonl, [row, *rows])
        if not passed:
            failures += 1
    planned = plan_index.get(cell_plan_key(cell, selection.streams))
    if planned is not None:
        planned["status"] = "pass" if passed else "fail"
    return failures


def run_matrix(
    selection: RunSelection,
    context: RunContext,
    available: list[str],
    plan_index: dict[tuple[str, str, str, int, int, int, int], JsonObject],
    iceoryx_binary: Path | None,
) -> int:
    """Run every planned cell and return the number of failed attempts."""
    failures = 0
    for cell in iter_cells(selection, available):
        extra = adapter_extra_args(selection, cell.adapter, iceoryx_binary)
        failures += run_cell(context, selection, cell, plan_index, extra)
    return failures


def run_summarizer(context: RunContext, plan_path: Path) -> int:
    """Run the summarizer over the run artifacts and return its exit status."""
    summary_csv = context.out_dir / "summary.csv"
    summary_md = context.out_dir / "summary.md"
    paired_csv = context.out_dir / "paired.csv"
    summary = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            sys.executable,
            str(Path(__file__).resolve().parent / "summarize_large_compare.py"),
            str(context.jsonl),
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
    return summary.returncode


def run_sidecar_cleanup(context: RunContext) -> bool:
    """Run the audit-only sidecar inspection and return its success."""
    command = [
        sys.executable,
        str(Path(__file__).resolve().parent / "clean_shm_sidecars.py"),
    ]
    append_command(context.commands, command)
    log_path = context.out_dir / "logs" / "cleanup-sidecars.log"
    with log_path.open("w", encoding="utf-8") as log:
        log.write("# " + shlex.join(command) + "\n")
        log.flush()
        cleanup = subprocess.run(  # noqa: S603 - fixed argv, no shell
            command, stdout=log, stderr=log, check=False
        )
    print(  # noqa: T201 - CLI output
        f"sidecar cleanup: exit={cleanup.returncode} log={log_path}",
        flush=True,
    )
    return cleanup.returncode == 0


@dataclass(frozen=True)
class SelfTestRowSpec:
    """One synthetic row shape for the runner contract self-test."""

    stream_index: int = 0
    streams: int = 1
    warmup: bool = False
    status: str = "pass"
    error: str = ""


def _selftest_row(cell: CellSpec, spec: SelfTestRowSpec) -> JsonObject:
    """Return one synthetic harness row for the runner contract self-test."""
    bytes_ = parse_size(cell.size)
    chunk = parse_size(cell.chunk)
    chunks, window = expected_geometry(bytes_, chunk)
    return {
        "schema": "large_compare/1",
        "adapter": cell.adapter,
        "kind": cell.kind,
        "track": cell.track,
        "bytes": bytes_,
        "chunk": chunk,
        "chunks": chunks,
        "window": window,
        "slots": slots_for(window),
        "prezero": cell.prezero,
        "stream_count": spec.streams,
        "stream_index": spec.stream_index,
        "rep": cell.rep,
        "stream_id": seed_hex(
            measured_or_warmup_seed(cell.seed, spec.stream_index, warmup=spec.warmup)
        ),
        "warmup": spec.warmup,
        "status": spec.status,
        "error": spec.error,
        "completion_ns": 1000,
        "started_ns": 1,
        "finished_ns": 2,
        "barrier_wait_ns": 0,
    }


_FAKE_HARNESS = r"""#!__PYTHON__
import fcntl
import json
import mmap
import os
import struct
import sys
import time

MAGIC, VERSION, COUNT, READY, GO, ABORT = 0, 8, 12, 16, 24, 32
SIZE = 4096


def arg(name, default=None):
    prefix = f"--{name}="
    items = sys.argv[1:]
    for position, item in enumerate(items):
        if item == f"--{name}":
            return items[position + 1] if position + 1 < len(items) else True
        if item.startswith(prefix):
            return item[len(prefix):]
    return default


def open_barrier(path):
    fd = os.open(path, os.O_RDWR)
    return fd, mmap.mmap(fd, SIZE)


def set_ready(index):
    fd, mapping = open_barrier(arg("barrier-file"))
    fcntl.flock(fd, fcntl.LOCK_EX)
    value = struct.unpack_from("<Q", mapping, READY)[0]
    struct.pack_into("<Q", mapping, READY, value | (1 << index))
    mapping.flush()
    fcntl.flock(fd, fcntl.LOCK_UN)
    mapping.close()
    os.close(fd)


def wait_go(timeout=20.0):
    fd, mapping = open_barrier(arg("barrier-file"))
    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline:
            if struct.unpack_from("<Q", mapping, ABORT)[0]:
                return "abort"
            if struct.unpack_from("<Q", mapping, GO)[0]:
                return "go"
            time.sleep(0.002)
    finally:
        mapping.close()
        os.close(fd)
    return "timeout"


mode = os.environ.get("LARGE_COMPARE_FAKE_MODE", "pass")
argv = sys.argv[1:]
if not argv:
    sys.exit(9)
if argv[0] == "barrier":
    if os.environ.get("LARGE_COMPARE_FAKE_BARRIER_SLEEP"):
        time.sleep(5)
    path = arg("file")
    op = arg("op")
    fd, mapping = open_barrier(path)
    fcntl.flock(fd, fcntl.LOCK_EX)
    if op == "go":
        struct.pack_into("<Q", mapping, GO, 1)
        print(123456789)
    elif op == "abort":
        struct.pack_into("<Q", mapping, ABORT, 1)
    mapping.flush()
    fcntl.flock(fd, fcntl.LOCK_UN)
    mapping.close()
    os.close(fd)
    if os.environ.get("LARGE_COMPARE_FAKE_BARRIER_BAD_STDOUT") and op == "go":
        print("not-a-number")
    if os.environ.get("LARGE_COMPARE_FAKE_BARRIER_FAIL"):
        sys.exit(1)
    sys.exit(0)
if argv[0] != "run":
    sys.exit(9)
index = int(arg("stream-index", "0"))
count = int(arg("stream-count", "1"))
warmup = bool(int(arg("warmup", "0")))
reps = int(arg("reps", "1"))
barrier_file = arg("barrier-file")
if barrier_file:
    if mode == "exit-before-ready" and index == 0:
        sys.exit(7)
    if mode != "no-ready":
        set_ready(index)
    state = wait_go()
    if state == "abort":
        sys.exit(5)
    if state == "timeout":
        sys.exit(6)
if mode == "hang-after-go":
    time.sleep(5)
index_for_row = 2 if mode == "bad-component" and index == 0 else index
bytes_ = int(arg("bytes"))
chunk = int(arg("chunk"))
chunks = (bytes_ + chunk - 1) // chunk
window = min(8, max(2, chunks // 4))
window = min(window, chunks)
slots = max(2, 1 << window.bit_length())


def make_row(stream_index, warm, started_ns, finished_ns, status="pass", error=""):
    return {
        "schema": "large_compare/1",
        "adapter": arg("adapter"),
        "kind": arg("kind"),
        "track": arg("track"),
        "bytes": bytes_,
        "chunk": chunk,
        "chunks": chunks,
        "window": window,
        "slots": slots,
        "prezero": bool(arg("prezero", False)),
        "stream_count": count,
        "stream_index": stream_index,
        "rep": int(arg("rep-index", "0")),
        "stream_id": (
            "0x%016x"
            % (
                int(arg("stream-id"), 16)
                ^ (0x5BD1E9955BD1E995 if warm else 0)
            )
        ),
        "warmup": warm,
        "status": status,
        "error": error,
        "completion_ns": finished_ns - started_ns,
        "started_ns": started_ns,
        "finished_ns": finished_ns,
        "barrier_wait_ns": 0,
        "config": {},
    }


started = 1000000 + index * 10
finished = started + 1000
rows = []
if warmup:
    rows.append(make_row(index_for_row, True, started, finished, "warmup"))
if reps > 0 and mode != "warmup-only":
    status = "fail" if mode == "fail-status" else "pass"
    error = "boom" if mode == "error-row" else ""
    rows.append(make_row(index_for_row, False, started, finished, status, error))
    if mode == "too-many":
        rows.append(
            make_row(index_for_row, False, started + 1, finished + 1, status, error)
        )
if mode == "bad-identity" and rows:
    rows[0]["chunk"] = 1
if mode == "bad-completion" and rows:
    rows[0]["completion_ns"] = 0
if mode == "bad-timestamps" and rows:
    rows[0]["finished_ns"] = rows[0]["started_ns"]
if mode != "no-rows":
    with open(arg("jsonl"), "a", encoding="utf-8") as handle:
        for row in rows:
            handle.write(json.dumps(row) + "\n")
        if mode == "malformed":
            handle.write("not json\n")
        if mode == "non-object":
            handle.write("[1]\n")
if mode == "nonzero":
    sys.exit(3)
sys.exit(0)
"""


SELFTEST_TWO = 2
SELFTEST_THREE = 3
SELFTEST_FOUR = 4
SELFTEST_SEVEN = 7
SELFTEST_EIGHT = 8
SELFTEST_SIXTEEN = 16
SELFTEST_1024 = 1024
SELFTEST_123 = 123
SELFTEST_FNV_OFFSET = 0xCBF29CE484222325
SELFTEST_PLAN_ROWS = 52
SELFTEST_SKIP_ROWS = 26
SELFTEST_INTERRUPT_STATUS = 130


def _expect(failures: list[str], *, condition: bool, message: str) -> None:
    """Record one failed runner self-test expectation."""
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


def _cell(**overrides: object) -> CellSpec:
    """Return one synthetic single-stream cell."""
    values: dict[str, object] = {
        "adapter": "mpmc",
        "kind": "document",
        "track": "object",
        "size": "1M",
        "chunk": "64K",
        "rep": 0,
        "seed": 0x1234,
        "prezero": False,
    }
    values.update(overrides)
    return CellSpec(**cast("Any", values))


def _selection(**overrides: object) -> RunSelection:
    """Return one normalized selection with small test values."""
    return replace(
        RunSelection(
            adapters=["mpmc"],
            sizes=["1M"],
            chunks=["64K"],
            kinds=["document"],
            tracks=["object"],
            reps=1,
            warmup=0,
            prezero=False,
            streams=1,
            large=False,
            deadline_ms=DEFAULT_DEADLINE_MS,
            barrier_timeout_s=2.0,
            redis_socket="",
            redis_pid=0,
            nats_host="127.0.0.1",
            nats_port=0,
            nats_pid=0,
            no_build=False,
            cleanup_sidecars=False,
        ),
        **cast("Any", overrides),
    )


def _context(root: Path, harness: Path, **overrides: object) -> RunContext:
    """Return a run context with created artifact directories."""
    out_dir = root / "out"
    for name in ("logs", "histograms", "runs"):
        (out_dir / name).mkdir(parents=True, exist_ok=True)
    return replace(
        RunContext(
            harness=harness,
            out_dir=out_dir,
            jsonl=out_dir / "results.jsonl",
            commands=out_dir / "commands.txt",
            deadline_ms=DEFAULT_DEADLINE_MS,
            barrier_timeout_s=1.0,
        ),
        **cast("Any", overrides),
    )


def _fake_harness(root: Path) -> Path:
    """Write the executable fake harness used by the runner self-test."""
    path = root / "fake_harness.py"
    path.write_text(
        _FAKE_HARNESS.replace("__PYTHON__", sys.executable),
        encoding="utf-8",
    )
    path.chmod(0o755)
    return path


def _unix_server(path: Path, replies: list[bytes]) -> threading.Thread:
    """Serve one Redis reply per accepted Unix-socket connection."""
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(str(path))
    server.listen(len(replies))

    def serve() -> None:
        with server:
            for reply in replies:
                connection, _ = server.accept()
                with connection:
                    connection.recv(1024)
                    connection.sendall(reply)

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    return thread


def _tcp_server(replies: list[bytes]) -> tuple[int, threading.Thread]:
    """Serve one NATS greeting per accepted TCP connection."""
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.bind(("127.0.0.1", 0))
    server.listen(len(replies))
    port = server.getsockname()[1]

    def serve() -> None:
        with server:
            for reply in replies:
                connection, _ = server.accept()
                with connection:
                    connection.sendall(reply)

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    return port, thread


def _selftest_primitives() -> list[str]:  # noqa: PLR0915 - fixture matrix
    """Return failures of the size, seed, and identity primitives."""
    failures: list[str] = []
    _expect(
        failures,
        condition=parse_list("a, b,,c ") == ["a", "b", "c"],
        message="parse_list",
    )
    for text, expected in (
        ("1", 1),
        ("1K", 1024),
        ("2m", 2 << 20),
        ("3GiB", 3 << 30),
        ("4kib", 4 << 10),
    ):
        _expect(
            failures,
            condition=parse_size(text) == expected,
            message=f"parse_size({text!r})",
        )

    def rejected(text: str) -> bool:
        """Return whether parse_size rejects one size."""
        try:
            parse_size(text)
        except SizeArgumentError:
            return True
        return False

    for bad in ("", "0", "-1", "1x", "1.5M"):
        _expect(
            failures, condition=rejected(bad), message=f"parse_size({bad!r}) accepted"
        )
    _expect(
        failures,
        condition=not rejected("1"),
        message="parse_size rejected a valid size",
    )
    _expect(failures, condition=next_pow2(0) == 1, message="next_pow2(0)")
    _expect(failures, condition=next_pow2(1) == 1, message="next_pow2(1)")
    _expect(failures, condition=next_pow2(5) == SELFTEST_EIGHT, message="next_pow2(5)")
    _expect(failures, condition=credit_window(0) == 0, message="credit_window(0)")
    _expect(failures, condition=credit_window(1) == 1, message="credit_window(1)")
    _expect(
        failures,
        condition=credit_window(100) == SELFTEST_EIGHT,
        message="credit_window(100)",
    )
    _expect(failures, condition=slots_for(0) == SELFTEST_TWO, message="slots_for(0)")
    _expect(failures, condition=slots_for(7) == SELFTEST_EIGHT, message="slots_for(7)")
    _expect(
        failures, condition=fnv1a64("") == SELFTEST_FNV_OFFSET, message="fnv1a64 empty"
    )
    _expect(
        failures,
        condition=fnv1a64("a") != fnv1a64("b"),
        message="fnv1a64 collision",
    )
    identity = CellIdentity(
        1 << 20, 1 << 16, "document", "object", prezero=False, rep=0
    )
    seed = cell_seed(identity)
    _expect(failures, condition=seed != 0, message="cell_seed returned zero")
    _expect(
        failures,
        condition=stream_seed(seed, 0) == seed,
        message="stream_seed index zero",
    )
    _expect(
        failures,
        condition=stream_seed((1 << 64) - 1, 1) == 1,
        message="stream_seed did not wrap to one",
    )
    _expect(
        failures,
        condition=measured_or_warmup_seed(seed, 0, warmup=False) == seed,
        message="measured seed changed",
    )
    _expect(
        failures,
        condition=measured_or_warmup_seed(seed, 0, warmup=True)
        == (seed ^ WARMUP_SEED_XOR),
        message="warmup seed was not xored",
    )
    _expect(
        failures, condition=seed_hex(0x10) == "0x0000000000000010", message="seed_hex"
    )
    _expect(
        failures,
        condition=parse_stream_id(7) == SELFTEST_SEVEN,
        message="parse_stream_id int",
    )
    _expect(
        failures,
        condition=parse_stream_id("0x10") == SELFTEST_SIXTEEN,
        message="parse_stream_id hex",
    )
    _expect(
        failures, condition=parse_stream_id("x") is None, message="parse_stream_id bad"
    )
    _expect(
        failures,
        condition=parse_stream_id(1.5) is None,
        message="parse_stream_id float",
    )
    _expect(
        failures, condition=expected_row(_cell()).streams == 1, message="expected_row"
    )
    geometry = expected_geometry(1 << 20, 1 << 16)
    _expect(
        failures, condition=geometry == (16, 4), message=f"expected_geometry {geometry}"
    )
    _expect(
        failures, condition=adapter_family("mpmc") == "shared-memory", message="family"
    )
    _expect(
        failures,
        condition=adapter_family("redis") == "brokered-socket",
        message="family",
    )
    row = _selftest_row(_cell(), SelfTestRowSpec())
    _expect(
        failures,
        condition=row_identity_problems(row, expected_row(_cell())) == [],
        message="the valid row was rejected",
    )
    for field in (
        "schema",
        "adapter",
        "kind",
        "track",
        "bytes",
        "chunk",
        "chunks",
        "window",
        "prezero",
        "stream_count",
        "stream_index",
        "rep",
        "stream_id",
        "warmup",
    ):
        tampered = dict(row)
        del tampered[field]
        _expect(
            failures,
            condition=any(
                field in problem
                for problem in row_identity_problems(tampered, expected_row(_cell()))
            ),
            message=f"a row missing {field} was accepted",
        )
    _expect(
        failures,
        condition=any(
            "slots=" in problem
            for problem in row_identity_problems(
                dict(row, slots=True), expected_row(_cell())
            )
        ),
        message="a boolean slot count was accepted",
    )
    _expect(
        failures,
        condition=any(
            "slots=" in problem
            for problem in row_identity_problems(
                dict(row, slots=0), expected_row(_cell())
            )
        ),
        message="a zero slot count was accepted",
    )
    _expect(
        failures,
        condition=any(
            "stream_id=" in problem
            for problem in row_identity_problems(
                dict(row, stream_id="0x1"), expected_row(_cell())
            )
        ),
        message="a wrong stream id was accepted",
    )
    _expect(
        failures,
        condition=any(
            "warmup" in problem
            for problem in row_identity_problems(
                dict(row, warmup="no"), expected_row(_cell())
            )
        ),
        message="a non-boolean warmup flag was accepted",
    )
    _expect(
        failures,
        condition=any(
            "warmup=" in problem
            for problem in row_identity_problems(
                dict(row, warmup=True), expected_row(_cell())
            )
        ),
        message="a wrong warmup flag was accepted",
    )
    _expect(
        failures,
        condition=row_identity_for(_cell())
        == RowIdentity(
            "mpmc", "document", "object", 1 << 20, 1 << 16, 0, 0x1234, prezero=False
        ),
        message="row_identity_for changed",
    )
    base = base_row(
        RowIdentity(
            "iceoryx2", "document", "object", 1 << 20, 1 << 16, 0, 0x1234, prezero=True
        ),
        "label",
        "err",
    )
    _expect(
        failures, condition=base["family"] == "shared-memory", message="base_row family"
    )
    _expect(failures, condition=base["status"] == "fail", message="base_row status")
    return failures


def _selftest_environment(root: Path) -> list[str]:
    """Return failures of the host, broker, and build probes."""
    failures: list[str] = []
    _expect(
        failures,
        condition=command_output([sys.executable, "-c", "print('probe')"]) == "probe",
        message="command_output success",
    )
    _expect(
        failures,
        condition=command_output([sys.executable, "-c", "pass"]) is None,
        message="command_output accepted empty output",
    )
    _expect(
        failures,
        condition=command_output(
            [
                sys.executable,
                "-c",
                "import sys; print('e', file=sys.stderr); sys.exit(1)",
            ]
        )
        is None,
        message="command_output accepted a failure",
    )
    _expect(
        failures,
        condition=command_output(["/definitely/not/a/command"]) is None,
        message="command_output accepted a missing command",
    )
    _expect(
        failures,
        condition=command_output(
            [sys.executable, "-c", "import time; time.sleep(2)"], timeout=0.01
        )
        is None,
        message="command_output accepted a timeout",
    )
    parsed = parse_info_fields("# comment\nredis_version:7.2\nempty:\n")
    _expect(
        failures,
        condition=parsed == {"redis_version": "7.2", "empty": ""},
        message=f"parse_info_fields parsed {parsed}",
    )

    def bulk(text: str) -> bytes:
        """Return one Redis bulk-string reply."""
        payload = text.encode()
        return b"$%d\r\n" % len(payload) + payload + b"\r\n"

    _expect(
        failures,
        condition=redis_command("", b"x") is None,
        message="redis_command empty path",
    )
    _expect(
        failures,
        condition=redis_command(str(root / "no.sock"), b"x") is None,
        message="redis_command missing socket",
    )
    _expect(
        failures,
        condition=redis_command(str(root / "dir-sock"), b"x") is None,
        message="redis_command directory",
    )
    (root / "dir-sock").mkdir()
    for name, reply, expected in (
        ("bulk", bulk("hello"), b"hello"),
        ("null", b"$-1\r\n\r\n", b""),
        ("badprefix", b"x\r\n", None),
        ("badlength", b"$x\r\n", None),
        ("closed", b"", None),
    ):
        path = root / f"redis-{name}.sock"
        thread = _unix_server(path, [reply])
        value = redis_command(str(path), b"PING\r\n")
        thread.join(timeout=2)
        _expect(
            failures,
            condition=value == expected,
            message=f"redis_command {name} returned {value!r}",
        )
    empty_env = redis_environment("")
    _expect(
        failures,
        condition="no --redis-socket" in str(empty_env["error"]),
        message="redis_environment empty",
    )
    missing_env = redis_environment(str(root / "missing.sock"))
    _expect(
        failures,
        condition="could not query" in str(missing_env["error"]),
        message="redis_environment missing",
    )
    redis_path = root / "redis-live.sock"
    thread = _unix_server(
        redis_path,
        [
            bulk("# Server\r\nredis_version:7.2.0\r\n"),
            bulk("used_memory_peak:1\r\n"),
        ],
    )
    live = redis_environment(str(redis_path))
    thread.join(timeout=2)
    _expect(
        failures,
        condition=live["version"] == "7.2.0",
        message=f"redis version {live['version']}",
    )
    _expect(
        failures, condition=live["maxmemory_policy"] == "N/A", message="redis policy"
    )
    _expect(
        failures,
        condition=nats_environment("127.0.0.1", 0)["error"] == "no --nats-port",
        message="nats no port",
    )
    _expect(
        failures,
        condition="could not query" in str(nats_environment("127.0.0.1", 1)["error"]),
        message="nats refused",
    )
    for name, data, valid in (
        (
            "valid",
            b'INFO {"version":"2.10","server_id":"id","max_payload":1024}\r\n',
            True,
        ),
        ("malformed", b"INFO {not json}\r\n", False),
        ("notinfo", b"PING\r\n", False),
        ("empty", b"", False),
    ):
        port, server_thread = _tcp_server([data])
        nats = nats_environment("127.0.0.1", port)
        server_thread.join(timeout=2)
        if valid:
            _expect(
                failures,
                condition=nats["version"] == "2.10"
                and nats["max_payload"] == SELFTEST_1024,
                message=f"nats valid {nats}",
            )
        else:
            _expect(
                failures, condition="error" in nats, message=f"nats {name} accepted"
            )
    _expect(
        failures,
        condition=file_digest(root / "missing") == "N/A",
        message="file_digest missing",
    )
    digest_file = root / "digest"
    digest_file.write_text("x", encoding="utf-8")
    _expect(
        failures,
        condition=file_digest(digest_file) == hashlib.sha256(b"x").hexdigest(),
        message="file_digest value",
    )
    return failures


def _selftest_builds(root: Path) -> list[str]:  # noqa: PLR0915 - fixture matrix
    """Return failures of the build, manifest, and environment writers."""
    failures: list[str] = []
    (root / "logs").mkdir()
    binary = root / "harness"
    binary.write_text("harness", encoding="utf-8")
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 0)
    ):
        built = build_harness(root, binary=binary)
    _expect(
        failures,
        condition=built == binary.resolve(),
        message="build_harness resolution",
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 1)
    ):
        status, _, err = _invoke(lambda: build_harness(root, binary=binary))
    _expect(
        failures, condition=status == 1, message=f"build_harness failure {status} {err}"
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 0)
    ):
        status, _, err = _invoke(
            lambda: build_harness(root, binary=root / "missing-harness")
        )
    _expect(failures, condition=status == 1, message="build_harness missing")
    no_build_binary = root / "prebuilt"
    no_build_binary.write_text("x", encoding="utf-8")
    adapter, record = build_iceoryx2(root, no_build=True, binary=no_build_binary)
    _expect(
        failures,
        condition=adapter == no_build_binary.resolve()
        and record["status"] == "prebuilt",
        message=f"build_iceoryx2 prebuilt {record}",
    )
    adapter, record = build_iceoryx2(
        root, no_build=True, binary=root / "missing-prebuilt"
    )
    _expect(
        failures,
        condition=adapter is None and "missing" in str(record["status"]),
        message="build_iceoryx2 missing prebuilt",
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 0)
    ):
        adapter, record = build_iceoryx2(root, binary=no_build_binary)
    _expect(
        failures,
        condition=adapter is not None and record["status"] == "ok",
        message=f"build_iceoryx2 ok {record}",
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 2)
    ):
        adapter, record = build_iceoryx2(root, binary=no_build_binary)
    _expect(
        failures,
        condition=adapter is None and "build failed" in str(record["status"]),
        message="build_iceoryx2 failed",
    )
    with mock.patch.object(subprocess, "run", side_effect=FileNotFoundError):
        adapter, record = build_iceoryx2(root, binary=no_build_binary)
    _expect(
        failures,
        condition=adapter is None and record["status"] == "cargo not found",
        message="build_iceoryx2 cargo missing",
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 0)
    ):
        adapter, record = build_iceoryx2(root, binary=root / "missing-adapter")
    _expect(
        failures,
        condition=adapter is None and "binary missing" in str(record["status"]),
        message="build_iceoryx2 binary missing",
    )
    append_command(root / "commands.txt", ["echo", "hello world"])
    _expect(
        failures,
        condition=(root / "commands.txt").read_text(encoding="utf-8").strip()
        == "echo 'hello world'",
        message="append_command",
    )
    appended = root / "appended.jsonl"
    appended.write_text('{"a":1}\n\nnot json\n[1]\n{"b":2}\n', encoding="utf-8")
    captured = io.StringIO()
    with redirect_stderr(captured):
        rows = read_appended(appended, 0)
    _expect(
        failures,
        condition=len(rows) == SELFTEST_FOUR,
        message=f"read_appended count {len(rows)}",
    )
    _expect(
        failures,
        condition=rows[0] == {"a": 1} and rows[3] == {"b": 2},
        message="read_appended objects",
    )
    _expect(
        failures,
        condition=rows[1].get("malformed") is True,
        message="read_appended malformed",
    )
    _expect(
        failures,
        condition=rows[2].get("malformed") is True,
        message="read_appended non-object",
    )
    _expect(
        failures,
        condition="warning:" in captured.getvalue(),
        message="read_appended warning",
    )
    _expect(
        failures,
        condition=read_appended(root / "missing.jsonl", 0) == [],
        message="read_appended missing",
    )
    _expect(
        failures,
        condition=read_appended(appended, appended.stat().st_size) == [],
        message="read_appended offset",
    )
    selection = _selection()
    write_environment(root, {"b": 2, "a": 1})
    _expect(
        failures,
        condition=(root / "env.json")
        .read_text(encoding="utf-8")
        .startswith('{\n  "a": 1'),
        message="write_environment",
    )
    write_manifest(root, selection, binary, {"status": "ok"})
    manifest = (root / "manifest.txt").read_text(encoding="utf-8")
    _expect(
        failures,
        condition="iceoryx2_build=ok" in manifest
        and "four_stream_warmup=per-worker" in manifest,
        message="write_manifest",
    )
    return failures


def _selftest_row_contract(root: Path) -> list[str]:
    """Return failures of row validation, attempts, and the single-row runner."""
    failures: list[str] = []
    cell = _cell()
    measured = _selftest_row(cell, SelfTestRowSpec())
    warmup = _selftest_row(cell, SelfTestRowSpec(warmup=True, status="warmup"))
    _expect(
        failures,
        condition=row_contract_problems([measured], [warmup], 0, cell, 1) == [],
        message="valid row contract",
    )
    variants = [
        ([], [], 0, 0, "wrote 0 measured"),
        ([measured, measured], [warmup, warmup], 0, 1, "wrote 2 measured"),
        ([measured], [], 2, 0, "exited with 2"),
        ([dict(measured, status="fail")], [], 0, 0, "measured status"),
        ([dict(measured, error="boom")], [], 0, 0, "measured error"),
        ([dict(measured, completion_ns=True)], [], 0, 0, "completion_ns"),
        ([dict(measured, completion_ns=0)], [], 0, 0, "completion_ns"),
        ([measured], [dict(warmup, status="pass")], 0, 1, "warmup status"),
        ([measured], [dict(warmup, error="boom")], 0, 1, "warmup error"),
    ]
    for measured_rows, warmup_rows, code, warm, needle in variants:
        problems = row_contract_problems(measured_rows, warmup_rows, code, cell, warm)
        _expect(
            failures,
            condition=any(needle in problem for problem in problems),
            message=f"row contract missed {needle}: {problems}",
        )
    bad = dict(measured)
    bad["stream_id"] = "0x1"
    _expect(
        failures,
        condition=row_identity_problems(bad, expected_row(cell)) != [],
        message="bad identity",
    )
    attempt_dir = root / "attempt"
    attempt_dir.mkdir()
    attempt_file = attempt_dir / "attempt.jsonl"
    attempt_file.write_text("old\n", encoding="utf-8")
    context = _context(root, _fake_harness(root))
    attempt = prepare_row_attempt(context, cell)
    _expect(
        failures,
        condition=not attempt.attempt_jsonl.exists(),
        message="prepare_row_attempt did not clear",
    )
    _expect(
        failures,
        condition=attempt.log_path.parent.exists(),
        message="attempt log directory",
    )
    command = single_row_command(context, attempt, 1, ["--prezero"])
    _expect(
        failures,
        condition=sum("--warmup=1" in item for item in command) == 1,
        message="single_row_command warmup",
    )
    _expect(
        failures,
        condition=command[-1] == "--prezero",
        message="single_row_command extra",
    )
    _expect(
        failures,
        condition=single_row_command(context, attempt, 0, [])[0]
        == str(context.harness),
        message="single_row_command harness",
    )
    _expect(
        failures,
        condition=row_identity_for(cell).bytes_ == 1 << 20,
        message="row identity",
    )
    log_path = context.out_dir / "logs" / "run.log"
    code, elapsed = run_logged([sys.executable, "-c", "pass"], log_path)
    _expect(
        failures, condition=code == 0 and elapsed >= 0, message="run_logged success"
    )
    with (
        mock.patch.object(
            sys.modules[__name__], "spawn_tracked", side_effect=KeyboardInterrupt
        ),
        mock.patch.object(sys.modules[__name__], "terminate_group") as terminate,
    ):
        with suppress(KeyboardInterrupt):
            run_logged([sys.executable, "-c", "pass"], log_path)
        _expect(
            failures,
            condition=terminate.call_count == 1,
            message="run_logged did not terminate",
        )
    attempt.attempt_jsonl.write_text('{"bad": true}\n', encoding="utf-8")
    reject_attempt(attempt, "reason", context)
    _expect(
        failures,
        condition=(attempt.run_dir / "rejected.jsonl").exists(),
        message="reject_attempt copy",
    )
    _expect(
        failures,
        condition=context.jsonl.exists(),
        message="reject_attempt jsonl",
    )
    empty_attempt = prepare_row_attempt(context, _cell(rep=1))
    empty_attempt.attempt_jsonl.write_bytes(b"")
    reject_attempt(empty_attempt, "reason", context)
    dir_attempt = prepare_row_attempt(context, _cell(rep=2))
    dir_attempt.attempt_jsonl.mkdir()
    reject_attempt(dir_attempt, "reason", context)
    _expect(failures, condition=True, message="")
    return failures


def _selftest_single_stream(root: Path) -> list[str]:
    """Return failures of the single-stream runner with the fake harness."""
    failures: list[str] = []
    fake = _fake_harness(root)
    context = _context(root, fake)
    cell = _cell()
    _expect(failures, condition=run_row(context, cell, 0, []), message="run_row pass")
    _expect(failures, condition=run_row(context, cell, 1, []), message="run_row warmup")
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "fail-status"}):
        _expect(
            failures,
            condition=not run_row(context, _cell(rep=3), 0, []),
            message="run_row fail status",
        )
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "bad-identity"}):
        _expect(
            failures,
            condition=not run_row(context, _cell(rep=4), 0, []),
            message="run_row bad identity",
        )
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "malformed"}):
        _expect(
            failures,
            condition=not run_row(context, _cell(rep=5), 0, []),
            message="run_row malformed",
        )
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "nonzero"}):
        _expect(
            failures,
            condition=not run_row(context, _cell(rep=6), 0, []),
            message="run_row nonzero",
        )
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "too-many"}):
        _expect(
            failures,
            condition=not run_row(context, _cell(rep=7), 0, []),
            message="run_row too many",
        )
    return failures


def _selftest_environment_probes(root: Path) -> list[str]:
    """Return failures of the environment-probing helpers."""
    failures: list[str] = []
    with (
        mock.patch.object(sys, "platform", "darwin"),
        mock.patch.object(sys.modules[__name__], "command_output", return_value="M"),
    ):
        _expect(failures, condition=_cpu_model() == "M", message="cpu model darwin")
    with (
        mock.patch.object(sys, "platform", "darwin"),
        mock.patch.object(sys.modules[__name__], "command_output", return_value=None),
    ):
        _expect(
            failures, condition=_cpu_model() == "N/A", message="cpu model darwin N/A"
        )
    cpuinfo = root / "cpuinfo"
    cpuinfo.write_text(
        "processor: 0\nmodel name\t: Test CPU\ncpu MHz: 1\n", encoding="utf-8"
    )
    with mock.patch.object(sys, "platform", "linux"):
        _expect(
            failures,
            condition=_cpu_model(cpuinfo) == "Test CPU",
            message="cpu model linux",
        )
        _expect(
            failures,
            condition=_cpu_model(root / "missing-cpuinfo") == "N/A",
            message="cpu model missing",
        )
        empty_cpuinfo = root / "empty-cpuinfo"
        empty_cpuinfo.write_text("processor: 0\n", encoding="utf-8")
        _expect(
            failures,
            condition=_cpu_model(empty_cpuinfo) == "N/A",
            message="cpu model no name",
        )
        _expect(
            failures, condition=_cpu_model(root) == "N/A", message="cpu model directory"
        )
    governor = root / "governor"
    governor.write_text("performance\n", encoding="utf-8")
    _expect(
        failures,
        condition=_cpu_governor(governor) == "performance",
        message="governor value",
    )
    _expect(
        failures,
        condition=_cpu_governor(root / "missing-governor") == "N/A",
        message="governor missing",
    )
    _expect(
        failures, condition=_cpu_governor(root) == "N/A", message="governor directory"
    )
    with mock.patch.object(os, "sched_getaffinity", return_value={2, 0}, create=True):
        _expect(
            failures, condition=_cpu_affinity() == [0, 2], message="affinity success"
        )
    with mock.patch.object(os, "sched_getaffinity", side_effect=OSError, create=True):
        _expect(
            failures, condition=_cpu_affinity() == "N/A", message="affinity failure"
        )
    with (
        mock.patch.dict(os.environ, {"CC": "cc"}),
        mock.patch.object(
            sys.modules[__name__], "command_output", return_value="cc version"
        ),
    ):
        _expect(
            failures,
            condition=_compiler_version() == "cc version",
            message="compiler cc",
        )
    with (
        mock.patch.dict(os.environ, {"CC": '"'}),
        mock.patch.object(
            sys.modules[__name__], "command_output", side_effect=[None, "fallback"]
        ),
    ):
        _expect(
            failures,
            condition=_compiler_version() == "fallback",
            message="compiler fallback",
        )
    with mock.patch.object(sys.modules[__name__], "command_output", return_value=None):
        _expect(
            failures, condition=_compiler_version() == "N/A", message="compiler N/A"
        )
    meminfo = root / "meminfo"
    meminfo.write_text("MemTotal:       1024 kB\n", encoding="utf-8")
    _expect(
        failures, condition=_mem_total(meminfo) == "1024 kB", message="mem_total value"
    )
    no_mem = root / "no-mem"
    no_mem.write_text("MemFree: 1 kB\n", encoding="utf-8")
    _expect(
        failures, condition=_mem_total(no_mem) is None, message="mem_total without line"
    )
    _expect(
        failures,
        condition=_mem_total(root / "missing-mem") is None,
        message="mem_total missing",
    )
    _expect(failures, condition=_mem_total(root) is None, message="mem_total directory")
    shm = root / "shm"
    shm.mkdir()
    _expect(
        failures,
        condition=isinstance(_dev_shm_bytes(shm), int),
        message="dev_shm value",
    )
    _expect(
        failures,
        condition=_dev_shm_bytes(root / "missing-shm") is None,
        message="dev_shm missing",
    )
    return failures


def _selftest_git_state() -> list[str]:
    """Return failures of the git state probe."""
    failures: list[str] = []
    with (
        mock.patch.object(sys.modules[__name__], "command_output", return_value="abc"),
        mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess([], 0, " M file\n", ""),
        ),
    ):
        state = _git_state()
    _expect(
        failures,
        condition=state.head == "abc"
        and state.dirty is True
        and state.status == ["M file"],
        message=f"git dirty {state}",
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 1, "", "")
    ):
        state = _git_state()
    _expect(
        failures,
        condition=state.query == "failed" and state.dirty is None,
        message="git failed status",
    )
    with mock.patch.object(subprocess, "run", side_effect=FileNotFoundError):
        state = _git_state()
    _expect(failures, condition=state.query == "failed", message="git missing")
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "", "")
    ):
        state = _git_state()
    _expect(
        failures,
        condition=state.dirty is False and state.status == [],
        message="git clean",
    )
    return failures


def _selftest_environment_record(root: Path) -> list[str]:
    """Return failures of the full environment record."""
    failures: list[str] = []
    harness = root / "environment-harness"
    harness.write_text("x", encoding="utf-8")
    with (
        mock.patch.object(
            sys.modules[__name__],
            "_git_state",
            return_value=GitState("head", dirty=False, query="ok", status=[]),
        ),
        mock.patch.object(sys.modules[__name__], "_cpu_model", return_value="cpu"),
        mock.patch.object(sys.modules[__name__], "_cpu_governor", return_value="gov"),
        mock.patch.object(sys.modules[__name__], "_cpu_affinity", return_value=[0]),
        mock.patch.object(
            sys.modules[__name__], "_compiler_version", return_value="cc"
        ),
        mock.patch.object(sys.modules[__name__], "_mem_total", return_value="1 kB"),
        mock.patch.object(sys.modules[__name__], "_dev_shm_bytes", return_value=123),
        mock.patch.object(
            sys.modules[__name__], "redis_environment", return_value={"redis": True}
        ),
        mock.patch.object(
            sys.modules[__name__], "nats_environment", return_value={"nats": True}
        ),
        mock.patch.dict(os.environ, {"MPMC_TEST": "1", "UNRELATED": "x"}),
        mock.patch.object(sys.modules[__name__], "command_output", return_value="tool"),
    ):
        env = environment("", "127.0.0.1", 0, harness, {"status": "ok"})
    _expect(
        failures, condition=env["mem_total"] == "1 kB", message="environment mem_total"
    )
    _expect(
        failures,
        condition=env["dev_shm_bytes"] == SELFTEST_123,
        message="environment shm",
    )
    _expect(
        failures,
        condition=env["env"] == {"MPMC_TEST": "1"},
        message=f"environment env {env['env']}",
    )
    _expect(
        failures,
        condition=env["harness_sha256"] == file_digest(harness),
        message="environment digest",
    )
    _expect(
        failures,
        condition=env["broker"] == {"redis": {"redis": True}, "nats": {"nats": True}},
        message="environment brokers",
    )
    with (
        mock.patch.object(sys.modules[__name__], "_mem_total", return_value=None),
        mock.patch.object(sys.modules[__name__], "_dev_shm_bytes", return_value=None),
        mock.patch.object(sys.modules[__name__], "redis_environment", return_value={}),
        mock.patch.object(sys.modules[__name__], "nats_environment", return_value={}),
        mock.patch.object(sys.modules[__name__], "command_output", return_value=None),
    ):
        env = environment("", "h", 0, harness, {})
    _expect(
        failures,
        condition="mem_total" not in env and "dev_shm_bytes" not in env,
        message="environment omitted probes",
    )
    _expect(
        failures,
        condition=env["build"]["cargo"] == "N/A",
        message="environment cargo N/A",
    )
    return failures


def _selftest_four_stream_runs(root: Path) -> list[str]:
    """Return failures of the four-stream orchestration paths."""
    failures: list[str] = []
    module = sys.modules[__name__]
    fake = _fake_harness(root)
    context = _context(root, fake, barrier_timeout_s=2.0, deadline_ms=5000)
    cell = _cell(rep=10)
    passed, aggregate, components = run_four_stream_attempt(
        context, cell, warmup=False, extra_args=[]
    )
    _expect(failures, condition=passed, message=f"four-stream pass failed: {aggregate}")
    _expect(
        failures,
        condition=len(components) == FOUR_STREAMS,
        message="four-stream components",
    )
    _expect(
        failures,
        condition=aggregate["completion_ns"] > 0,
        message="four-stream makespan",
    )
    passed, aggregate, _ = run_four_stream_attempt(
        context, _cell(rep=11), warmup=True, extra_args=[]
    )
    _expect(
        failures,
        condition=passed and aggregate["warmup"] is True,
        message=f"four-stream warmup {aggregate['status']}",
    )
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "bad-component"}):
        passed, aggregate, _ = run_four_stream_attempt(
            context, _cell(rep=12), warmup=False, extra_args=[]
        )
    _expect(
        failures,
        condition=not passed and aggregate["status"] == "fail",
        message="four-stream bad component",
    )
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "nonzero"}):
        passed, aggregate, _ = run_four_stream_attempt(
            context, _cell(rep=13), warmup=False, extra_args=[]
        )
    _expect(failures, condition=not passed, message="four-stream nonzero")
    with mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "no-ready"}):
        short = _context(root, fake, barrier_timeout_s=0.1, deadline_ms=1000)
        passed, aggregate, _ = run_four_stream_attempt(
            short, _cell(rep=14), warmup=False, extra_args=[]
        )
    _expect(failures, condition=not passed, message="four-stream no-ready")
    with mock.patch.object(
        module, "start_streams", side_effect=OSError("spawn failed")
    ):
        passed, aggregate, _ = run_four_stream_attempt(
            context, _cell(rep=15), warmup=False, extra_args=[]
        )
    _expect(
        failures,
        condition=not passed and "orchestration failed" in aggregate["error"],
        message=f"four-stream OSError {aggregate}",
    )
    magic = mock.MagicMock()
    magic.poll.return_value = None

    def add_magic(
        _context: RunContext, attempt: FourStreamAttempt, *_a: object, **_k: object
    ) -> None:
        """Register one live fake process."""
        attempt.processes.append(magic)

    with (
        mock.patch.object(module, "start_streams", side_effect=add_magic),
        mock.patch.object(module, "await_ready", return_value="not ready"),
        mock.patch.object(module, "terminate_group"),
        mock.patch.object(module, "abort_barrier") as abort,
    ):
        magic_attempt = run_four_stream_attempt(
            context, _cell(rep=16), warmup=False, extra_args=[]
        )
    _expect(
        failures,
        condition=not magic_attempt[0] and abort.call_count >= 1,
        message="four-stream finally abort",
    )
    return failures


def _selftest_plans(root: Path) -> list[str]:  # noqa: PLR0915 - fixture matrix
    """Return failures of the plan, selection, and lock helpers."""
    failures: list[str] = []
    module = sys.modules[__name__]
    cell = _cell()
    key = plan_key(
        {
            "adapter": "mpmc",
            "kind": "document",
            "track": "object",
            "bytes": 1 << 20,
            "chunk": 1 << 16,
            "rep": 0,
            "streams": 1,
        }
    )
    _expect(
        failures,
        condition=key == ("mpmc", "document", "object", 1 << 20, 1 << 16, 0, 1),
        message=f"plan_key {key}",
    )
    _expect(failures, condition=cell_plan_key(cell, 1) == key, message="cell_plan_key")
    request = PlanRequest(
        adapters=["mpmc", "iceoryx2"],
        sizes=["1M", "4G"],
        chunks=["1M", "4M"],
        kinds=["document"],
        tracks=["object", "transport"],
        reps=5,
        streams=4,
        prezero=True,
        skip_reasons={"iceoryx2": "missing"},
    )
    plan = build_plan(request)
    _expect(
        failures,
        condition=len(plan) == SELFTEST_PLAN_ROWS,
        message=f"build_plan count {len(plan)}",
    )
    skipped = [entry for entry in plan if entry["status"] == "skip"]
    _expect(
        failures,
        condition=len(skipped) == SELFTEST_SKIP_ROWS,
        message=f"build_plan skips {len(skipped)}",
    )
    plan_path = root / "plan.jsonl"
    write_plan(plan_path, plan)
    _expect(
        failures,
        condition=len(plan_path.read_text(encoding="utf-8").splitlines()) == len(plan),
        message="write_plan",
    )
    try:
        _interrupt(15, None)
    except KeyboardInterrupt as error:
        _expect(failures, condition="15" in str(error), message="interrupt message")
    fd = acquire_runner_lock()
    os.close(fd)
    with mock.patch.object(
        tempfile, "gettempdir", return_value=str(root / "missing-lock-dir")
    ):
        status, _, _ = _invoke(acquire_runner_lock)
    _expect(failures, condition=status == 1, message="lock directory missing")
    with mock.patch.object(os, "open", side_effect=OSError("nope")):
        status, _, _ = _invoke(acquire_runner_lock)
    _expect(failures, condition=status == 1, message="lock open failure")
    with mock.patch.object(
        os, "fstat", return_value=types.SimpleNamespace(st_mode=0, st_uid=os.geteuid())
    ):
        status, _, _ = _invoke(acquire_runner_lock)
    _expect(failures, condition=status == 1, message="lock non-regular")
    with mock.patch.object(
        os,
        "fstat",
        return_value=types.SimpleNamespace(
            st_mode=stat.S_IFREG, st_uid=os.geteuid() + 1
        ),
    ):
        status, _, _ = _invoke(acquire_runner_lock)
    _expect(failures, condition=status == 1, message="lock wrong owner")
    with mock.patch.object(fcntl, "flock", side_effect=OSError):
        status, _, _ = _invoke(acquire_runner_lock)
    _expect(failures, condition=status == 1, message="lock busy")
    parser = build_parser()
    args = parser.parse_args(
        [
            "--sizes",
            "1M",
            "--chunks",
            "64K",
            "--reps",
            "2",
            "--streams",
            "4",
            "--large",
            "--prezero",
            "--cleanup-sidecars",
        ]
    )
    selection = selection_from(args)
    _expect(
        failures,
        condition=selection.sizes == ["1M", "4G", "8G"],
        message=f"selection sizes {selection.sizes}",
    )
    _expect(
        failures,
        condition=selection.deadline_ms == LARGE_DEADLINE_MS,
        message="selection deadline",
    )
    _expect(
        failures,
        condition=selection.streams == FOUR_STREAMS and selection.prezero,
        message="selection streams",
    )
    args = parser.parse_args(["--sizes", "1M", "--deadline-ms", "7"])
    _expect(
        failures,
        condition=selection_from(args).deadline_ms == SELFTEST_SEVEN,
        message="selection explicit deadline",
    )
    for argv in (["--sizes", "bad"], ["--chunks", "bad"]):

        def select(_argv: list[str] = argv) -> RunSelection:
            """Parse and normalize one rejected selection."""
            return selection_from(parser.parse_args(_argv))

        status, _, _ = _invoke(select)
        _expect(failures, condition=status == 1, message=f"selection rejection {argv}")
    args = parser.parse_args(["--out", str(root / "out-base")])
    out_dir = output_dir(args)
    _expect(
        failures,
        condition=out_dir.is_dir() and (out_dir / "logs").is_dir(),
        message="output_dir",
    )
    override = root / "override-harness"
    override.write_text("x", encoding="utf-8")
    _expect(
        failures,
        condition=resolve_harness(selection, out_dir, override) == override.resolve(),
        message="resolve override",
    )
    status, _, _ = _invoke(
        lambda: resolve_harness(selection, out_dir, root / "missing-override")
    )
    _expect(failures, condition=status == 1, message="resolve missing")
    no_build = replace(selection, no_build=True)
    with mock.patch.object(Path, "resolve", return_value=override):
        _expect(
            failures,
            condition=resolve_harness(no_build, out_dir, None) == override,
            message="resolve no-build",
        )
    with mock.patch.object(module, "build_harness", return_value=override):
        _expect(
            failures,
            condition=resolve_harness(selection, out_dir, None) == override,
            message="resolve build",
        )
    return failures


def _selftest_matrix(root: Path) -> list[str]:
    """Return failures of skip recording, cell iteration, and matrix dispatch."""
    failures: list[str] = []
    module = sys.modules[__name__]
    selection = _selection(
        prezero=True,
        redis_socket=str(root / "redis.sock"),
        redis_pid=7,
        nats_port=4222,
        nats_pid=8,
    )
    _expect(
        failures,
        condition=adapter_skip_reason(selection, "mpmc", None, {}) == "",
        message="skip mpmc",
    )
    _expect(
        failures,
        condition="could not build"
        in adapter_skip_reason(selection, "iceoryx2", None, {"status": "failed"}),
        message="skip iceoryx",
    )
    _expect(
        failures,
        condition=adapter_skip_reason(selection, "redis", None, {}) == "",
        message="skip redis ready",
    )
    _expect(
        failures,
        condition=adapter_skip_reason(_selection(), "redis", None, {})
        == "no --redis-socket",
        message="skip redis missing",
    )
    _expect(
        failures,
        condition=adapter_skip_reason(_selection(), "nats", None, {})
        == "no --nats-port",
        message="skip nats missing",
    )
    _expect(
        failures,
        condition="not available"
        in adapter_skip_reason(selection, "unknown", None, {}),
        message="skip unknown",
    )
    skip = skip_row("redis", selection, "reason")
    _expect(
        failures,
        condition=skip["status"] == "skip"
        and skip["scope"] == "adapter"
        and skip["streams"] == 1,
        message="skip_row",
    )
    jsonl = root / "skip-results.jsonl"
    recording = _selection(adapters=["mpmc", "redis", "nats", "unknown"])
    reasons = record_skips(recording, None, {}, jsonl)
    _expect(
        failures,
        condition=set(reasons) == {"redis", "nats", "unknown"},
        message=f"record_skips {reasons}",
    )
    _expect(
        failures,
        condition=len(jsonl.read_text(encoding="utf-8").splitlines()) == SELFTEST_THREE,
        message="record_skips rows",
    )
    _expect(
        failures,
        condition=adapter_extra_args(selection, "mpmc", None) == ["--prezero"],
        message="extra mpmc",
    )
    iceoryx = adapter_extra_args(selection, "iceoryx2", root / "ice")
    _expect(
        failures,
        condition=iceoryx[0].startswith("--iceoryx-binary=")
        and iceoryx[-1] == "--prezero",
        message=f"extra iceoryx {iceoryx}",
    )
    redis = adapter_extra_args(selection, "redis", None)
    _expect(
        failures,
        condition=any(item.startswith("--redis-socket=") for item in redis)
        and "--server-pid=7" in redis,
        message=f"extra redis {redis}",
    )
    nats = adapter_extra_args(selection, "nats", None)
    _expect(
        failures,
        condition="--nats-port=4222" in nats and "--server-pid=8" in nats,
        message=f"extra nats {nats}",
    )
    ordering = _selection(adapters=["mpmc", "iceoryx2"], reps=2, tracks=["object"])
    cells = list(iter_cells(ordering, ["mpmc", "iceoryx2"]))
    _expect(
        failures,
        condition=[cell.adapter for cell in cells]
        == ["mpmc", "iceoryx2", "iceoryx2", "mpmc"],
        message=f"iter_cells order {[cell.adapter for cell in cells]}",
    )
    large_cells = list(iter_cells(_selection(sizes=["4G"], reps=9), ["mpmc"]))
    _expect(
        failures,
        condition=len(large_cells) == SELFTEST_THREE,
        message="iter_cells large reps",
    )
    context = _context(root, root / "harness")
    with mock.patch.object(module, "run_row", side_effect=[True, False]):
        failed = run_cell(context, _selection(), _cell(), {}, [])
    _expect(failures, condition=failed == 0, message="run_cell single pass")
    with mock.patch.object(module, "run_row", side_effect=[False]):
        failed = run_cell(context, _selection(), _cell(), {}, [])
    _expect(failures, condition=failed == 1, message="run_cell single fail")
    plan_row = {"status": "planned"}
    plan_index = {cell_plan_key(_cell(), 1): plan_row}
    with mock.patch.object(module, "run_row", return_value=True):
        run_cell(context, _selection(), _cell(), plan_index, [])
    _expect(
        failures, condition=plan_row["status"] == "pass", message="run_cell plan pass"
    )
    with (
        mock.patch.object(
            module,
            "run_four_stream_attempt",
            return_value=(False, {"status": "fail"}, [{"component": True}]),
        ),
        mock.patch.object(module, "append_jsonl") as append,
    ):
        failed = run_cell(
            context, _selection(streams=FOUR_STREAMS, warmup=1), _cell(), {}, []
        )
    _expect(
        failures,
        condition=failed == SELFTEST_TWO and append.call_count == SELFTEST_TWO,
        message=f"run_cell four {failed}",
    )
    with (
        mock.patch.object(
            module, "iter_cells", return_value=iter([_cell(), _cell(rep=1)])
        ),
        mock.patch.object(module, "run_cell", side_effect=[0, 2]),
    ):
        total = run_matrix(_selection(), context, ["mpmc"], {}, None)
    _expect(failures, condition=total == SELFTEST_TWO, message="run_matrix failures")
    return failures


def _selftest_artifacts_and_summary(root: Path) -> list[str]:
    """Return failures of summarizer and sidecar invocation."""
    failures: list[str] = []
    module = sys.modules[__name__]
    context = _context(root / "summary", root / "harness")
    cell = _cell()
    row = _selftest_row(cell, SelfTestRowSpec())
    row.update({"streams": 1, "aggregate": False, "component": False, "config": {}})
    append_jsonl(context.jsonl, [row])
    request = PlanRequest(
        ["mpmc"],
        ["1M"],
        ["64K"],
        ["document"],
        ["object"],
        1,
        1,
        prezero=False,
        skip_reasons={},
    )
    plan_path = context.out_dir / "plan.jsonl"
    write_plan(plan_path, build_plan(request))
    _expect(
        failures,
        condition=run_summarizer(context, plan_path) == 0,
        message="run_summarizer",
    )
    _expect(
        failures,
        condition=(context.out_dir / "summary.md").exists(),
        message="run_summarizer markdown",
    )
    _expect(
        failures,
        condition=(context.out_dir / "summary.csv").exists(),
        message="run_summarizer csv",
    )
    _expect(
        failures,
        condition=run_sidecar_cleanup(context),
        message="run_sidecar_cleanup success",
    )
    with mock.patch.object(
        subprocess, "run", return_value=subprocess.CompletedProcess([], 1)
    ):
        _expect(
            failures,
            condition=not run_sidecar_cleanup(context),
            message="run_sidecar_cleanup failure",
        )
    _expect(
        failures,
        condition="clean_shm_sidecars.py"
        in context.commands.read_text(encoding="utf-8"),
        message="cleanup command log",
    )
    del module
    return failures


def _selftest_main(root: Path) -> list[str]:
    """Return failures of the full runner command-line dispatch."""
    failures: list[str] = []
    module = sys.modules[__name__]
    fake = _fake_harness(root)
    out = root / "main-out"
    base = [
        "--sizes",
        "1M",
        "--chunks",
        "64K",
        "--kinds",
        "document",
        "--tracks",
        "object",
        "--reps",
        "1",
        "--warmup",
        "0",
        "--out",
        str(out),
        "--harness",
        str(fake),
        "--no-build",
    ]
    with (
        mock.patch.object(module, "environment", return_value={}),
        mock.patch.object(module, "acquire_runner_lock", return_value=0),
        mock.patch.object(module, "run_summarizer", return_value=0),
    ):
        status, output, err = _invoke(lambda: main(base))
    _expect(
        failures,
        condition=status == 0 and "artifacts:" in output and err == "",
        message=f"main success {status} {err}",
    )
    with (
        mock.patch.object(module, "environment", return_value={}),
        mock.patch.object(module, "acquire_runner_lock", return_value=0),
        mock.patch.object(module, "run_summarizer", return_value=0),
        mock.patch.object(module, "run_sidecar_cleanup", return_value=False),
    ):
        status, _, err = _invoke(lambda: main([*base, "--cleanup-sidecars"]))
    _expect(
        failures,
        condition=status == 1 and "cleanup_ok=False" in err,
        message=f"main cleanup failure {status} {err}",
    )
    with (
        mock.patch.object(module, "environment", return_value={}),
        mock.patch.object(module, "acquire_runner_lock", return_value=0),
        mock.patch.object(module, "run_summarizer", return_value=0),
        mock.patch.object(
            module, "build_iceoryx2", return_value=(fake, {"status": "ok"})
        ),
    ):
        status, _, err = _invoke(lambda: main([*base, "--adapters", "iceoryx2"]))
    _expect(
        failures,
        condition=status == 0 and err == "",
        message=f"main iceoryx {status} {err}",
    )
    with (
        mock.patch.object(module, "environment", return_value={}),
        mock.patch.object(module, "acquire_runner_lock", return_value=0),
        mock.patch.object(module, "run_summarizer", return_value=0),
    ):
        status, _, err = _invoke(
            lambda: main([*base, "--adapters", "mpmc,redis,nats,unknown"])
        )
    _expect(
        failures,
        condition=status == 1 and "skipped=3" in err,
        message=f"main skips {status} {err}",
    )
    with (
        mock.patch.object(module, "environment", return_value={}),
        mock.patch.object(module, "acquire_runner_lock", return_value=0),
        mock.patch.object(module, "run_summarizer", return_value=1),
    ):
        status, _, err = _invoke(lambda: main(base))
    _expect(
        failures,
        condition=status == 1 and "summary_exit=1" in err,
        message=f"main summary failure {status} {err}",
    )
    with (
        mock.patch.dict(os.environ, {"LARGE_COMPARE_FAKE_MODE": "fail-status"}),
        mock.patch.object(module, "environment", return_value={}),
        mock.patch.object(module, "acquire_runner_lock", return_value=0),
        mock.patch.object(module, "run_summarizer", return_value=0),
    ):
        status, _, err = _invoke(lambda: main(base))
    _expect(
        failures,
        condition=status == 1 and "failures=1" in err,
        message=f"main row failure {status} {err}",
    )

    def raising_main(_argv: list[str] | None = None) -> int:
        msg = "stop"
        raise KeyboardInterrupt(msg)

    original = globals()["main"]
    globals()["main"] = raising_main
    try:
        status, _, err = _invoke(cli)
    finally:
        globals()["main"] = original
    _expect(
        failures,
        condition=status == SELFTEST_INTERRUPT_STATUS and "interrupted" in err,
        message=f"cli interrupt {status} {err}",
    )
    namespace = runpy.run_path(
        str(Path(__file__).resolve()),
        run_name="bench_large_compare_selftest",
    )
    _expect(
        failures,
        condition=namespace.get("__name__") == "bench_large_compare_selftest",
        message="import guard",
    )
    return failures


def _selftest_failure_paths() -> list[str]:
    """Return failures for the self-test reporting path itself."""
    failures: list[str] = []
    recorded: list[str] = []
    _expect(recorded, condition=False, message="probe")
    _expect(failures, condition=recorded == ["probe"], message="failure recording")
    with redirect_stderr(io.StringIO()):
        bad_report = _report_runner_selftest(["probe"])
    _expect(failures, condition=bad_report == 1, message="failure report status")
    return failures


def _selftest_edge_cases(root: Path) -> list[str]:  # noqa: PLR0915, C901 - edge matrix
    """Return failures for the remaining single-branch edge cases."""
    failures: list[str] = []
    module = sys.modules[__name__]
    fake = _fake_harness(root)
    context = _context(root / "edge", fake)
    adapter, record = build_iceoryx2(root / "ice-default", no_build=True)
    _expect(
        failures,
        condition=adapter is None and "missing" in str(record["status"]),
        message="build_iceoryx2 default binary",
    )
    signal_path = root / "signal-rows.jsonl"
    fake_signal = types.SimpleNamespace(
        SIGINT=2, SIGTERM=15, SIGKILL=9, SIG_BLOCK=1, SIG_SETMASK=2
    )
    append_validated_rows(signal_path, [{"a": 1}])
    with mock.patch.object(module, "signal", fake_signal):
        append_validated_rows(signal_path, [{"b": 2}])
    _expect(
        failures,
        condition=len(signal_path.read_text(encoding="utf-8").splitlines())
        == SELFTEST_TWO,
        message="append without pthread_sigmask",
    )
    directory_path = root / "append-directory"
    directory_path.mkdir()

    def append_rejected(path: Path, rows: list[JsonObject]) -> bool:
        """Return whether append_validated_rows rejects a path."""
        try:
            append_validated_rows(path, rows)
        except BenchmarkError:
            return True
        return False

    _expect(
        failures,
        condition=append_rejected(directory_path, [{"a": 1}]),
        message="append accepted a directory",
    )
    _expect(
        failures,
        condition=not append_rejected(root / "valid-append.jsonl", [{"a": 1}]),
        message="append rejected a file",
    )
    missing_attempt = prepare_row_attempt(context, _cell(rep=20))
    missing_attempt.attempt_jsonl.unlink(missing_ok=True)
    reject_attempt(missing_attempt, "no rows", context)
    _expect(
        failures,
        condition=context.jsonl.exists(),
        message="reject_attempt without a file",
    )
    barrier_path = root / "barrier-boom.bin"

    def barrier_rejected(path: Path) -> bool:
        """Return whether barrier_create rejects an mmap failure."""
        try:
            barrier_create(path, FOUR_STREAMS)
        except OSError:
            return True
        return False

    with mock.patch.object(module.mmap, "mmap", side_effect=OSError("boom")):
        _expect(
            failures,
            condition=barrier_rejected(barrier_path),
            message="barrier_create accepted an mmap failure",
        )
    _expect(
        failures,
        condition=not barrier_path.exists(),
        message="barrier_create left the file",
    )
    _expect(
        failures,
        condition=not barrier_rejected(root / "barrier-good.bin"),
        message="barrier_create rejected a valid file",
    )
    live_barrier = root / "barrier-live.bin"
    live_mapping, live_handle = barrier_create(live_barrier, FOUR_STREAMS)

    def command_rejected() -> bool:
        """Return whether barrier_command rejects a failure."""
        try:
            barrier_command(fake, live_barrier, FOUR_STREAMS, "go")
        except BenchmarkError:
            return True
        return False

    try:
        with mock.patch.object(
            subprocess, "run", side_effect=subprocess.TimeoutExpired([], 1)
        ):
            _expect(
                failures,
                condition=command_rejected(),
                message="barrier_command accepted a timeout",
            )
        _expect(
            failures,
            condition=not command_rejected(),
            message="barrier_command rejected a valid go",
        )
        for name, environment in (
            ("failure", {"LARGE_COMPARE_FAKE_BARRIER_FAIL": "1"}),
            ("bad stdout", {"LARGE_COMPARE_FAKE_BARRIER_BAD_STDOUT": "1"}),
        ):
            with mock.patch.dict(os.environ, environment):
                _expect(
                    failures,
                    condition=command_rejected(),
                    message=f"barrier_command accepted {name}",
                )
    finally:
        live_mapping.close()
        live_handle.close()
    real_processes: list[subprocess.Popen[bytes]] = []
    log_path = context.out_dir / "logs" / "spawn.log"
    with log_path.open("w", encoding="utf-8") as log:
        process = spawn_tracked(
            [sys.executable, "-c", "pass"], log, log, real_processes
        )
        process.wait()
        with mock.patch.object(module, "signal", fake_signal):
            terminate_group(real_processes)
    _expect(failures, condition=process.returncode == 0, message="spawn_tracked child")
    restore_calls: list[int] = []

    class FakeProcess:
        """A process double for spawn and termination tests."""

        pid = 424242
        returncode: int | None = None

        def poll(self) -> int | None:
            """Return the configured exit status."""
            return self.returncode

        def wait(self, timeout: float | None = None) -> int:
            """Raise a timeout like a live process."""
            raise subprocess.TimeoutExpired([], timeout or 0.0)

    def fake_popen(_command: list[str], **kwargs: object) -> FakeProcess:
        """Invoke the preexec hook and return one fake process."""
        preexec = kwargs.get("preexec_fn")
        if callable(preexec):
            preexec()
            restore_calls.append(1)
        return FakeProcess()

    with (
        mock.patch.object(subprocess, "Popen", side_effect=fake_popen),
        log_path.open("w", encoding="utf-8") as fake_log,
        mock.patch.object(module, "signal") as masked_signal,
    ):
        masked_signal.SIGINT = 2
        masked_signal.SIGTERM = 15
        masked_signal.SIG_BLOCK = 1
        masked_signal.SIG_SETMASK = 2
        masked_signal.pthread_sigmask.return_value = {2}
        fake_process = spawn_tracked(["fake"], fake_log, fake_log, [])
    _expect(
        failures,
        condition=isinstance(fake_process, FakeProcess) and bool(restore_calls),
        message="spawn restore",
    )
    with (
        mock.patch.object(subprocess, "Popen", side_effect=fake_popen),
        mock.patch.object(module, "signal", fake_signal),
        log_path.open("w", encoding="utf-8") as fake_log,
    ):
        spawn_tracked(["fake-no-mask"], fake_log, fake_log, [])
    clock = [0.0]

    def monotonic() -> float:
        """Advance a fake clock on every query."""
        clock[0] += 1.0
        return clock[0]

    with (
        mock.patch.object(module.time, "monotonic", side_effect=monotonic),
        mock.patch.object(module.time, "sleep") as sleep,
        mock.patch.object(module.os, "kill", side_effect=ProcessLookupError),
        mock.patch.object(module.os, "killpg", side_effect=ProcessLookupError),
    ):
        terminate_group_unmasked(cast("Any", [FakeProcess()]))
    _expect(failures, condition=sleep.call_count > 0, message="terminate loops")
    rows = [
        _selftest_row(
            _cell(), SelfTestRowSpec(stream_index=index, streams=FOUR_STREAMS)
        )
        for index in range(FOUR_STREAMS)
    ]
    without_geometry = [dict(row) for row in rows]
    for row in without_geometry:
        del row["chunks"], row["window"], row["slots"]
    no_geometry = aggregate_row(
        _cell(),
        "no-geometry",
        without_geometry,
        AggregateState(warmup=False, failure=""),
    )
    _expect(
        failures,
        condition=no_geometry["chunks"] == SELFTEST_SIXTEEN,
        message="aggregate geometry fallback",
    )
    no_timestamps = [dict(row, started_ns=0, finished_ns=0) for row in rows]
    bad_times = aggregate_row(
        _cell(), "bad-times", no_timestamps, AggregateState(warmup=False, failure="")
    )
    _expect(
        failures,
        condition="missing started_ns" in bad_times["error"],
        message="aggregate missing timestamps",
    )
    iceoryx_component = synthetic_component(
        _cell(adapter="iceoryx2"), 0, "label", "error", warmup=False
    )
    _expect(
        failures,
        condition=iceoryx_component["slots"] == iceoryx_component["window"] + 1,
        message="synthetic iceoryx slots",
    )
    pre_cell = _cell(rep=21)
    pre_directory = context.out_dir / "runs" / pre_cell.label
    pre_directory.mkdir(parents=True)
    stream_one = pre_directory / "stream1.jsonl"
    stream_one.write_text("{}\n", encoding="utf-8")
    existing = prepare_four_stream_attempt(context, pre_cell, warmup=False)
    _expect(
        failures,
        condition=not stream_one.exists(),
        message="prepare_four_stream unlink",
    )
    existing.mapping.close()
    existing.handle.close()
    ready_mapping, ready_handle = barrier_create(root / "ready.bin", FOUR_STREAMS)
    try:
        ready_mapping[0:8] = b"\x00" * 8
        ready_processes = [mock.MagicMock()]
        ready_processes[0].poll.return_value = 0
        ready_attempt = cast(
            "Any",
            types.SimpleNamespace(mapping=ready_mapping, processes=ready_processes),
        )
        _expect(
            failures,
            condition=await_ready(ready_attempt, 1.0) != "",
            message="await_ready exited stream",
        )
        abort_mapping, abort_handle = barrier_create(root / "abort.bin", FOUR_STREAMS)
        try:
            struct.pack_into("<Q", abort_mapping, BARRIER_OFF_ABORT, 1)
            abort_attempt = cast(
                "Any",
                types.SimpleNamespace(mapping=abort_mapping, processes=[]),
            )
            _expect(
                failures,
                condition=release_barrier(context, abort_attempt)[0] != "",
                message="release abort",
            )
        finally:
            abort_mapping.close()
            abort_handle.close()
    finally:
        ready_mapping.close()
        ready_handle.close()
    release_mapping, release_handle = barrier_create(root / "release.bin", FOUR_STREAMS)
    try:
        release_attempt = cast(
            "Any",
            types.SimpleNamespace(
                mapping=release_mapping,
                barrier_path=root / "release.bin",
                processes=[],
            ),
        )
        with mock.patch.object(module, "barrier_command", side_effect=OSError("no")):
            _expect(
                failures,
                condition=release_barrier(context, release_attempt)[0] != "",
                message="release OSError",
            )
        with mock.patch.object(module, "barrier_command", return_value=None):
            _expect(
                failures,
                condition=release_barrier(context, release_attempt)[0] != "",
                message="release None",
            )
    finally:
        release_mapping.close()
        release_handle.close()
    finish_process = FakeProcess()
    finish_attempt = cast("Any", types.SimpleNamespace(processes=[finish_process]))
    with mock.patch.object(module.time, "monotonic", side_effect=[0.0, 1000.0]):
        _expect(
            failures,
            condition="deadline" in await_finish(finish_attempt, 0),
            message="await_finish deadline",
        )
    finish_process.returncode = 3
    _expect(
        failures,
        condition="3"
        in stream_exit_failure(
            cast("Any", types.SimpleNamespace(processes=[finish_process]))
        ),
        message="stream_exit_failure",
    )
    component_cell = _cell()
    component_row = _selftest_row(
        component_cell, SelfTestRowSpec(stream_index=0, streams=FOUR_STREAMS)
    )
    for name, changed, needle in (
        ("warmup", dict(component_row, warmup=True), "warmup="),
        ("status", dict(component_row, status="fail"), "status="),
        ("error", dict(component_row, error="boom"), "error="),
        ("timing", dict(component_row, started_ns="x"), "non-integer"),
        ("timestamps", dict(component_row, started_ns=0), "started/finished"),
        ("barrier", dict(component_row, barrier_wait_ns=-1), "negative barrier"),
    ):
        problems = component_problems(changed, component_cell, 0, warmup=False)
        _expect(
            failures,
            condition=any(needle in problem for problem in problems),
            message=f"component_problems {name}",
        )
    plan_row = {"status": "planned"}
    plan_index = {cell_plan_key(_cell(), FOUR_STREAMS): plan_row}
    with (
        mock.patch.object(
            module,
            "run_four_stream_attempt",
            side_effect=[(True, {"a": 1}, []), (True, {"b": 2}, [])],
        ),
        mock.patch.object(module, "append_jsonl"),
    ):
        failed = run_cell(
            context, _selection(streams=FOUR_STREAMS, warmup=1), _cell(), plan_index, []
        )
    _expect(
        failures,
        condition=failed == 0 and plan_row["status"] == "pass",
        message="run_cell four pass",
    )
    plan_row["status"] = "planned"
    with (
        mock.patch.object(
            module, "run_four_stream_attempt", return_value=(False, {"a": 1}, [])
        ),
        mock.patch.object(module, "append_jsonl"),
    ):
        failed = run_cell(
            context, _selection(streams=FOUR_STREAMS, warmup=0), _cell(), plan_index, []
        )
    _expect(
        failures,
        condition=failed == 1 and plan_row["status"] == "fail",
        message="run_cell four fail",
    )
    args = build_parser().parse_args(["--sizes", "4G,8G", "--large"])
    _expect(
        failures,
        condition=selection_from(args).sizes == ["4G", "8G"],
        message="selection existing large",
    )
    pidless = _selection(
        redis_socket=str(root / "redis-x.sock"), nats_port=5, prezero=True
    )
    redis_extra = adapter_extra_args(pidless, "redis", None)
    nats_extra = adapter_extra_args(pidless, "nats", None)
    _expect(
        failures,
        condition="--server-pid=0" not in redis_extra and "--prezero" in redis_extra,
        message="redis pidless",
    )
    _expect(
        failures,
        condition="--server-pid=0" not in nats_extra and "--prezero" in nats_extra,
        message="nats pidless",
    )
    return failures


def _report_runner_selftest(errors: list[str]) -> int:
    """Print runner self-test failures or the success line."""
    if errors:
        for failure in errors:
            print(f"runner selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print("runner selftest: ok (row status, error, warmup, and aggregate contract)")  # noqa: T201 - CLI output
    return 0


def runner_selftest() -> int:
    """Run the offline runner checks and return their exit status."""
    with tempfile.TemporaryDirectory(prefix="bench-selftest-") as tmp:
        root = Path(tmp)
        failures = [
            *_selftest_primitives(),
            *_selftest_environment(root),
            *_selftest_environment_probes(root),
            *_selftest_git_state(),
            *_selftest_environment_record(root),
            *_selftest_builds(root),
            *_selftest_row_contract(root),
            *_selftest_single_stream(root),
            *_selftest_four_stream_runs(root),
            *_selftest_plans(root),
            *_selftest_matrix(root),
            *_selftest_artifacts_and_summary(root),
            *_selftest_main(root),
            *_selftest_edge_cases(root),
            *_selftest_failure_paths(),
        ]
    return _report_runner_selftest(failures)


def main(argv: list[str] | None = None) -> int:
    """Run the requested large-object comparison matrix and write artifacts."""
    signal.signal(signal.SIGTERM, _interrupt)
    signal.signal(signal.SIGINT, _interrupt)
    args = build_parser().parse_args(argv)
    if args.selftest:
        return runner_selftest()
    args.runner_lock = acquire_runner_lock()  # held until process exit
    selection = selection_from(args)
    out_dir = output_dir(args)
    harness = resolve_harness(selection, out_dir, args.harness)
    jsonl = out_dir / "results.jsonl"
    context = RunContext(
        harness=harness,
        out_dir=out_dir,
        jsonl=jsonl,
        commands=out_dir / "commands.txt",
        deadline_ms=selection.deadline_ms,
        barrier_timeout_s=selection.barrier_timeout_s,
    )
    plan_path = out_dir / "plan.jsonl"

    iceoryx_binary: Path | None = None
    iceoryx_build: JsonObject = {"status": "not requested"}
    if "iceoryx2" in selection.adapters:
        iceoryx_binary, iceoryx_build = build_iceoryx2(
            out_dir, no_build=selection.no_build
        )
    env = environment(
        selection.redis_socket,
        selection.nats_host,
        selection.nats_port,
        harness,
        iceoryx_build,
    )
    write_environment(out_dir, env)
    write_manifest(out_dir, selection, harness, iceoryx_build)

    skip_reasons = record_skips(selection, iceoryx_binary, iceoryx_build, jsonl)
    available = [
        adapter for adapter in selection.adapters if adapter not in skip_reasons
    ]
    plan = build_plan(
        PlanRequest(
            adapters=selection.adapters,
            sizes=selection.sizes,
            chunks=selection.chunks,
            kinds=selection.kinds,
            tracks=selection.tracks,
            reps=selection.reps,
            streams=selection.streams,
            prezero=selection.prezero,
            skip_reasons=skip_reasons,
        )
    )
    write_plan(plan_path, plan)
    plan_index = {plan_key(row): row for row in plan}
    failures = run_matrix(selection, context, available, plan_index, iceoryx_binary)

    # Capture broker memory and limits after the matrix as well as before it.
    # A single pre-run sample cannot show the peak reached by a run.
    env["broker_after"] = {
        "redis": redis_environment(selection.redis_socket),
        "nats": nats_environment(selection.nats_host, selection.nats_port),
    }
    write_environment(out_dir, env)
    write_plan(plan_path, plan)
    summary_exit = run_summarizer(context, plan_path)
    cleanup_ok = True
    if selection.cleanup_sidecars:
        cleanup_ok = run_sidecar_cleanup(context)
    print(f"artifacts: {out_dir}")  # noqa: T201 - CLI output
    print(f"harness rows: {jsonl}")  # noqa: T201 - CLI output
    print(f"plan: {plan_path}")  # noqa: T201 - CLI output
    print(f"summary: {out_dir / 'summary.md'}")  # noqa: T201 - CLI output
    skipped = sum(1 for reason in skip_reasons.values() if reason)
    if failures or skipped or summary_exit != 0 or not cleanup_ok:
        print(  # noqa: T201 - CLI output
            f"failures={failures} skipped={skipped} "
            f"summary_exit={summary_exit} cleanup_ok={cleanup_ok}",
            file=sys.stderr,
        )
        return 1
    return 0


def cli(argv: list[str] | None = None) -> None:
    """Run the command-line entry point and translate an interrupt status."""
    try:
        raise SystemExit(main(argv))
    except KeyboardInterrupt as error:
        print(f"large_compare runner interrupted: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        # The interrupt is already reported; do not chain a second traceback.
        raise SystemExit(130) from None


if __name__ == "__main__":
    cli()
