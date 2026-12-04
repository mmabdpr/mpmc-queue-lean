#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Fixture checks for the benchmark summary's evidence gates.  Each case writes
# a small results directory and asserts that the summarizer exits nonzero for
# exactly the evidence problem under test; a final case is the valid control.

set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/mpmc-bench-summary.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT

summary="$root/tools/bench_summary.py"
if [[ ! -f "$summary" ]]; then
  echo "FAIL: missing $summary" >&2
  exit 1
fi

fail() {
  echo "bench_summary_selftest: $*" >&2
  exit 1
}

run_expect() { # <case> <expected-stderr-fragment> <results-dir>
  local case_name="$1"
  local expected="$2"
  local results="$3"
  local status=0
  python3 "$summary" "$results" >"$results/stdout.md" 2>"$results/stderr.log" ||
    status=$?
  if [[ "$status" -eq 0 ]]; then
    fail "$case_name: summarizer accepted invalid evidence"
  fi
  if ! grep -Fq "$expected" "$results/stderr.log"; then
    fail "$case_name: stderr lacks '$expected': $(cat "$results/stderr.log")"
  fi
  echo "bench_summary_selftest: rejected $case_name"
}

valid_record() {
  cat <<'EOF'
{
  "mode": "throughput",
  "implementation": "mpmc-shm",
  "producers": 1,
  "consumers": 1,
  "payload_bytes": 64,
  "summary": {
    "msg_per_s_median": 1000000,
    "msg_per_s_min": 900000,
    "msg_per_s_max": 1100000,
    "failed_runs": 0,
    "measured_runs": 1
  }
}
EOF
}

# Empty summary object: not a zero-failure row.
mkdir -p "$tmp/empty"
cat >"$tmp/empty/empty.json" <<'EOF'
{
  "mode": "throughput",
  "implementation": "mpmc-shm",
  "producers": 1,
  "consumers": 1,
  "payload_bytes": 64,
  "summary": {}
}
EOF
run_expect empty-summary "missing or empty summary object" "$tmp/empty"

# A row that reports failed runs must fail the summary.
mkdir -p "$tmp/failed"
cat >"$tmp/failed/failed.json" <<'EOF'
{
  "mode": "throughput",
  "implementation": "mpmc-shm",
  "producers": 1,
  "consumers": 1,
  "payload_bytes": 64,
  "summary": {
    "msg_per_s_median": 1000000,
    "msg_per_s_min": 0,
    "msg_per_s_max": 1000000,
    "failed_runs": 1,
    "measured_runs": 0
  }
}
EOF
run_expect failed-runs "reports 1 failed run(s)" "$tmp/failed"

# failed_runs must be declared: an absent count is not zero failures.
mkdir -p "$tmp/no-failed-runs"
cat >"$tmp/no-failed-runs/missing.json" <<'EOF'
{
  "mode": "throughput",
  "implementation": "mpmc-shm",
  "producers": 1,
  "consumers": 1,
  "payload_bytes": 64,
  "summary": {
    "msg_per_s_median": 1000000,
    "measured_runs": 1
  }
}
EOF
printf 'missing.json\n' >"$tmp/no-failed-runs/expected-artifacts.txt"
run_expect missing-failed-runs "missing or invalid failed_runs count" \
  "$tmp/no-failed-runs"

# A zero measurement is not positive evidence.
mkdir -p "$tmp/zero-measurement"
cat >"$tmp/zero-measurement/zero.json" <<'EOF'
{
  "mode": "throughput",
  "implementation": "mpmc-shm",
  "producers": 1,
  "consumers": 1,
  "payload_bytes": 64,
  "summary": {
    "msg_per_s_median": 0,
    "failed_runs": 0,
    "measured_runs": 1
  }
}
EOF
printf 'zero.json\n' >"$tmp/zero-measurement/expected-artifacts.txt"
run_expect zero-measurement "summary has no usable throughput median" \
  "$tmp/zero-measurement"

# The runner's artifact manifest must be present.  Without it there is no
# declared matrix to compare the records against.
mkdir -p "$tmp/no-manifest"
valid_record >"$tmp/no-manifest/valid.json"
run_expect missing-manifest "missing artifact manifest" "$tmp/no-manifest"

# A whitespace-only JSONL file is not silently empty evidence.
mkdir -p "$tmp/whitespace"
valid_record >"$tmp/whitespace/valid.json"
printf '   \n\t\n\n' >"$tmp/whitespace/blank.jsonl"
run_expect whitespace-jsonl "whitespace-only JSONL" "$tmp/whitespace"

# A declared artifact that never appears must fail.
mkdir -p "$tmp/missing"
valid_record >"$tmp/missing/valid.json"
printf 'missing.json\n' >"$tmp/missing/expected-artifacts.txt"
run_expect missing-artifact "expected artifact is missing or empty" "$tmp/missing"

# A declared artifact that exists but carries no validated row must fail.
mkdir -p "$tmp/unvalidated"
valid_record >"$tmp/unvalidated/valid.json"
printf '{"mode": "throughput"}\n' >"$tmp/unvalidated/broken.json"
printf 'valid.json\nbroken.json\n' >"$tmp/unvalidated/expected-artifacts.txt"
run_expect unvalidated-artifact "expected artifact produced no validated row" \
  "$tmp/unvalidated"

# Valid control: one row and a matching declaration must pass.
mkdir -p "$tmp/valid"
valid_record >"$tmp/valid/valid.json"
printf 'valid.json\n' >"$tmp/valid/expected-artifacts.txt"
if ! python3 "$summary" "$tmp/valid" >"$tmp/valid/stdout.md" 2>"$tmp/valid/stderr.log"; then
  fail "valid control was rejected: $(cat "$tmp/valid/stderr.log")"
fi
echo "bench_summary_selftest: valid control accepted"

echo "bench_summary_selftest: ok"
