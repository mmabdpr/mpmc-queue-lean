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
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import TYPE_CHECKING, Any, BinaryIO, TextIO, TypeAlias

if TYPE_CHECKING:
    from collections.abc import Iterator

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


def _cpu_model() -> str:
    """Return the host CPU model string, or N/A when unavailable."""
    if sys.platform == "darwin":
        return command_output(["sysctl", "-n", "machdep.cpu.brand_string"]) or "N/A"
    cpuinfo = Path("/proc/cpuinfo")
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


def _cpu_governor() -> str:
    """Return the scaling governor for cpu0, or N/A when unavailable."""
    governor_path = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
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


def _mem_total() -> str | None:
    """Return /proc/meminfo MemTotal as a kB string, or None when unavailable."""
    meminfo = Path("/proc/meminfo")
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


def _dev_shm_bytes() -> int | None:
    """Return the available bytes on /dev/shm, or None when it is absent."""
    # Read-only capacity probe of the Linux shared-memory mount; this never
    # creates a temporary file, so S108 is reporting a false positive.
    dev_shm = Path("/dev/shm")  # noqa: S108 - statvfs probe, no temp file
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


def build_harness(out_dir: Path) -> Path:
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
    path = Path("bazel-bin/bench/large_compare/large_compare")
    if not path.exists():
        msg = f"harness not found at {path}"
        raise SystemExit(msg)
    return path.resolve()


def build_iceoryx2(
    out_dir: Path, *, no_build: bool = False
) -> tuple[Path | None, JsonObject]:
    """Build or locate the Rust iceoryx2 adapter and record the build outcome."""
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


def runner_selftest() -> int:
    """Prove the runner rejects error rows and keeps one status contract."""
    cell = CellSpec(
        adapter="mpmc",
        kind="document",
        track="object",
        size="1M",
        chunk="64K",
        rep=0,
        seed=1,
        prezero=False,
    )
    failures: list[str] = []

    def expect(label: str, *, condition: bool) -> None:
        """Record one failed self-test condition."""
        if not condition:
            failures.append(label)

    measured = _selftest_row(cell, SelfTestRowSpec())
    warmup = _selftest_row(cell, SelfTestRowSpec(warmup=True, status="warmup"))
    expect(
        "valid measured/warmup contract rejected",
        condition=not row_contract_problems([measured], [warmup], 0, cell, 1),
    )
    measured_error = dict(measured, error="boom")
    expect(
        "measured error accepted",
        condition=any(
            "measured error" in problem
            for problem in row_contract_problems([measured_error], [], 0, cell, 0)
        ),
    )
    warmup_error = dict(warmup, error="boom")
    expect(
        "warmup error accepted",
        condition=any(
            "warmup error" in problem
            for problem in row_contract_problems([measured], [warmup_error], 0, cell, 1)
        ),
    )
    warmup_pass = dict(warmup, status="pass")
    expect(
        "warmup pass status accepted",
        condition=any(
            "warmup status" in problem
            for problem in row_contract_problems([measured], [warmup_pass], 0, cell, 1)
        ),
    )
    expect(
        "component error accepted",
        condition=any(
            "error=" in problem
            for problem in component_problems(measured_error, cell, 0, warmup=False)
        ),
    )
    expect(
        "warmup component status accepted",
        condition=any(
            "status=" in problem
            for problem in component_problems(warmup_pass, cell, 0, warmup=True)
        ),
    )
    four_measured = [
        _selftest_row(
            cell,
            SelfTestRowSpec(stream_index=index, streams=FOUR_STREAMS, status="pass"),
        )
        for index in range(FOUR_STREAMS)
    ]
    aggregate = aggregate_row(
        cell, "selftest", four_measured, AggregateState(warmup=False, failure="")
    )
    expect(
        "measured aggregate was not pass",
        condition=aggregate.get("status") == "pass",
    )
    failed = aggregate_row(
        cell,
        "selftest",
        four_measured,
        AggregateState(warmup=False, failure="component error"),
    )
    expect("failed aggregate was not fail", condition=failed.get("status") == "fail")
    four_warmups = [
        _selftest_row(
            cell,
            SelfTestRowSpec(
                stream_index=index,
                streams=FOUR_STREAMS,
                warmup=True,
                status="warmup",
            ),
        )
        for index in range(FOUR_STREAMS)
    ]
    warmup_aggregate = aggregate_row(
        cell, "selftest", four_warmups, AggregateState(warmup=True, failure="")
    )
    expect(
        "warmup aggregate was not pass",
        condition=warmup_aggregate.get("status") == "pass",
    )
    if failures:
        for failure in failures:
            print(f"runner selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print("runner selftest: ok (row status, error, warmup, and aggregate contract)")  # noqa: T201 - CLI output
    return 0


def main() -> int:
    """Run the requested large-object comparison matrix and write artifacts."""
    signal.signal(signal.SIGTERM, _interrupt)
    signal.signal(signal.SIGINT, _interrupt)
    args = build_parser().parse_args()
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


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt as error:
        print(f"large_compare runner interrupted: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        # The interrupt is already reported; do not chain a second traceback.
        raise SystemExit(130) from None
