#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Check every tracked C/C++ source and header with the pinned formatter.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"

clang_format="${CLANG_FORMAT:-clang-format}"
if ! command -v "$clang_format" >/dev/null 2>&1; then
  echo "clang_format: $clang_format not found; set CLANG_FORMAT" >&2
  exit 1
fi

listing=$(mktemp "${TMPDIR:-/tmp}/mpmc-clang-format.XXXXXX")
selftest_dir=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-clang-format-selftest.XXXXXX")
trap 'rm -rf "$listing" "$selftest_dir"' EXIT

# One selector list drives both the self-test and the real inventory, so a
# dropped extension cannot leave the self-test checking a different set.
source_globs=(
  '*.c'
  '*.h'
  '*.cc'
  '*.cpp'
  '*.cxx'
  '*.hh'
  '*.hpp'
  '*.hxx'
  '*.inc'
)

# Representative-path self-test: a fresh repository proves that .hh and .hxx
# headers are selected and an unrelated .txt file is not.
if ! git -C "$selftest_dir" init -q; then
  echo "clang_format: cannot initialize the selector self-test repository" >&2
  exit 1
fi
touch "$selftest_dir/sample.c" "$selftest_dir/sample.hh" \
  "$selftest_dir/sample.hxx" "$selftest_dir/sample.txt"
if ! git -C "$selftest_dir" add sample.c sample.hh sample.hxx sample.txt ||
  ! git -C "$selftest_dir" ls-files -z -- "${source_globs[@]}" \
    >"$selftest_dir/listing"; then
  echo "clang_format: selector self-test could not enumerate its fixture" >&2
  exit 1
fi
selected=()
while IFS= read -r -d '' file; do
  selected+=("$file")
done <"$selftest_dir/listing"
expected_selection=(sample.c sample.hh sample.hxx)
if [[ "${selected[*]}" != "${expected_selection[*]}" ]]; then
  echo "clang_format: selector self-test selected ${selected[*]}, expected ${expected_selection[*]}" >&2
  exit 1
fi

# Fail closed: process substitution would hide a Git failure, and an empty
# inventory would make the formatter check vacuously pass.
if ! git ls-files -z -- "${source_globs[@]}" \
  >"$listing"; then
  echo "clang_format: git ls-files failed; refusing a partial check" >&2
  exit 1
fi

files=()
while IFS= read -r -d '' file; do
  files+=("$file")
done <"$listing"
if ((${#files[@]} == 0)); then
  echo "clang_format: git ls-files returned no tracked C/C++ files" >&2
  exit 1
fi

# The generated kernel header is part of this inventory.  Its generator emits
# the exact 80-column `clang-format` layout, so it is checked like every other
# file; regeneration is byte-compared by
# `python3 tools/check_ci_guards.py generated` in the Lean job.  A missing
# generated path is reported here instead of silently shrinking the inventory.
if [[ ! -e bindings/c/include/mpmc/detail/kernel.inc ]]; then
  echo "clang_format: generated kernel header is missing" >&2
  exit 1
fi

"$clang_format" --dry-run --Werror "${files[@]}"
printf 'clang-format: %d tracked C/C++ and .inc files passed\n' "${#files[@]}"
