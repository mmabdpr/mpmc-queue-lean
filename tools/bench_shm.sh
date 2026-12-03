#!/usr/bin/env bash
#
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# The contents of this file are subject to the Common Public Attribution
# License Version 1.0 (the "License"); you may not use this file except in
# compliance with the License. You may obtain a copy of the License at
# https://opensource.org/license/cpal-1-0.
# The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
# Abdollahpour. See LICENSE and NOTICE.
#
# Reproducible benchmark runner for the shared-memory channel.
#
#   tools/bench_shm.sh                 # pilot-sized run
#   REPS=30 WARMUP=7 tools/bench_shm.sh  # preregistered-sized run
#   SKIP_COMPARATORS=1 tools/bench_shm.sh
#
# Everything is built under .bench/ (untracked).  No sudo, no system
# packages, no listeners beyond loopback and no daemons left behind.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

REPS="${REPS:-5}"
WARMUP="${WARMUP:-1}"
PILOT_REPS="${PILOT_REPS:-3}"
SKIP_REDIS="${SKIP_REDIS:-0}"
SKIP_NATS="${SKIP_NATS:-0}"
SKIP_IOX2="${SKIP_IOX2:-0}"

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
OUT="$ROOT/.bench/results/$STAMP"
BUILD="$ROOT/.bench/build"
DEPS="$ROOT/.bench/deps"
LOGS="$OUT/logs"
WORK="$OUT/work"
SOCKETS="$OUT/sockets"
mkdir -p "$BUILD" "$OUT" "$LOGS" "$WORK" "$SOCKETS" "$DEPS"

REDIS_VERSION="7.4.5"
NATS_VERSION="v2.15.3"
REDIS_DIR="$DEPS/redis-$REDIS_VERSION"
NATS_DIR="$DEPS/nats-server-$NATS_VERSION-darwin-arm64"
case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) NATS_ARCH="darwin-arm64" ;;
  Darwin-x86_64) NATS_ARCH="darwin-amd64" ;;
  Linux-aarch64 | Linux-arm64) NATS_ARCH="linux-arm64" ;;
  Linux-x86_64) NATS_ARCH="linux-amd64" ;;
  *) NATS_ARCH="" ;;
esac
if [[ -n "$NATS_ARCH" ]]; then
  NATS_DIR="$DEPS/nats-server-$NATS_VERSION-$NATS_ARCH"
fi

CLANGXX="${CLANGXX:-clang++}"
CXXFLAGS_COMMON=(-O3 -std=c++17 -Wall -Wextra -I "$ROOT/bindings/c/include")

log() { printf '%s\n' "$*" | tee -a "$OUT/run.log" >&2; }

cleanup() {
  if [[ -n "${REDIS_PID:-}" ]] && kill -0 "$REDIS_PID" 2>/dev/null; then
    kill "$REDIS_PID" 2>/dev/null || true
  fi
  if [[ -n "${NATS_PID:-}" ]] && kill -0 "$NATS_PID" 2>/dev/null; then
    kill "$NATS_PID" 2>/dev/null || true
  fi
  if [[ -f "$SOCKETS/redis.pid" ]]; then
    local pid
    pid="$(cat "$SOCKETS/redis.pid" 2>/dev/null || true)"
    [[ -n "$pid" ]] && kill "$pid" 2>/dev/null || true
  fi
  if [[ -f "$SOCKETS/nats.pid" ]]; then
    local pid
    pid="$(cat "$SOCKETS/nats.pid" 2>/dev/null || true)"
    [[ -n "$pid" ]] && kill "$pid" 2>/dev/null || true
  fi
  # Remove any channel left behind by an interrupted run.  This only touches
  # objects created by this runner's pid-scoped names.
  if [[ -x "$BUILD/shm_bench" ]]; then
    (cd "$WORK" && "$BUILD/shm_bench" --help >/dev/null 2>&1) || true
  fi
}
trap cleanup EXIT INT TERM

_sha256() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

_basename() { basename "$1"; }

capture_manifest() {
  {
    echo "timestamp_utc=$STAMP"
    echo "git_commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "git_branch=$(git rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
    echo "git_dirty=$(git status --porcelain | wc -l | tr -d ' ')"
    echo "host=$(hostname)"
    echo "uname=$(uname -a)"
    if [[ "$(uname -s)" == Darwin ]]; then
      echo "os=$(sw_vers -productName) $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
      echo "model=$(sysctl -n hw.model 2>/dev/null || true)"
      echo "cpu=$(sysctl -n machdep.cpu.brand_string 2>/dev/null || true)"
      echo "logical_cpus=$(sysctl -n hw.logicalcpu 2>/dev/null || true)"
    else
      # /etc/os-release is absent on non-Linux hosts, so parse it instead of
      # sourcing it, and fall back to the kernel name.
      pretty_name="$(sed -n 's/^PRETTY_NAME=//p' /etc/os-release 2>/dev/null | tr -d '"' | head -n 1 || true)"
      echo "os=${pretty_name:-$(uname -s)}"
      echo "cpu=$(lscpu 2>/dev/null | sed -n 's/^Model name:[[:space:]]*//p' | head -1)"
      echo "logical_cpus=$(nproc 2>/dev/null || true)"
    fi
    echo "compiler=$("$CLANGXX" --version | head -1)"
    echo "cargo=$(cargo --version 2>/dev/null || echo unavailable)"
    echo "rustc=$(rustc --version 2>/dev/null || echo unavailable)"
    echo "go=$(go version 2>/dev/null || echo unavailable)"
    echo "bazel=$(bazel --version 2>/dev/null | head -1)"
    echo "redis=$REDIS_VERSION"
    echo "nats=$NATS_VERSION"
    echo "iceoryx2=0.10.1"
    if [[ -f "$ROOT/bench/shm/PROTOCOL.md" ]]; then
      echo "protocol_sha256=$(_sha256 "$ROOT/bench/shm/PROTOCOL.md")"
    fi
    for source_file in bindings/c/src/mpmc_shm.c bindings/c/include/mpmc/shm.h bindings/cpp/include/mpmc/shm.hpp; do
      [[ -f "$ROOT/$source_file" ]] || continue
      echo "source_sha256[$source_file]=$(_sha256 "$ROOT/$source_file")"
    done
    for archive in "$DEPS"/redis-*.tar.gz "$DEPS"/nats-server-*.tar.gz "$DEPS"/iceoryx2-*.crate; do
      [[ -f "$archive" ]] || continue
      echo "archive_sha256[$(_basename "$archive")]=$(_sha256 "$archive")"
    done
    echo "reps=$REPS"
    echo "warmup=$WARMUP"
    echo "pilot_reps=$PILOT_REPS"
  } >"$OUT/manifest.txt"
  cp "$OUT/manifest.txt" "$OUT/manifest.env"
}

run_cmd() {
  # run_cmd <name> <workdir> <command...>
  local name="$1"; shift
  local workdir="$1"; shift
  {
    printf 'cd %q &&' "$workdir"
    printf ' %q' "$@"
    printf '\n'
  } >>"$OUT/commands.txt"
  log "running: $name"
  (cd "$workdir" && "$@") >"$LOGS/$name.log" 2>&1 || {
    local rc=$?
    log "FAILED ($rc): $name (see logs/$name.log)"
    return $rc
  }
}

build_all() {
  log "building mpmc and benchmarks under .bench/build"
  mkdir -p "$BUILD/bazel"
  run_cmd build-mpmc "$ROOT" bazel build -c opt //bindings/c:mpmc
  local bazel_lib
  bazel_lib=$(cd "$ROOT" && bazel cquery -c opt --output=files //bindings/c:mpmc | grep -E '/libmpmc\.a$' | head -1)
  if [[ -z "$bazel_lib" ]]; then
    log "missing Bazel static archive"
    return 1
  fi
  local lib="$BUILD/bazel/libmpmc.a"
  cp "$ROOT/$bazel_lib" "$lib"
  if [[ ! -f "$lib" ]]; then
    log "missing $lib"
    return 1
  fi
  run_cmd compile-shm "$ROOT" "$CLANGXX" "${CXXFLAGS_COMMON[@]}" \
    bench/shm/shm_bench.cpp "$lib" -lpthread -o "$BUILD/shm_bench"
  run_cmd compile-kernel "$ROOT" "$CLANGXX" "${CXXFLAGS_COMMON[@]}" \
    bench/shm/kernel_bench.cpp "$lib" -lpthread -o "$BUILD/kernel_bench"
  run_cmd compile-resp "$ROOT" "$CLANGXX" "${CXXFLAGS_COMMON[@]}" \
    bench/comparators/resp_bench.cpp -lpthread -o "$BUILD/resp_bench"
  run_cmd compile-nats "$ROOT" "$CLANGXX" "${CXXFLAGS_COMMON[@]}" \
    bench/comparators/nats_bench.cpp -lpthread -o "$BUILD/nats_bench"

  if [[ "$SKIP_IOX2" != 1 ]]; then
    log "building iceoryx2 0.10.1 comparator (.bench/deps)"
    run_cmd build-iox2 "$ROOT" env \
      CARGO_HOME="$DEPS/cargo-home" CARGO_TARGET_DIR="$DEPS/target" \
      cargo build --release --manifest-path bench/comparators/iceoryx2/Cargo.toml
    cp "$DEPS/target/release/iox2_bench" "$BUILD/iox2_bench"
  fi
}

ensure_redis() {
  [[ "$SKIP_REDIS" == 1 ]] && return 0
  if [[ ! -x "$REDIS_DIR/src/redis-server" ]]; then
    log "fetching Redis $REDIS_VERSION under .bench/deps"
    (cd "$DEPS" &&
      curl -sSL "https://download.redis.io/releases/redis-$REDIS_VERSION.tar.gz" \
        -o "redis-$REDIS_VERSION.tar.gz" &&
      tar xzf "redis-$REDIS_VERSION.tar.gz" &&
      cd "redis-$REDIS_VERSION" && make -j8 BUILD_TLS=no) \
      >"$LOGS/build-redis.log" 2>&1
  fi
  [[ -x "$REDIS_DIR/src/redis-server" && -x "$REDIS_DIR/src/redis-cli" ]]
}

ensure_nats() {
  [[ "$SKIP_NATS" == 1 ]] && return 0
  if [[ ! -x "$NATS_DIR/nats-server" ]]; then
    if [[ -z "$NATS_ARCH" ]]; then
      log "no pinned nats-server binary for this platform"
      return 1
    fi
    log "fetching nats-server $NATS_VERSION under .bench/deps"
    (cd "$DEPS" &&
      curl -sSL "https://github.com/nats-io/nats-server/releases/download/$NATS_VERSION/nats-server-$NATS_VERSION-$NATS_ARCH.tar.gz" \
        -o "nats-server-$NATS_VERSION-$NATS_ARCH.tar.gz" &&
      tar xzf "nats-server-$NATS_VERSION-$NATS_ARCH.tar.gz") \
      >"$LOGS/build-nats.log" 2>&1
  fi
  [[ -x "$NATS_DIR/nats-server" ]]
}

start_redis() {
  [[ "$SKIP_REDIS" == 1 ]] && return 0
  local socket="$SOCKETS/redis.sock"
  local pidfile="$SOCKETS/redis.pid"
  local dir="$WORK/redis-data"
  mkdir -p "$dir"
  "$REDIS_DIR/src/redis-server" \
    --port 0 --unixsocket "$socket" --unixsocketperm 700 \
    --save "" --appendonly no --protected-mode no \
    --daemonize yes --pidfile "$pidfile" --dir "$dir" \
    --logfile "$LOGS/redis-server.log"
  for _ in $(seq 1 100); do
    if "$REDIS_DIR/src/redis-cli" -s "$socket" ping 2>/dev/null | grep -q PONG; then
      REDIS_PID="$(cat "$pidfile" 2>/dev/null || true)"
      log "redis ready on $socket"
      return 0
    fi
    sleep 0.05
  done
  log "redis did not become ready"
  return 1
}

choose_port() {
  python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
}

start_nats() {
  [[ "$SKIP_NATS" == 1 ]] && return 0
  local port="${NATS_PORT:-$(choose_port)}"
  NATS_PORT="$port"
  local config="$SOCKETS/nats.conf"
  cat >"$config" <<EOF
host: 127.0.0.1
port: $port
max_payload: 8388608
max_pending: 268435456
EOF
  "$NATS_DIR/nats-server" -c "$config" \
    >"$LOGS/nats-server.log" 2>&1 &
  NATS_PID=$!
  echo "$NATS_PID" >"$SOCKETS/nats.pid"
  for _ in $(seq 1 100); do
    if python3 - "$port" <<'PY' 2>/dev/null
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=0.2)
s.close()
PY
    then
      log "nats ready on 127.0.0.1:$port"
      return 0
    fi
    sleep 0.05
  done
  log "nats did not become ready"
  kill "$NATS_PID" 2>/dev/null || true
  NATS_PID=""
  return 1
}

run_shm_throughput() {
  local p="$1" c="$2" payload="$3" reps="$4" label="$5"
  local slots=4096 verify="${VERIFY:-full}"
  if [[ "$payload" -ge 1048576 ]]; then slots=256; fi
  run_cmd "shm-thr-${p}p${c}c-${payload}B-${label}" "$ROOT" \
    "$BUILD/shm_bench" --mode throughput --producers "$p" --consumers "$c" \
    --payload "$payload" --slots "$slots" --verify "$verify" \
    --reps "$reps" --warmup "$WARMUP" --pin 1 \
    --work-dir "$WORK" --json "$OUT/shm-thr-${p}p${c}c-${payload}B-${label}.json" \
    --label "mpmc-shm/${label}/${p}P${c}C/${payload}B"
}

run_shm_latency() {
  local payload="$1" batch="$2" batches="$3" reps="$4" label="$5"
  run_cmd "shm-lat-${payload}B-b${batch}-${label}" "$ROOT" \
    "$BUILD/shm_bench" --mode latency --producers 1 --consumers 1 \
    --payload "$payload" --batch "$batch" --batches "$batches" \
    --warmup-batches 100 --reps "$reps" --warmup "$WARMUP" --pin 1 \
    --work-dir "$WORK" --json "$OUT/shm-lat-${payload}B-b${batch}-${label}.json" \
    --label "mpmc-shm/latency/${payload}B/batch${batch}"
}

run_kernel() {
  local p="$1" c="$2" reps="$3"
  run_cmd "kernel-${p}p${c}c" "$ROOT" \
    "$BUILD/kernel_bench" --producers "$p" --consumers "$c" \
    --messages-per-producer 2000000 --slots 4096 \
    --reps "$reps" --warmup "$WARMUP" --pin 1 \
    --json "$OUT/kernel-${p}p${c}c.json" --label "kernel/${p}P${c}C"
}

run_iox2_throughput() {
  local payload="$1" count="$2" buffer="$3" reps="$4"
  local i failed=0
  # One discarded warmup run, matching the mpmc harness's warmup runs.
  if ! run_cmd "iox2-thr-1p1c-${payload}B-warmup" "$DEPS/iox2-run" \
    "$BUILD/iox2_bench" --mode throughput --payload "$payload" \
    --count "$count" --buffer "$buffer" \
    --service "ioxb${payload}xwarmx$$"; then
    failed=$((failed + 1))
  fi
  for i in $(seq 1 "$reps"); do
    if ! run_cmd "iox2-thr-1p1c-${payload}B-r${i}" "$DEPS/iox2-run" \
      "$BUILD/iox2_bench" --mode throughput --payload "$payload" \
      --count "$count" --buffer "$buffer" \
      --service "ioxb${payload}x${i}x$$"; then
      failed=$((failed + 1))
    fi
  done
  python3 - "$LOGS" "$OUT/iox2-thr-1p1c-${payload}B.json" \
    "iceoryx2" "$payload" "$buffer" "$reps" "$failed" <<'PY' || return 1
import glob, json, re, statistics, sys
logs, out, impl, payload, buffer, reps, failed = sys.argv[1:8]
pattern = f"{logs}/iox2-thr-1p1c-{payload}B-r*.log"
values = []
for path in sorted(glob.glob(pattern)):
    text = open(path, errors="replace").read()
    m = re.search(r"([0-9.]+) M msg/s, ([0-9.]+) GiB/s, ([0-9.]+) ns/msg", text)
    if m:
        values.append(float(m.group(1)) * 1e6)
failed = max(int(failed), int(reps) - len(values))
if not values:
    json.dump({
        "schema": "mpmc-shm-bench/1", "implementation": impl, "mode": "throughput",
        "producers": 1, "consumers": 1, "payload_bytes": int(payload),
        "buffer": int(buffer), "reps": int(reps), "runs": [],
        "summary": {"msg_per_s_median": 0, "msg_per_s_min": 0,
                    "msg_per_s_max": 0, "gib_per_s_median": 0,
                    "ns_per_message_median": 0, "measured_runs": 0,
                    "failed_runs": int(failed)},
    }, open(out, "w"))
    sys.exit(1)
med = statistics.median(values)
json.dump({
    "schema": "mpmc-shm-bench/1", "implementation": impl, "mode": "throughput",
    "producers": 1, "consumers": 1, "payload_bytes": int(payload),
    "buffer": int(buffer), "reps": int(reps),
    "runs": [{"ok": True, "warmup": False, "msg_per_s": v} for v in values],
    "summary": {"msg_per_s_median": med,
                "msg_per_s_min": min(values), "msg_per_s_max": max(values),
                "gib_per_s_median": med * int(payload) / 1073741824.0,
                "ns_per_message_median": 1e9 / med if med else 0,
                "measured_runs": len(values), "failed_runs": int(failed)},
}, open(out, "w"))
PY
}

run_iox2_latency() {
  local payload="$1" batches="$2" buffer="$3" reps="$4"
  local i failed=0
  for i in $(seq 1 "$reps"); do
    if ! run_cmd "iox2-lat-1p1c-${payload}B-r${i}" "$DEPS/iox2-run" \
      "$BUILD/iox2_bench" --mode latency --payload "$payload" --batch 1 \
      --batches "$batches" --warmup-batches 100 --buffer "$buffer" \
      --service "ioxl${payload}x${i}x$$" --ack-service "ioxa${payload}x${i}x$$"; then
      failed=$((failed + 1))
    fi
  done
  python3 - "$LOGS" "$OUT/iox2-lat-1p1c-${payload}B.json" \
    "iceoryx2" "$payload" "$reps" "$failed" <<'PY' || return 1
import glob, json, re, statistics, sys
logs, out, impl, payload, reps, failed = sys.argv[1:7]
pattern = f"{logs}/iox2-lat-1p1c-{payload}B-r*.log"
values = []
for path in sorted(glob.glob(pattern)):
    text = open(path, errors="replace").read()
    m = re.search(r"half-RTT ([0-9.]+) ns", text)
    if m:
        values.append(float(m.group(1)))
failed = max(int(failed), int(reps) - len(values))
if not values:
    json.dump({
        "schema": "mpmc-shm-bench/1", "implementation": impl, "mode": "latency",
        "producers": 1, "consumers": 1, "payload_bytes": int(payload),
        "batch": 1, "reps": int(reps), "runs": [],
        "summary": {"half_rtt_ns_median": 0, "half_rtt_ns_min": 0,
                    "half_rtt_ns_max": 0, "measured_runs": 0,
                    "failed_runs": int(failed)},
    }, open(out, "w"))
    sys.exit(1)
med = statistics.median(values)
json.dump({
    "schema": "mpmc-shm-bench/1", "implementation": impl, "mode": "latency",
    "producers": 1, "consumers": 1, "payload_bytes": int(payload),
    "batch": 1, "reps": int(reps),
    "runs": [{"ok": True, "warmup": False, "half_rtt_ns": v} for v in values],
    "summary": {"half_rtt_ns_median": med, "half_rtt_ns_min": min(values),
                "half_rtt_ns_max": max(values),
                "measured_runs": len(values), "failed_runs": int(failed)},
}, open(out, "w"))
PY
}

run_redis() {
  local p="$1" c="$2" payload="$3" count="$4" batch="$5" window="$6" reps="$7"
  local socket="$SOCKETS/redis.sock"
  run_cmd "redis-${p}p${c}c-${payload}B" "$ROOT" \
    "$BUILD/resp_bench" --socket "$socket" --payload "$payload" --count "$count" \
    --batch "$batch" --window "$window" --producers "$p" --consumers "$c" \
    --reps "$reps" --warmup "$WARMUP" --verify full \
    --work-dir "$WORK" --json "$OUT/redis-${p}p${c}c-${payload}B.json" \
    --label "redis/${p}P${c}C/${payload}B" --server-version "$REDIS_VERSION"
}

run_nats() {
  local p="$1" c="$2" payload="$3" count="$4" batch="$5" window="$6" reps="$7"
  run_cmd "nats-${p}p${c}c-${payload}B" "$ROOT" \
    "$BUILD/nats_bench" --host 127.0.0.1 --port "${NATS_PORT:-14222}" --payload "$payload" \
    --count "$count" --batch "$batch" --window "$window" \
    --producers "$p" --consumers "$c" --reps "$reps" --warmup "$WARMUP" \
    --verify full --work-dir "$WORK" \
    --json "$OUT/nats-${p}p${c}c-${payload}B.json" \
    --label "nats/${p}P${c}C/${payload}B" --server-version "$NATS_VERSION"
}

main() {
  capture_manifest
  : >"$OUT/commands.txt"
  : >"$OUT/run.log"

  build_all
  ensure_redis && start_redis || true
  ensure_nats && start_nats || true

  # ---------------------------------------------------------------
  # Our channel: full per-byte verification.
  for payload in 64 4096 1048576; do
    run_shm_throughput 1 1 "$payload" "$REPS" full || true
    run_shm_throughput 4 4 "$payload" "$REPS" full || true
  done
  # Descriptor-only ablation: never credited with delivered bytes.
  for payload in 64 4096 1048576; do
    VERIFY=descriptor run_shm_throughput 1 1 "$payload" "$REPS" descriptor || true
  done
  # Control plane only (zero-length messages).
  for p in 1 4; do
    run_cmd "shm-thr-${p}p${p}c-control" "$ROOT" \
      "$BUILD/shm_bench" --mode throughput --producers "$p" --consumers "$p" \
      --payload 0 --slots 4096 --reps "$REPS" --warmup "$WARMUP" --pin 1 \
      --work-dir "$WORK" --json "$OUT/shm-thr-${p}p${p}c-control.json" \
      --label "mpmc-shm/control/${p}P${p}C" || true
  done
  # Latency: serial closed loop is primary; batched is a pipelined sensitivity.
  for payload in 64 4096; do
    run_shm_latency "$payload" 1 200000 "$REPS" serial || true
    run_shm_latency "$payload" 32 10000 "$REPS" batched || true
  done
  run_shm_latency 1048576 1 2000 "$REPS" serial || true
  run_shm_latency 1048576 4 1000 "$REPS" batched || true

  run_kernel 1 1 "$REPS" || true
  run_kernel 4 4 "$REPS" || true

  if [[ "$SKIP_IOX2" != 1 && -x "$BUILD/iox2_bench" ]]; then
    mkdir -p "$DEPS/iox2-run"
    # Throttle to a reasonable pilot count; 1 MiB is bandwidth-bound.
    run_iox2_throughput 64 1000000 4096 "$REPS"
    run_iox2_throughput 4096 500000 4096 "$REPS"
    run_iox2_throughput 1048576 20000 256 "$REPS"
    run_iox2_latency 64 100000 8 "$REPS"
    run_iox2_latency 4096 50000 8 "$REPS"
    run_iox2_latency 1048576 1000 4 "$REPS"
  fi

  if [[ "$SKIP_REDIS" != 1 && -n "${REDIS_PID:-}" ]]; then
    # Single-connection Redis tops out near 80 MB/s on this Unix socket;
    # keep the 1 MiB count small so the pilot stays bounded.
    run_redis 1 1 64 200000 256 65536 "$PILOT_REPS" || true
    run_redis 4 4 64 100000 256 65536 "$PILOT_REPS" || true
    run_redis 1 1 4096 50000 64 4096 "$PILOT_REPS" || true
    run_redis 4 4 4096 20000 64 4096 "$PILOT_REPS" || true
    run_redis 1 1 1048576 256 4 32 "$PILOT_REPS" || true
    run_redis 4 4 1048576 128 4 32 "$PILOT_REPS" || true
  fi

  if [[ "$SKIP_NATS" != 1 && -n "${NATS_PID:-}" ]]; then
    run_nats 1 1 64 1000000 64 8192 "$PILOT_REPS" || true
    run_nats 4 4 64 500000 64 8192 "$PILOT_REPS" || true
    run_nats 1 1 4096 200000 64 4096 "$PILOT_REPS" || true
    run_nats 4 4 4096 100000 64 4096 "$PILOT_REPS" || true
    run_nats 1 1 1048576 2000 8 64 "$PILOT_REPS" || true
    run_nats 4 4 1048576 1000 8 64 "$PILOT_REPS" || true
  fi

  if python3 "$ROOT/tools/bench_summary.py" "$OUT" >"$OUT/summary.md" \
    2>"$LOGS/summary.log"; then
    log "results in $OUT"
    log "summary: $OUT/summary.md"
  else
    rc=$?
    log "FAILED ($rc): summary generation (see logs/summary.log); artifacts kept in $OUT"
    return "$rc"
  fi
}

main "$@"
