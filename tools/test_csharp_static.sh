#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Formatting, the scoped-span negative fixture, and the publish-time
# single-file/trim analysis.  Kept separate from the C# test matrix so these
# checks can run in parallel with the native lanes.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1

"${DOTNET:-dotnet}" restore bindings/csharp/Mpmc.Lean.slnx >/dev/null
"${DOTNET:-dotnet}" build bindings/csharp/Mpmc.Lean.slnx \
  -c Release --no-restore
"${DOTNET:-dotnet}" format bindings/csharp/Mpmc.Lean.slnx \
  --verify-no-changes --no-restore
"${DOTNET:-dotnet}" restore \
  bindings/csharp/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj \
  >/dev/null
"${DOTNET:-dotnet}" format whitespace \
  bindings/csharp/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj \
  --verify-no-changes --no-restore
"$root/tools/test_csharp_negative.sh"
"$root/tools/test_csharp_publish.sh"

# The benchmark and example projects sit outside bindings/csharp, so their
# explicit import must keep the same fail-closed audit profile and source.
for project in \
  bench/csharp/Mpmc.Lean.Benchmarks.csproj \
  examples/csharp/Mpmc.Lean.Examples.csproj; do
  properties="$("${DOTNET:-dotnet}" msbuild "$project" \
    -getProperty:NuGetAudit \
    -getProperty:NuGetAuditMode \
    -getProperty:NuGetAuditLevel \
    -getProperty:RestoreConfigFile \
    -getProperty:WarningsAsErrors -nologo)"
  for expected in \
    '"NuGetAudit": "true"' \
    '"NuGetAuditMode": "all"' \
    '"NuGetAuditLevel": "low"' \
    'bindings/csharp/NuGet.config' \
    'NU1900' \
    'NU1905'; do
    if ! grep -Fq "$expected" <<<"$properties"; then
      echo "FAIL: $project does not share $expected" >&2
      exit 1
    fi
  done
done
echo "C# audit profile: bench and example projects share the binding settings"
