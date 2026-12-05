#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Source-level CBMC checks for the shipped C queue and shared-memory layout.
#
# These are not unit tests: CBMC consumes the production headers and
# translation units.  The queue-bytes and shared-memory layout harnesses have
# no input or loop bound; the name harness is bounded by the 202-byte public
# domain with unwinding assertions; the initializer/kernel harnesses state
# their fixed capacity and unwind bound explicitly.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

cbmc=${CBMC:-cbmc}
if ! command -v "$cbmc" >/dev/null 2>&1; then
  echo "verify_cbmc: CBMC not found (set CBMC=/path/to/cbmc)" >&2
  exit 77
fi
"$cbmc" --version

common=(
  --function main
  --bounds-check
  --pointer-check
  --conversion-check
  --signed-overflow-check
  --undefined-shift-check
)

run() {
  echo "==> $*"
  "$@"
}

run "$cbmc" verification/cbmc/queue_bytes.c \
  -I bindings/c/include -I bindings/c/src "${common[@]}"

run "$cbmc" verification/cbmc/shm_layout.c bindings/c/src/mpmc_shm.c \
  -I bindings/c/include -I bindings/c/src -I bindings/c/test_support -DMPMC_SHM_TESTING=1 "${common[@]}"

run "$cbmc" verification/cbmc/shm_name.c bindings/c/src/mpmc_shm.c \
  -I bindings/c/include -I bindings/c/src -I bindings/c/test_support -DMPMC_SHM_TESTING=1 "${common[@]}" \
  --unwind 202 --unwinding-assertions

# Capacity 2 needs three iterations: two loop bodies plus the exit check.
# Unwind 2 fails the initializer's unwinding assertion; unwind 3 discharges
# every unwinding assertion, so a larger bound adds no reachable schedule.
run "$cbmc" verification/cbmc/queue_init.c \
  -I bindings/c/include -I bindings/c/src "${common[@]}" -DMPMC_CBMC \
  --unwind 3 --unwinding-assertions

# The generated kernel push state-switch loop executes five iterations for
# this fixed schedule: states 0, 1, 2, and 3, then the state-4 return.  Unwind
# 4 leaves the push unwinding assertion reachable; unwind 5 is the smallest
# bound that discharges both the push and pop assertions.
run "$cbmc" verification/cbmc/kernel_fifo.c \
  -I bindings/c/include -I bindings/c/src "${common[@]}" -DMPMC_CBMC \
  --unwind 5 --unwinding-assertions

echo "verify_cbmc: all source-level checks passed"
