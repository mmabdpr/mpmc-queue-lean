#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Start the C++ creator and the C# and Rust participants, validate the
# deterministic hello/echo exchange, and exit nonzero on a mismatch or timeout.
# The C++ creator creates all three named inboxes before the runner starts the
# other two processes, which attach by name.
#
# Usage:
#   run.sh <cpp-node> <csharp-node> <rust-node> <libmpmc-shared-object>
set -uo pipefail

if [[ $# -ne 4 ]]; then
  echo "usage: $0 <cpp-node> <csharp-node> <rust-node> <libmpmc>" >&2
  exit 2
fi

os=$(uname -s)
case "$os" in
  Linux | Darwin) ;;
  *)
    echo "SKIP: cross-language shared memory is supported only on Linux and macOS (found $os)"
    exit 0
    ;;
esac

if [[ "$os" == Linux && ! -e /dev/shm ]]; then
  echo "SKIP: /dev/shm is not available"
  exit 0
fi

if [[ "$os" == Linux ]] && [[ ! -d /dev/shm || ! -w /dev/shm ]]; then
  echo "FAIL: /dev/shm exists but is not a writable directory" >&2
  exit 1
fi

resolve() {
  local path=$1
  if [[ "$path" == /* ]]; then
    printf '%s\n' "$path"
    return
  fi
  local root=${TEST_SRCDIR:-$PWD}
  if [[ -n "${TEST_WORKSPACE:-}" ]]; then
    root="$root/$TEST_WORKSPACE"
  fi
  printf '%s\n' "$root/$path"
}

cpp_bin=$(resolve "$1")
csharp_bin=$(resolve "$2")
rust_bin=$(resolve "$3")
lib_path=$(resolve "$4")

for binary in "$cpp_bin" "$csharp_bin" "$rust_bin" "$lib_path"; do
  if [[ ! -e "$binary" ]]; then
    echo "FAIL: missing input $binary" >&2
    exit 1
  fi
done

work=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-xlang.XXXXXX") || exit 1
base=""
pids=()

cleanup() {
  local status=$?
  local pid
  if ((${#pids[@]} > 0)); then
    for pid in "${pids[@]}"; do
      kill "$pid" 2>/dev/null || true
    done
    for pid in "${pids[@]}"; do
      wait "$pid" 2>/dev/null || true
    done
  fi
  if [[ -n "$base" ]]; then
    "$cpp_bin" --role cleanup --base "$base" >/dev/null 2>&1 || true
  fi
  rm -rf "$work"
  exit "$status"
}
trap cleanup EXIT INT TERM

base="mpmc-xlang-$$-$(date +%s)-$RANDOM"

MPMC_LIBRARY_PATH="$lib_path" "$cpp_bin" --role creator --base "$base" \
  >"$work/cpp.log" 2>&1 &
cpp_pid=$!
pids+=("$cpp_pid")

ready=0
deadline=$((SECONDS + 20))
while ((SECONDS < deadline)); do
  if grep -Fq "cross_language: ready" "$work/cpp.log"; then
    ready=1
    break
  fi
  if ! kill -0 "$cpp_pid" 2>/dev/null; then
    break
  fi
  sleep 0.05
done
if ((ready == 0)); then
  echo "FAIL: the C++ creator did not become ready" >&2
  cat "$work/cpp.log" >&2
  exit 1
fi

MPMC_LIBRARY_PATH="$lib_path" "$csharp_bin" --base "$base" \
  >"$work/csharp.log" 2>&1 &
csharp_pid=$!
pids+=("$csharp_pid")

"$rust_bin" --base "$base" >"$work/rust.log" 2>&1 &
rust_pid=$!
pids+=("$rust_pid")

forget_pid() {
  local target=$1
  local index
  for index in "${!pids[@]}"; do
    if [[ "${pids[index]}" == "$target" ]]; then
      unset 'pids[index]'
    fi
  done
}

# The readiness wait and this shared exchange budget fit the small-test timeout.
exchange_end=$((SECONDS + 30))
wait_for() {
  local name=$1
  local pid=$2
  while :; do
    if [[ "$(ps -o stat= -p "$pid" 2>/dev/null || true)" == Z* ]]; then
      forget_pid "$pid"
      wait "$pid" 2>/dev/null
      return $?
    fi
    if ! kill -0 "$pid" 2>/dev/null; then
      forget_pid "$pid"
      wait "$pid" 2>/dev/null
      return $?
    fi
    if ((SECONDS >= exchange_end)); then
      echo "FAIL: $name did not exit within the 30-second exchange budget" >&2
      kill "$pid" 2>/dev/null || true
      forget_pid "$pid"
      wait "$pid" 2>/dev/null || true
      return 1
    fi
    sleep 0.05
  done
}

status_cpp=0
status_csharp=0
status_rust=0
wait_for cpp "$cpp_pid" || status_cpp=$?
wait_for csharp "$csharp_pid" || status_csharp=$?
wait_for rust "$rust_pid" || status_rust=$?

if ((status_cpp != 0 || status_csharp != 0 || status_rust != 0)); then
  echo "FAIL: a participant failed (cpp=$status_cpp csharp=$status_csharp rust=$status_rust)" >&2
  for log in cpp csharp rust; do
    echo "--- $log.log ---" >&2
    cat "$work/$log.log" >&2
  done
  exit 1
fi

validate() {
  local log=$1
  local expected=$2
  local name=$3
  if ! grep -Fqx "$expected" "$work/$log.log"; then
    echo "FAIL: $name did not report the expected summary" >&2
    cat "$work/$log.log" >&2
    exit 1
  fi
}

validate cpp \
  "cross_language: cpp sent=4 received=4 peers=cpp:0,csharp:2,rust:2" \
  "the C++ participant"
validate csharp \
  "cross_language: csharp sent=4 received=4 peers=cpp:2,csharp:0,rust:2" \
  "the C# participant"
validate rust \
  "cross_language: rust sent=4 received=4 peers=cpp:2,csharp:2,rust:0" \
  "the Rust participant"

echo "cross_language: cpp, csharp, and rust exchanged hello and echo messages"
