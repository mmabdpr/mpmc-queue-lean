#!/usr/bin/env bash
# The scoped-callback safety claim is a compiler guarantee.  This project is
# intentionally excluded from the solution and is built once per negative case;
# each build must fail with that case's diagnostic.  A clean build, an
# unrelated compiler error, or a different diagnostic is a failure.
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-csharp-negative.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

cases=(SPAN BORROW_RETURN BORROW_CAPTURE)
patterns=(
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
  pattern="${patterns[$index]}"
  description="${descriptions[$index]}"
  log="${tmp}/${case}.log"
  if "${DOTNET:-dotnet}" build \
      bindings/csharp/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj \
      -c Debug \
      -t:Rebuild \
      -p:MpmcCSharpTesting=true \
      -p:DefineConstants="MPMC_NEGATIVE_${case}" \
      -p:OutputPath="${tmp}/${case}/bin/" \
      -warnaserror >"$log" 2>&1; then
    echo "negative case ${case} unexpectedly compiled (${description})" >&2
    tail -40 "$log" >&2
    exit 1
  fi

  if ! grep -Eq "$pattern" "$log"; then
    echo "negative case ${case} failed without the expected diagnostic (${description})" >&2
    tail -60 "$log" >&2
    exit 1
  fi

  echo "negative case rejected: ${case} (${description})"
done

echo "negative C# fixture: all scoped-callback cases rejected"
