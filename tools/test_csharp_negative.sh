#!/usr/bin/env bash
# The scoped-callback safety claim is a compiler guarantee.  This project is
# intentionally excluded from the solution and must fail with an escape
# diagnostic; a clean build is a failure of this check.
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

log=$(mktemp "${TMPDIR:-/tmp}/mpmc-csharp-negative.XXXXXX")
trap 'rm -f "$log"' EXIT

if "${DOTNET:-dotnet}" build \
    bindings/dotnet/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj \
    -c Debug \
    -p:MpmcCSharpTesting=true \
    -warnaserror >"$log" 2>&1; then
  echo "negative fixture unexpectedly compiled" >&2
  tail -40 "$log" >&2
  exit 1
fi

if ! grep -q 'CS8352' "$log"; then
  echo "negative fixture failed without the expected escape diagnostic" >&2
  tail -60 "$log" >&2
  exit 1
fi

echo "negative fixture rejected with the expected scoped-span diagnostic"
