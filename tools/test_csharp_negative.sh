#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# The scoped-callback safety claim is a compiler guarantee.  This project is
# intentionally excluded from the solution and is built once per negative case;
# each build must fail with that case's diagnostic.  A clean build, an
# unrelated compiler error, or a different diagnostic is a failure.  The
# undefined build first acts as a positive control, so a broken fixture cannot
# pass by failing for the wrong reason.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-csharp-negative.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

dotnet="${DOTNET:-dotnet}"
fixture="bindings/csharp/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj"

build_fixture() {
  local label="$1"
  shift
  "$dotnet" build "$fixture" \
    -c Debug \
    -t:Rebuild \
    -p:MpmcCSharpTesting=true \
    -p:OutputPath="${tmp}/${label}/bin/" \
    -warnaserror "$@"
}

# Positive control: without a negative define the fixture must compile.  This
# also proves the reference project and the extra compiler flags are healthy.
positive_log="${tmp}/positive.log"
if ! build_fixture positive >"$positive_log" 2>&1; then
  echo "negative fixture did not compile without a negative define (positive control)" >&2
  tail -60 "$positive_log" >&2
  exit 1
fi

cases=(SPAN BORROW_RETURN BORROW_CAPTURE)
allowed=(
  'CS8352'
  'CS8352'
  'CS9108|CS8175'
)
descriptions=(
  'scoped ReadOnlySpan return'
  'scoped ShmBorrow return'
  'scoped ShmBorrow capture'
)

for index in "${!cases[@]}"; do
  case="${cases[$index]}"
  pattern="${allowed[$index]}"
  description="${descriptions[$index]}"
  log="${tmp}/${case}.log"

  if build_fixture "$case" \
    -p:DefineConstants="MPMC_NEGATIVE_${case}" >"$log" 2>&1; then
    echo "negative case ${case} unexpectedly compiled (${description})" >&2
    tail -40 "$log" >&2
    exit 1
  fi

  # Collect every compiler error code, ignoring MSBuild failures that carry no
  # compiler diagnostic.  Duplicates are expected: the summary repeats them.
  codes=$(grep -Eo 'error CS[0-9]{4}' "$log" | sed 's/^error //' | sort -u || true)
  if [[ -z "$codes" ]]; then
    echo "negative case ${case} failed without a compiler diagnostic (${description})" >&2
    tail -60 "$log" >&2
    exit 1
  fi

  if ! grep -Eq "^(${pattern})$" <<<"$codes"; then
    echo "negative case ${case} did not report an expected diagnostic (${description})" >&2
    echo "expected one of: ${pattern}; received: $(tr '\n' ' ' <<<"$codes")" >&2
    tail -60 "$log" >&2
    exit 1
  fi

  unexpected=$(grep -Ev "^(${pattern})$" <<<"$codes" || true)
  if [[ -n "$unexpected" ]]; then
    echo "negative case ${case} reported unrelated compiler errors (${description})" >&2
    echo "allowed: ${pattern}; unexpected: $(tr '\n' ' ' <<<"$unexpected")" >&2
    tail -60 "$log" >&2
    exit 1
  fi

  echo "negative case rejected: ${case} (${description})"
done

echo "negative C# fixture: positive control compiled and all scoped-callback cases rejected"
