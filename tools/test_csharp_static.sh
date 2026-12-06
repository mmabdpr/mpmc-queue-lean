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

fixture_project=bindings/csharp/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj
fixture_dir="$(mktemp -d "${TMPDIR:-/tmp}/mpmc-csharp-policy.XXXXXX")"
control_dir=""
trap 'rm -rf "$fixture_dir" "$control_dir"' EXIT

# `dotnet format` uses an MSBuild workspace and prints only a generic notice at
# normal verbosity when it cannot resolve part of the graph.  Diagnostic
# verbosity names every loaded project and analyzer pass, so the gate can
# assert complete coverage and fail closed on any workspace warning instead of
# accepting the notice.
check_format_log() {
  local label="$1" log="$2" expected_files="$3"
  if grep -Eiq \
    'warnings were encountered while loading the workspace|found project reference without a matching metadata reference|(^|[[:space:]])warning[[:space:]:]|(^|[[:space:]])error[[:space:]:]' \
    "$log"; then
    echo "FAIL: $label reported a workspace warning or error" >&2
    cat "$log" >&2
    exit 1
  fi
  if ! grep -Fq "Formatted 0 of $expected_files files." "$log"; then
    echo "FAIL: $label did not format all $expected_files documents" >&2
    cat "$log" >&2
    exit 1
  fi
}

check_solution_workspace() {
  local log="$1" project matches
  local projects=(
    Mpmc.Lean.Benchmarks
    Mpmc.Lean.Examples
    Mpmc.Lean.Package
    Mpmc.Lean.PackageConsumer
    Mpmc.Lean.ProcessHarness
    Mpmc.Lean.Tests
    Mpmc.Lean
  )
  for project in "${projects[@]}"; do
    matches="$(grep -Ec "Running [0-9]+ analyzers on ${project//./\\.}\\.$" \
      "$log" || true)"
    if [[ "$matches" -lt 2 ]]; then
      echo "FAIL: dotnet format did not analyze $project in both passes" >&2
      cat "$log" >&2
      exit 1
    fi
    if ! grep -Fq "Project $project is using configuration from '$root/.editorconfig'." \
      "$log"; then
      echo "FAIL: dotnet format did not load the repository .editorconfig for $project" >&2
      cat "$log" >&2
      exit 1
    fi
  done
}

"${DOTNET:-dotnet}" restore bindings/csharp/Mpmc.Lean.slnx >/dev/null
"${DOTNET:-dotnet}" build bindings/csharp/Mpmc.Lean.slnx \
  -c Release --no-restore

# Mpmc.Lean.Tests references Mpmc.Lean with MpmcCSharpTesting=true.  Load the
# solution with that same global property so the project reference resolves to
# the workspace's single project instance; otherwise MSBuildWorkspace reports
# "Found project reference without a matching metadata reference" and may
# analyze an incomplete graph.  The Release solution build above remains the
# canonical configuration.
format_log="$fixture_dir/format-solution.log"
if ! MpmcCSharpTesting=true "${DOTNET:-dotnet}" format \
  bindings/csharp/Mpmc.Lean.slnx --verify-no-changes --no-restore \
  --verbosity diagnostic >"$format_log" 2>&1; then
  echo "FAIL: dotnet format rejected the C# solution" >&2
  cat "$format_log" >&2
  exit 1
fi
check_format_log "dotnet format solution" "$format_log" 53
check_solution_workspace "$format_log"

"${DOTNET:-dotnet}" restore "$fixture_project" >/dev/null
fixture_format_log="$fixture_dir/format-fixture.log"
if ! "${DOTNET:-dotnet}" format whitespace "$fixture_project" \
  --verify-no-changes --no-restore --verbosity diagnostic \
  >"$fixture_format_log" 2>&1; then
  echo "FAIL: dotnet format rejected the negative fixture" >&2
  cat "$fixture_format_log" >&2
  exit 1
fi
check_format_log "dotnet format negative fixture" "$fixture_format_log" 3

"$root/tools/test_csharp_negative.sh"
"$root/tools/test_csharp_publish.sh"

# The benchmark and example projects sit outside bindings/csharp, so their
# explicit import must keep the same fail-closed audit profile and source.  The
# canonical solution projects are checked too: the effective MSBuild values, not
# only the declarations in Directory.Build.props, are the policy users receive.
# A Release-only override must not relax them, and Debug must retain the same
# analyzers and code style as Release.
probe_script="$fixture_dir/probe_policy.py"
cat >"$probe_script" <<'PY'
# noqa: CPY001, D100, INP001 - synthetic fragment: the host owns the SPDX header, docstring, and package placement
import json
import sys

project = sys.argv[1]
mode = sys.argv[2] if sys.argv[2:] else "policy"
properties = json.load(sys.stdin)["Properties"]
if mode == "fixture":
    expected = {
        "EnableNETAnalyzers": sys.argv[3],
        "EnforceCodeStyleInBuild": sys.argv[4],
    }
else:
    expected = {
        "AnalysisLevel": "latest-all",
        "EnableNETAnalyzers": "true",
        "EnforceCodeStyleInBuild": "true",
        "NuGetAudit": "true",
        "NuGetAuditMode": "all",
        "NuGetAuditLevel": "low",
        "TreatWarningsAsErrors": "true",
        "Nullable": "enable",
    }
for name, value in expected.items():
    observed = properties.get(name)
    if observed != value:
        message = f"FAIL: {project} has {name}={observed!r}, expected {value!r}"
        raise SystemExit(message)
if mode == "fixture":
    raise SystemExit(0)
codes = {code for code in properties.get("WarningsAsErrors", "").split(";") if code}
for code in ("NU1900", "NU1901", "NU1902", "NU1903", "NU1904", "NU1905"):
    if code not in codes:
        message = (
            f"FAIL: {project} WarningsAsErrors lacks {code}: "
            f"{properties.get('WarningsAsErrors')!r}"
        )
        raise SystemExit(message)
PY

probe_project() {
  local project="$1" configuration="$2"
  "${DOTNET:-dotnet}" msbuild "$project" \
    -p:Configuration="$configuration" \
    -getProperty:AnalysisLevel \
    -getProperty:EnableNETAnalyzers \
    -getProperty:EnforceCodeStyleInBuild \
    -getProperty:NuGetAudit \
    -getProperty:NuGetAuditMode \
    -getProperty:NuGetAuditLevel \
    -getProperty:RestoreConfigFile \
    -getProperty:TreatWarningsAsErrors \
    -getProperty:Nullable \
    -getProperty:WarningsAsErrors -nologo |
    python3 "$probe_script" "$project"
}

# The negative fixture keeps analyzers and code style enabled by default, so
# the positive-control build and the solution/CodeQL paths use the full
# warnings-as-errors profile.  Only the intentionally uncompilable negative
# cases pass the negative-only property, which must turn both off.  Probe both
# configurations: a Debug-only default must not be the only checked path.
probe_fixture_analyzers() {
  local configuration="$1" enabled="$2"
  shift 2
  "${DOTNET:-dotnet}" msbuild "$fixture_project" \
    -p:Configuration="$configuration" "$@" \
    -getProperty:EnableNETAnalyzers \
    -getProperty:EnforceCodeStyleInBuild -nologo |
    python3 "$probe_script" "$fixture_project" fixture "$enabled" "$enabled"
}

for configuration in Debug Release; do
  probe_fixture_analyzers "$configuration" true
  probe_fixture_analyzers "$configuration" false -p:MpmcNegativeFixture=true
done
positive_block=$(sed -n '/^# Positive control:/,/^fi$/p' \
  tools/test_csharp_negative.sh)
if [[ -z "$positive_block" ]] ||
  grep -Fq -- '-p:MpmcNegativeFixture=true' <<<"$positive_block"; then
  echo "FAIL: the negative fixture positive control uses MpmcNegativeFixture" >&2
  exit 1
fi
if ! grep -Fq -- '-p:MpmcNegativeFixture=true' tools/test_csharp_negative.sh; then
  echo "FAIL: the negative fixture cases do not set MpmcNegativeFixture=true" >&2
  exit 1
fi
if [[ "$(grep -Fc -- '-p:MpmcNegativeFixture=true' \
  tools/test_csharp_negative.sh)" -ne 1 ]] ||
  ! grep -A2 -F "build_fixture \"\$case\"" tools/test_csharp_negative.sh |
  grep -Fq -- '-p:MpmcNegativeFixture=true'; then
  echo "FAIL: MpmcNegativeFixture=true is not limited to the negative-case build" >&2
  exit 1
fi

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
  for configuration in Debug Release; do
    probe_project "$project" "$configuration"
  done
done
for project in "${support_projects[@]}"; do
  properties="$("${DOTNET:-dotnet}" msbuild "$project" \
    -p:Configuration=Release -getProperty:RestoreConfigFile -nologo)"
  if ! grep -Fq 'bindings/csharp/NuGet.config' <<<"$properties"; then
    echo "FAIL: $project does not share the binding NuGet.config" >&2
    exit 1
  fi
done

# A positive control must fail when analyzers or IDE code style are disabled.
# It imports the real policy and lives under the checkout, so the repository
# root .editorconfig (which names IDE0005 and promotes analyzer diagnostics)
# applies exactly as it does to the solution.  build-csharp/ is git-ignored.
mkdir -p "$root/build-csharp"
control_dir="$(mktemp -d "$root/build-csharp/analyzer-control.XXXXXX")"
cat >"$control_dir/AnalyzerControl.csproj" <<EOF
<Project Sdk="Microsoft.NET.Sdk">
  <Import Project="$root/bindings/csharp/Directory.Build.props" />
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <RestoreConfigFile>$root/bindings/csharp/NuGet.config</RestoreConfigFile>
  </PropertyGroup>
</Project>
EOF
cat >"$control_dir/Program.cs" <<'EOF'
using System.Text;

namespace AnalyzerControl;

internal static class Program
{
    private static int Main()
    {
        try
        {
            return 0;
        }
        catch (System.Exception)
        {
            return 1;
        }
    }
}
EOF
control_log="$fixture_dir/analyzer-control.log"
if "${DOTNET:-dotnet}" build "$control_dir/AnalyzerControl.csproj" \
  -c Release >"$control_log" 2>&1; then
  echo "FAIL: the analyzer control compiled; analyzers or code style are disabled" >&2
  cat "$control_log" >&2
  exit 1
fi
for code in IDE0005 CA1031; do
  if ! grep -Fq "error $code:" "$control_log"; then
    echo "FAIL: the analyzer control did not report $code" >&2
    cat "$control_log" >&2
    exit 1
  fi
done

# Each temporary project imports the real policy and then disables one reviewed
# value only under Release.  The probe must observe the override and report the
# exact failure instead of accepting a Debug evaluation.
cat >"$fixture_dir/ReleaseDisablesWarnings.csproj" <<EOF
<Project Sdk="Microsoft.NET.Sdk">
  <Import Project="$root/bindings/csharp/Directory.Build.props" />
  <PropertyGroup Condition="'\$(Configuration)' == 'Release'">
    <TreatWarningsAsErrors>false</TreatWarningsAsErrors>
  </PropertyGroup>
</Project>
EOF
cat >"$fixture_dir/ReleaseDisablesNullable.csproj" <<EOF
<Project Sdk="Microsoft.NET.Sdk">
  <Import Project="$root/bindings/csharp/Directory.Build.props" />
  <PropertyGroup Condition="'\$(Configuration)' == 'Release'">
    <Nullable>disable</Nullable>
  </PropertyGroup>
</Project>
EOF
cat >"$fixture_dir/ReleaseDropsAuditCode.csproj" <<EOF
<Project Sdk="Microsoft.NET.Sdk">
  <Import Project="$root/bindings/csharp/Directory.Build.props" />
  <PropertyGroup Condition="'\$(Configuration)' == 'Release'">
    <WarningsAsErrors>NU1900;NU1901;NU1902;NU1904;NU1905</WarningsAsErrors>
  </PropertyGroup>
</Project>
EOF

expect_release_failure() {
  local project="$1" expected="$2" output
  if output="$(probe_project "$project" Release 2>&1)"; then
    echo "FAIL: Release-only override in $project was accepted" >&2
    exit 1
  fi
  if [[ "$output" != *"$expected"* ]]; then
    echo "FAIL: $project did not report $expected" >&2
    printf '%s\n' "$output" >&2
    exit 1
  fi
}

expect_release_failure "$fixture_dir/ReleaseDisablesWarnings.csproj" \
  "has TreatWarningsAsErrors='false', expected 'true'"
expect_release_failure "$fixture_dir/ReleaseDisablesNullable.csproj" \
  "has Nullable='disable', expected 'enable'"
expect_release_failure "$fixture_dir/ReleaseDropsAuditCode.csproj" \
  'WarningsAsErrors lacks NU1903'

# A later, contradictory property group must fail even when an earlier group
# declares the reviewed value.  The fixture is generated outside the tree so
# the real configuration stays valid.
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
echo "C# audit and analyzer policy: Debug/Release canonical and support probes effective; negative fixture analyzers enabled by default and disabled only for negative cases in both configurations; dotnet format workspace complete and warning-free; analyzer/IDE control rejected as seeded; contradictory and Release-only overrides rejected"
