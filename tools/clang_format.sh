#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Check every first-party C/C++ source and header with the pinned formatter.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"

clang_format="${CLANG_FORMAT:-clang-format}"
if ! command -v "$clang_format" >/dev/null 2>&1; then
  echo "clang_format: $clang_format not found; set CLANG_FORMAT" >&2
  exit 1
fi

files=()
while IFS= read -r file; do files+=("$file"); done < <(
  git ls-files '*.c' '*.h' '*.cc' '*.cpp' '*.cxx' '*.hpp'
)

"$clang_format" --dry-run --Werror "${files[@]}"
printf 'clang-format: %d files passed\n' "${#files[@]}"
