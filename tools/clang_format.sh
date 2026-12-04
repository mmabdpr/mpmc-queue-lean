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
if ! git ls-files -z -- '*.c' '*.h' '*.cc' '*.cpp' '*.cxx' '*.hpp' >"$listing"; then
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

"$clang_format" --dry-run --Werror "${files[@]}"
printf 'clang-format: %d tracked C/C++ files passed\n' "${#files[@]}"
