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
