#!/usr/bin/env bash
#
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# The contents of this file are subject to the Common Public Attribution
# License Version 1.0 (the "License"); you may not use this file except in
# compliance with the License. You may obtain a copy of the License at
# https://opensource.org/license/cpal-1-0.
# The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
# Abdollahpour. See LICENSE and NOTICE.
#
# Standalone latency-path smoke.  It needs no broker and no daemon: it runs a
# tiny real ping-pong, forces both worker-result and JSON write failures, and
# checks that invalid repetition counts are rejected instead of narrowed.

set -euo pipefail

if [[ -z "${TEST_SRCDIR:-}" || -z "${TEST_WORKSPACE:-}" ]]; then
  echo "latency_smoke: TEST_SRCDIR and TEST_WORKSPACE must be set" >&2
  exit 2
fi
runfiles="$TEST_SRCDIR/$TEST_WORKSPACE"
shm_bench="$runfiles/bench/shm_bench"
kernel_bench="$runfiles/bench/kernel_bench"
tmp="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$tmp"

fail() {
  echo "latency_smoke: $*" >&2
  exit 1
}

[[ -x "$shm_bench" ]] || fail "missing shm_bench in runfiles"
[[ -x "$kernel_bench" ]] || fail "missing kernel_bench in runfiles"

latency() { # <work-dir> <json-path>
  "$shm_bench" --mode latency --producers 1 --consumers 1 \
    --payload 64 --batch 2 --batches 2 --warmup-batches 1 \
    --reps 1 --warmup 0 --pin 0 --work-dir "$1" --json "$2" \
    --label "smoke/latency"
}

# The happy path writes the worker record and the JSON artifact.
latency "$tmp/ok-work" "$tmp/ok.json" || fail "valid latency run failed"
[[ -s "$tmp/ok.json" ]] || fail "valid latency run left no JSON artifact"

# Both workers must report the effective core they were placed on: ping uses
# core-base and pong uses core-base + 1, each exactly once.
"$shm_bench" --mode latency --producers 1 --consumers 1 \
  --payload 64 --batch 2 --batches 2 --warmup-batches 1 \
  --reps 1 --warmup 0 --pin 0 --core-base 5 \
  --work-dir "$tmp/placement-work" --json "$tmp/placement.json" \
  --label "smoke/placement" >/dev/null 2>"$tmp/placement.log" ||
  fail "placement latency run failed"
grep -q 'worker ping: .* core=5$' "$tmp/placement.log" ||
  fail "ping worker did not report core 5"
grep -q 'worker pong: .* core=6$' "$tmp/placement.log" ||
  fail "pong worker did not report core 6"

# A worker result path that cannot be written must fail the whole run.
mkdir -p "$tmp/write-work/rep0.ping.txt"
: >"$tmp/write-work/rep0.ping.txt/keep"
if latency "$tmp/write-work" "$tmp/write-fail.json"; then
  fail "latency run succeeded without a writable result file"
fi

# A requested JSON artifact that cannot be opened must fail the whole run.
mkdir -p "$tmp/json-target"
if latency "$tmp/json-work" "$tmp/json-target"; then
  fail "latency run succeeded without a writable JSON artifact"
fi

# Repetition counts must be positive, in range, and never narrowed.
if "$shm_bench" --reps 0 --pin 0 >/dev/null 2>&1; then
  fail "shm_bench accepted --reps 0"
fi
if "$shm_bench" --reps 4294967296 --pin 0 >/dev/null 2>&1; then
  fail "shm_bench narrowed --reps"
fi
if "$shm_bench" --reps -1 --pin 0 >/dev/null 2>&1; then
  fail "shm_bench accepted a negative --reps"
fi
# Derived work products must be rejected before allocation or worker launch.
if "$shm_bench" --mode throughput --producers 4294967295 \
  --messages-per-producer 18446744073709551615 --pin 0 >/dev/null 2>&1; then
  fail "shm_bench accepted an overflowing producer product"
fi
if "$shm_bench" --mode latency --batch 18446744073709551615 --batches 2 \
  --reps 1 --warmup 0 --pin 0 >/dev/null 2>&1; then
  fail "shm_bench accepted an overflowing latency product"
fi
if "$shm_bench" --mode latency --batch 1 --batches 2 \
  --warmup-batches 18446744073709551615 --reps 1 --warmup 0 --pin 0 \
  >/dev/null 2>&1; then
  fail "shm_bench accepted an overflowing warmup + measured total"
fi
if "$kernel_bench" --reps 0 --pin 0 >/dev/null 2>&1; then
  fail "kernel_bench accepted --reps 0"
fi
if "$kernel_bench" --messages-per-producer 0 --pin 0 >/dev/null 2>&1; then
  fail "kernel_bench accepted zero work"
fi
if "$kernel_bench" --producers 4294967295 \
  --messages-per-producer 18446744073709551615 --pin 0 >/dev/null 2>&1; then
  fail "kernel_bench accepted an overflowing producer product"
fi
if "$kernel_bench" --producers 4294967295 --messages-per-producer 4294967296 \
  --pin 0 >/dev/null 2>&1; then
  fail "kernel_bench accepted an overflowing value-check sum"
fi
if "$kernel_bench" --reps 4294967296 --pin 0 >/dev/null 2>&1; then
  fail "kernel_bench narrowed --reps"
fi
if "$kernel_bench" --reps 18446744073709551616 --pin 0 >/dev/null 2>&1; then
  fail "kernel_bench accepted an overflowing --reps"
fi

echo "latency_smoke: ok"
