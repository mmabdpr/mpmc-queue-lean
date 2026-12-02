#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Publish the package consumer as a trimmed single file for the current RID.
# This is the only check that runs the SingleFile and trim analyzers at publish
# time, so an IL3000 (Assembly.Location) regression in the native-library
# loader fails here instead of shipping silently.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1

case "$(uname -s):$(uname -m)" in
  Darwin:arm64)
    rid=osx-arm64
    ;;
  Linux:x86_64 | Linux:amd64)
    rid=linux-x64
    ;;
  Linux:aarch64 | Linux:arm64)
    rid=linux-arm64
    ;;
  *)
    echo "publish smoke does not support $(uname -s):$(uname -m)" >&2
    exit 1
    ;;
esac

tmp=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-csharp-publish.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

log="${tmp}/publish.log"
if ! "${DOTNET:-dotnet}" publish \
  bindings/csharp/Mpmc.Lean.PackageConsumer/Mpmc.Lean.PackageConsumer.csproj \
  -c Release \
  -r "$rid" \
  --self-contained true \
  -p:PublishSingleFile=true \
  -p:PublishTrimmed=true \
  -p:TreatWarningsAsErrors=true \
  -warnaserror \
  -o "${tmp}/publish" >"$log" 2>&1; then
  cat "$log" >&2
  if grep -Eq 'NU1101|Unable to find package|NETSDK1102' "$log"; then
    echo "publish smoke for ${rid} could not restore the" \
      "Microsoft.NETCore.App.Runtime.${rid} pack" >&2
  else
    echo "publish smoke for ${rid} was rejected by the compiler or analyzer" >&2
  fi
  exit 1
fi

echo "publish smoke: ${rid} trimmed single-file publish completed without analyzer warnings"
