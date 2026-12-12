#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Serialize the container-backed quality lanes on one host.
#
# The GCC compile, Linux clang-tidy, and Linux amd64 test lanes all drive the
# same podman or docker machine.  Two of them running at once, including from
# different worktrees, kill each other with daemon-level errors (podman daemon
# EOF, connection reset, pull timeout) that look like product failures.  This
# wrapper gives every lane one host-wide advisory lock so they queue instead.
#
# Usage:
#   tools/quality/lane_lock.sh --lane NAME --worktree PATH -- COMMAND [ARG...]
#   tools/quality/lane_lock.sh --selftest
#
# The lock is an exclusive `flock` on a stable lockfile.  The file is chosen
# from, in order, `MPMC_LANE_LOCK_FILE`, `MPMC_LANE_LOCK_DIR`,
# `QUALITY_TOOLS_DIR`, `XDG_RUNTIME_DIR`, and finally
# `$HOME/.cache/mpmc-quality`; it is never placed inside the worktree, so every
# worktree of the repository on this host contends on the same path.  A lane
# that has to queue prints one line naming the peer (lane, pid, worktree) and
# then waits up to `MPMC_LANE_LOCK_TIMEOUT` seconds (default 1800).  If the
# timeout expires the wrapper reports an environment error and exits 75; that
# is distinct from a test failure (1) and from a skip (77).
#
# The lock is taken on a file descriptor that is inherited by the lane process
# for its whole lifetime, so the kernel releases it on every exit path:
# success, failure, `SKIP (77)`, or a signal.  No trap is needed, and a lane
# that crashes cannot leave the lock held.
#
# Python's `fcntl.flock` is used because util-linux `flock(1)` is absent on
# macOS, which is where this lane usually runs; the semantics are the same on
# Linux.  `--selftest` proves both directions without touching the runtime:
# two lanes contend (one waits, both pass) and a held lock times out with the
# environment-error exit code.
set -euo pipefail

usage() {
  printf 'usage: %s --lane NAME --worktree PATH -- COMMAND [ARG...]\n' \
    "${BASH_SOURCE[0]}" >&2
  printf '       %s --selftest\n' "${BASH_SOURCE[0]}" >&2
  exit 2
}

lockfile_for_host() {
  if [[ -n ${MPMC_LANE_LOCK_FILE:-} ]]; then
    printf '%s' "$MPMC_LANE_LOCK_FILE"
    return 0
  fi
  local base
  if [[ -n ${MPMC_LANE_LOCK_DIR:-} ]]; then
    base=$MPMC_LANE_LOCK_DIR
  elif [[ -n ${QUALITY_TOOLS_DIR:-} ]]; then
    base=$QUALITY_TOOLS_DIR
  elif [[ -n ${XDG_RUNTIME_DIR:-} ]]; then
    base=$XDG_RUNTIME_DIR
  elif [[ -n ${HOME:-} ]]; then
    base=$HOME/.cache/mpmc-quality
  else
    printf 'lane_lock: environment error: HOME, QUALITY_TOOLS_DIR, and XDG_RUNTIME_DIR are all unset; set MPMC_LANE_LOCK_DIR\n' >&2
    exit 75
  fi
  printf '%s/mpmc-quality-container-lane.lock' "$base"
}

selftest() {
  local holder_pid status waited

  # Arrange: isolate the lockfile so the selftest never contends with a real
  # lane that may be running on this host.  The path is global because the
  # EXIT cleanup runs after this function's locals are gone.
  selftest_tmp=$(mktemp -d "${TMPDIR:-/tmp}/lane-lock-selftest.XXXXXX")
  trap 'rm -rf "$selftest_tmp"' EXIT
  local tmp=$selftest_tmp
  export MPMC_LANE_LOCK_FILE="$tmp/lane.lock"

  # Direction 1: a lone lane runs immediately and its exit code is unchanged.
  status=0
  MPMC_LANE_LOCK_TIMEOUT=10 bash "${BASH_SOURCE[0]}" --lane selftest-solo \
    --worktree "$tmp" -- bash -c 'exit 7' || status=$?
  if ((status != 7)); then
    printf 'lane_lock selftest: a lone lane returned %d, expected its own 7\n' \
      "$status" >&2
    return 1
  fi
  printf 'lane_lock selftest: lone lane passed through (exit 7)\n'

  # Direction 2: two lanes contend; the second waits, both complete cleanly.
  # Arrange: start the peer and wait until it owns the lock.
  rm -f "$tmp/lane.lock" "$tmp/waiter.err"
  bash "${BASH_SOURCE[0]}" --lane selftest-holder --worktree "$tmp" -- \
    bash -c 'exec sleep 3' &
  holder_pid=$!
  waited=0
  while ! grep -q 'lane=selftest-holder' "$tmp/lane.lock" 2>/dev/null; do
    sleep 0.1
    waited=$((waited + 1))
    if ((waited > 100)); then
      printf 'lane_lock selftest: the peer never acquired the lock\n' >&2
      kill "$holder_pid" 2>/dev/null || true
      wait "$holder_pid" 2>/dev/null || true
      return 1
    fi
  done

  # Act: run the second lane while the peer holds the lock.
  status=0
  MPMC_LANE_LOCK_TIMEOUT=20 bash "${BASH_SOURCE[0]}" --lane selftest-waiter \
    --worktree "$tmp" -- bash -c 'exit 0' 2>"$tmp/waiter.err" || status=$?

  # Assert: the waiter passed and named the peer it queued behind.
  waited=0
  wait "$holder_pid" || waited=$?
  if ((status != 0 || waited != 0)); then
    printf 'lane_lock selftest: contention failed (waiter %d, holder %d)\n' \
      "$status" "$waited" >&2
    return 1
  fi
  if ! grep -q 'waiting for the host container-lane lock' "$tmp/waiter.err"; then
    printf 'lane_lock selftest: the waiter did not print the waiting line\n' >&2
    return 1
  fi
  if ! grep -q 'lane=selftest-holder' "$tmp/waiter.err"; then
    printf 'lane_lock selftest: the waiting line did not name the peer lane\n' >&2
    return 1
  fi
  printf 'lane_lock selftest: one lane waited, both completed cleanly\n'

  # Direction 3: a held lock beyond the timeout is an environment error.
  # Arrange: hold the lock and wait until the holder record is visible.
  rm -f "$tmp/lane.lock" "$tmp/blocked.err"
  bash "${BASH_SOURCE[0]}" --lane selftest-timeout-holder --worktree "$tmp" -- \
    bash -c 'exec sleep 5' &
  holder_pid=$!
  waited=0
  while ! grep -q 'lane=selftest-timeout-holder' "$tmp/lane.lock" 2>/dev/null; do
    sleep 0.1
    waited=$((waited + 1))
    if ((waited > 100)); then
      printf 'lane_lock selftest: the timeout peer never acquired the lock\n' >&2
      kill "$holder_pid" 2>/dev/null || true
      wait "$holder_pid" 2>/dev/null || true
      return 1
    fi
  done

  # Act: try to take the lock with a one-second budget.
  status=0
  MPMC_LANE_LOCK_TIMEOUT=1 bash "${BASH_SOURCE[0]}" --lane selftest-blocked \
    --worktree "$tmp" -- bash -c 'exit 0' 2>"$tmp/blocked.err" || status=$?
  kill "$holder_pid" 2>/dev/null || true
  wait "$holder_pid" 2>/dev/null || true

  # Assert: the distinct environment-error code and message, never a test
  # failure or a skip.
  if ((status != 75)); then
    printf 'lane_lock selftest: a lock timeout returned %d, expected 75\n' \
      "$status" >&2
    return 1
  fi
  if ! grep -q 'environment error' "$tmp/blocked.err"; then
    printf 'lane_lock selftest: the timeout did not report an environment error\n' >&2
    return 1
  fi
  if ! grep -q 'timed out' "$tmp/blocked.err"; then
    printf 'lane_lock selftest: the timeout message did not explain the wait\n' >&2
    return 1
  fi
  printf 'lane_lock selftest: a held lock timed out as environment error 75\n'
  return 0
}

lane=
worktree=
selftest=0
while (($#)); do
  case $1 in
    --lane)
      (($# >= 2)) || usage
      lane=$2
      shift 2
      ;;
    --worktree)
      (($# >= 2)) || usage
      worktree=$2
      shift 2
      ;;
    --selftest)
      selftest=1
      shift
      ;;
    --)
      shift
      break
      ;;
    *)
      usage
      ;;
  esac
done

if ((selftest)); then
  selftest
  exit 0
fi

[[ -n $lane ]] || usage
(($# >= 1)) || usage

lockfile=$(lockfile_for_host)
lock_dir=$(dirname -- "$lockfile")
if ! mkdir -p -- "$lock_dir"; then
  printf 'lane_lock: environment error: cannot create lock directory %s\n' \
    "$lock_dir" >&2
  exit 75
fi

if ! command -v python3 >/dev/null 2>&1; then
  printf 'lane_lock: environment error: python3 is required to hold the container-lane lock\n' >&2
  exit 75
fi

timeout=${MPMC_LANE_LOCK_TIMEOUT:-1800}
if [[ ! $timeout =~ ^[0-9]+$ ]] || ((timeout <= 0)); then
  printf 'lane_lock: environment error: MPMC_LANE_LOCK_TIMEOUT=%s is not a positive integer\n' \
    "$timeout" >&2
  exit 75
fi

exec python3 - "$lockfile" "$timeout" "$lane" "$worktree" "$@" <<'PY'
# noqa: CPY001, D100, INP001 - the shell host owns the header and module shape
import errno
import fcntl
import os
import sys
import time
from pathlib import Path

lockfile, timeout_s, lane, worktree, *command = sys.argv[1:]
timeout = float(timeout_s)


def read_holder() -> str:
    """Return the current holder record, waiting briefly for it to be written."""
    for _ in range(20):
        try:
            record = (
                Path(lockfile)
                .read_text(encoding="utf-8", errors="replace")
                .strip()
            )
        except OSError:
            record = ""
        if record:
            return record
        time.sleep(0.05)
    return ""


fd = os.open(lockfile, os.O_RDWR | os.O_CREAT, 0o664)
deadline = time.monotonic() + timeout
announced = False
while True:
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        break
    except OSError as exc:
        if exc.errno not in (errno.EACCES, errno.EAGAIN):
            raise
    if not announced:
        holder = read_holder() or "an unknown peer"
        sys.stderr.write(
            f"lane_lock: {lane}: waiting for the host container-lane lock at "
            f"{lockfile} (held by {holder}); container lanes serialize on this "
            f"host, timeout {timeout:g}s\n"
        )
        sys.stderr.flush()
        announced = True
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        holder = read_holder() or "an unknown peer"
        sys.stderr.write(
            f"lane_lock: {lane}: environment error: timed out after "
            f"{timeout:g}s waiting for the host container-lane lock at "
            f"{lockfile} (held by {holder}); another container lane did not "
            f"finish. Rerun this lane alone once the peer exits.\n"
        )
        sys.stderr.flush()
        sys.exit(75)
    time.sleep(min(1.0, max(0.05, remaining)))

record = (
    f"lane={lane} pid={os.getpid()} worktree={worktree} "
    f"started={time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}"
)
os.ftruncate(fd, 0)
os.lseek(fd, 0, os.SEEK_SET)
os.write(fd, (record + "\n").encode())
os.fsync(fd)
os.set_inheritable(fd, True)  # noqa: FBT003 - the flag is the C signature
os.environ["MPMC_LANE_LOCK_HELD"] = "1"
try:
    os.execvp(command[0], command)  # noqa: S606 - replace the wrapper with the lane
except OSError as exc:
    sys.stderr.write(
        f"lane_lock: {lane}: environment error: could not execute "
        f"{command[0]}: {exc}\n"
    )
    sys.exit(75)
PY
