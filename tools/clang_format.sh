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
trap 'rm -f "$listing"' EXIT

# Fail closed: process substitution would hide a Git failure, and an empty
# inventory would make the formatter check vacuously pass.
if ! git ls-files -z -- '*.c' '*.h' '*.cc' '*.cpp' '*.cxx' '*.hpp' '*.inc' \
  >"$listing"; then
  echo "clang_format: git ls-files failed; refusing a partial check" >&2
  exit 1
fi

# The kernel header is rendered by `lake exe mpmc-codegen`; reformatting it
# would break the byte-for-byte generated-file gate.  Its generator-owned
# content is checked by `python3 tools/check_ci_guards.py generated` and by the
# codegen-diff CI step, while every other tracked header, including hand
# written `.inc` files, is formatted here.  A generated path that disappears
# fails the inventory instead of silently leaving the exclusion stale.
generated_files=(
  bindings/c/include/mpmc/detail/kernel.inc
)
files=()
generated_found=()
while IFS= read -r -d '' file; do
  is_generated=0
  for generated in "${generated_files[@]}"; do
    if [[ "$file" == "$generated" ]]; then
      is_generated=1
      break
    fi
  done
  if ((is_generated)); then
    generated_found+=("$file")
  else
    files+=("$file")
  fi
done <"$listing"
if ((${#files[@]} == 0)); then
  echo "clang_format: git ls-files returned no tracked C/C++ files" >&2
  exit 1
fi
for generated in "${generated_files[@]}"; do
  found=0
  for candidate in "${generated_found[@]}"; do
    if [[ "$generated" == "$candidate" ]]; then
      found=1
      break
    fi
  done
  if ((! found)); then
    echo "clang_format: generated file $generated is missing" >&2
    exit 1
  fi
done

"$clang_format" --dry-run --Werror "${files[@]}"
printf 'clang-format: %d tracked C/C++ and .inc files passed (%d generated file(s) excluded)\n' \
  "${#files[@]}" "${#generated_found[@]}"
