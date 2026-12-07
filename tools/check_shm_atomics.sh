#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Audit the shipped shared-memory translation unit's atomic backend.
#
# Usage: check_shm_atomics.sh [CC] [SOURCE_ROOT] [EXTRA_CFLAGS]
#
# The script compiles bindings/c/src/mpmc_shm.c with the same architecture flags as the
# build (EXTRA_CFLAGS), verifies that no outlined
# __atomic_*/__sync_*/libatomic helper is referenced, and checks that the
# expected inline 16-byte sequence is present:
#
#   x86-64:        lock cmpxchg16b (+ lock cmpxchgq for hints)
#   arm64 LSE:     caspal
#   arm64 no-LSE:  ldaxp + stlxp
#
# Exit 0 on success, 1 on an audit failure, 77 when no disassembler or
# architecture support is available.  The CI workflows invoke this through
# tools/check_ci_guards.py, which treats exit 77 as a failure on a required
# supported runner; a developer running the script directly can treat 77 as a
# local-only skip.

set -eu

CC=${1:-cc}
ROOT=${2:-.}
EXTRA_CFLAGS=${3:-}
TMPBASE=${TMPDIR:-/tmp}
TMP="$TMPBASE/mpmc-shm-atomics-audit-$$"
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
mkdir -p "$TMP"

ARCH=$(uname -m)
CFLAGS=(-std=c11 -O2 "-I$ROOT/bindings/c/include")
if [ -n "$EXTRA_CFLAGS" ]; then
  # EXTRA_CFLAGS is a whitespace-separated flag list supplied by the build.
  read -r -a EXTRA_FLAGS <<<"$EXTRA_CFLAGS"
  if [ "${#EXTRA_FLAGS[@]}" -gt 0 ]; then
    CFLAGS+=("${EXTRA_FLAGS[@]}")
  fi
fi

case "$ARCH" in
  x86_64 | amd64)
    CFLAGS+=(-mcx16)
    ;;
  arm64 | aarch64)
    ;;
  *)
    echo "skip: unsupported host architecture '$ARCH'" >&2
    exit 77
    ;;
esac

# Distinguish "the pattern is absent" (grep exit 1) from "the search itself
# failed" (grep exit 2 or worse).  The latter must never look like a clean
# absence of an outlined helper or of the baseline ARM sequence.
audit_search() {
  local label=$1
  shift
  local status=0
  "$@" >/dev/null 2>&1 || status=$?
  if [ "$status" -gt 1 ]; then
    echo "audit: $label search failed with exit $status" >&2
    exit 1
  fi
  return "$status"
}

"$CC" "${CFLAGS[@]}" -c "$ROOT/bindings/c/src/mpmc_shm.c" -o "$TMP/mpmc_shm.o"

if ! command -v nm >/dev/null 2>&1; then
  echo "skip: nm is unavailable" >&2
  exit 77
fi
UNDEFINED="$TMP/undefined.txt"
if ! nm -u "$TMP/mpmc_shm.o" >"$UNDEFINED" 2>"$TMP/nm.err"; then
  echo "audit: nm failed to inspect mpmc_shm.o" >&2
  cat "$TMP/nm.err" >&2
  exit 1
fi
if audit_search "outlined atomic helper" \
  grep -E '(__atomic|__sync|__libatomic|__aarch64_cas|__aarch64_ld)' \
  "$UNDEFINED"; then
  echo "audit: outlined atomic helper referenced:" >&2
  grep -E '(__atomic|__sync|__libatomic|__aarch64_cas|__aarch64_ld)' \
    "$UNDEFINED" >&2
  exit 1
fi

DIS="$TMP/disassembly.txt"
if command -v otool >/dev/null 2>&1; then
  if ! otool -tvV "$TMP/mpmc_shm.o" >"$DIS"; then
    echo "audit: otool failed to disassemble mpmc_shm.o" >&2
    exit 1
  fi
elif command -v llvm-objdump >/dev/null 2>&1; then
  if ! llvm-objdump -d --no-show-raw-insn "$TMP/mpmc_shm.o" >"$DIS"; then
    echo "audit: llvm-objdump failed to disassemble mpmc_shm.o" >&2
    exit 1
  fi
elif command -v objdump >/dev/null 2>&1; then
  if ! objdump -d "$TMP/mpmc_shm.o" >"$DIS"; then
    echo "audit: objdump failed to disassemble mpmc_shm.o" >&2
    exit 1
  fi
else
  echo "skip: no otool/objdump/llvm-objdump available" >&2
  exit 77
fi

case "$ARCH" in
  x86_64 | amd64)
    if ! audit_search "x86-64 cmpxchg16b" \
      grep -qi 'lock[[:space:]]*cmpxchg16b' "$DIS"; then
      echo "audit: x86-64 cmpxchg16b sequence is missing" >&2
      exit 1
    fi
    if ! audit_search "x86-64 64-bit cmpxchg" \
      grep -qiE 'cmpxchg([^1]|$)' "$DIS"; then
      echo "audit: x86-64 64-bit cmpxchg sequence is missing" >&2
      exit 1
    fi
    echo "audit: found inline cmpxchg16b and cmpxchg"
    grep -i 'cmpxchg16b' "$DIS" | head -3
    ;;
  arm64 | aarch64)
    MACROS="$TMP/macros.txt"
    macro_status=0
    "$CC" "${CFLAGS[@]}" -dM -E -x c /dev/null \
      >"$MACROS" 2>"$TMP/macro.err" || macro_status=$?
    if [ "$macro_status" -ne 0 ]; then
      echo "audit: compiler macro probe failed with exit $macro_status" >&2
      cat "$TMP/macro.err" >&2
      exit 1
    fi
    if [ ! -s "$MACROS" ]; then
      echo "audit: compiler macro probe produced no output" >&2
      exit 1
    fi
    if audit_search "ARM atomic feature macro" \
      grep -q '__ARM_FEATURE_ATOMICS' "$MACROS"; then
      if ! audit_search "LSE caspal" grep -q 'caspal' "$DIS"; then
        echo "audit: LSE build is missing the caspal sequence" >&2
        exit 1
      fi
      if ! audit_search "LSE casal" grep -q 'casal' "$DIS"; then
        echo "audit: LSE build is missing the casal hint sequence" >&2
        exit 1
      fi
      if ! audit_search "LSE dmb ish" \
        grep -q 'dmb[[:space:]]*ish' "$DIS"; then
        echo "audit: LSE build is missing the seq_cst dmb ish barrier" >&2
        exit 1
      fi
      if audit_search "baseline LL/SC in LSE build" \
        grep -Eq '\b(ldaxr|stlxr|ldaxp|stlxp|clrex)\b' "$DIS"; then
        echo "audit: LSE build contains a baseline LL/SC sequence" >&2
        exit 1
      fi
      echo "audit: found inline caspal, casal, and dmb ish"
      grep -E 'caspal|casal' "$DIS" | head -4
    else
      if ! audit_search "baseline ldaxp" grep -q 'ldaxp' "$DIS" ||
        ! audit_search "baseline stlxp" grep -q 'stlxp' "$DIS"; then
        echo "audit: baseline arm64 build is missing ldaxp/stlxp" >&2
        exit 1
      fi
      if ! audit_search "baseline ldaxr" grep -q 'ldaxr' "$DIS" ||
        ! audit_search "baseline stlxr" grep -q 'stlxr' "$DIS"; then
        echo "audit: baseline arm64 build is missing the hint ldaxr/stlxr sequence" >&2
        exit 1
      fi
      if audit_search "LSE CAS in baseline build" \
        grep -Eq '\b(casal|caspal|cas[abhl]?)\b' "$DIS"; then
        echo "audit: baseline arm64 build contains an LSE CAS instruction" >&2
        exit 1
      fi
      echo "audit: found inline ldaxp/stlxp and ldaxr/stlxr, no LSE CAS"
      grep -E 'ldaxp|stlxp' "$DIS" | head -4
    fi
    ;;
esac

echo "audit: no outlined atomic helpers in mpmc_shm.o"
