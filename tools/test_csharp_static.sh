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
# explicit import must keep the same fail-closed audit profile and source.  The
# canonical solution projects are checked too: the effective MSBuild values,
# not only the declarations in Directory.Build.props, are the policy users
# receive.
canonical_projects=(
  bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj
  bindings/csharp/Mpmc.Lean.Tests/Mpmc.Lean.Tests.csproj
  bindings/csharp/Mpmc.Lean.Package/Mpmc.Lean.Package.csproj
  bindings/csharp/Mpmc.Lean.PackageConsumer/Mpmc.Lean.PackageConsumer.csproj
  bindings/csharp/Mpmc.Lean.ProcessHarness/Mpmc.Lean.ProcessHarness.csproj
)
support_projects=(
  bench/csharp/Mpmc.Lean.Benchmarks.csproj
  examples/csharp/Mpmc.Lean.Examples.csproj
)
for project in "${canonical_projects[@]}" "${support_projects[@]}"; do
  properties="$("${DOTNET:-dotnet}" msbuild "$project" \
    -getProperty:AnalysisLevel \
    -getProperty:EnforceCodeStyleInBuild \
    -getProperty:NuGetAudit \
    -getProperty:NuGetAuditMode \
    -getProperty:NuGetAuditLevel \
    -getProperty:RestoreConfigFile \
    -getProperty:WarningsAsErrors -nologo)"
  for expected in \
    '"AnalysisLevel": "latest-all"' \
    '"EnforceCodeStyleInBuild": "true"' \
    '"NuGetAudit": "true"' \
    '"NuGetAuditMode": "all"' \
    '"NuGetAuditLevel": "low"' \
    'NU1900' \
    'NU1905'; do
    if ! grep -Fq "$expected" <<<"$properties"; then
      echo "FAIL: $project does not share $expected" >&2
      exit 1
    fi
  done
done
for project in "${support_projects[@]}"; do
  properties="$("${DOTNET:-dotnet}" msbuild "$project" \
    -getProperty:RestoreConfigFile -nologo)"
  if ! grep -Fq 'bindings/csharp/NuGet.config' <<<"$properties"; then
    echo "FAIL: $project does not share the binding NuGet.config" >&2
    exit 1
  fi
done

# A later, contradictory property group must fail even when an earlier group
# declares the reviewed value.  The fixture is generated outside the tree so
# the real configuration stays valid.
fixture_dir="$(mktemp -d "${TMPDIR:-/tmp}/mpmc-csharp-policy.XXXXXX")"
trap 'rm -rf "$fixture_dir"' EXIT
cat >"$fixture_dir/Directory.Build.props" <<'EOF'
<Project>
  <PropertyGroup>
    <TargetFramework>net11.0</TargetFramework>
    <LangVersion>15.0</LangVersion>
    <Nullable>enable</Nullable>
    <TreatWarningsAsErrors>true</TreatWarningsAsErrors>
    <AnalysisLevel>latest-all</AnalysisLevel>
    <EnforceCodeStyleInBuild>true</EnforceCodeStyleInBuild>
    <NuGetAudit>true</NuGetAudit>
    <NuGetAuditMode>all</NuGetAuditMode>
    <NuGetAuditLevel>low</NuGetAuditLevel>
    <WarningsAsErrors>NU1900;NU1901;NU1902;NU1903;NU1904;NU1905</WarningsAsErrors>
  </PropertyGroup>
  <PropertyGroup>
    <NuGetAuditLevel>high</NuGetAuditLevel>
  </PropertyGroup>
</Project>
EOF
if rejection="$(python3 "$root/tools/check_config.py" \
  --directory-props "$fixture_dir/Directory.Build.props" 2>&1 >/dev/null)"; then
  echo "FAIL: a later contradictory property override was accepted" >&2
  exit 1
fi
if ! grep -Fq 'NuGetAuditLevel' <<<"$rejection" ||
  ! grep -Fq 'must be low for every declaration' <<<"$rejection"; then
  echo "FAIL: contradictory override did not report the expected rejection" >&2
  printf '%s\n' "$rejection" >&2
  exit 1
fi
echo "C# audit and analyzer policy: canonical projects effective; override rejected"
