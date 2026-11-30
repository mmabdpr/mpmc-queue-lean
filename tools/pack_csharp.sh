#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Build the production native library for this host with Bazel and produce a
# local Mpmc.Lean NuGet package with the RID asset.  The package is not
# published.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
pack_root="${MPMC_CSHARP_PACK_ROOT:-$root/build-csharp/package}"
out_dir="${MPMC_CSHARP_PACK_OUT:-$root/build-csharp/packages}"

case "$(uname -s):$(uname -m)" in
  Darwin:arm64) rid="osx-arm64"; lib="libmpmc.dylib" ;;
  Linux:x86_64|Linux:amd64) rid="linux-x64"; lib="libmpmc.so" ;;
  Linux:aarch64|Linux:arm64) rid="linux-arm64"; lib="libmpmc.so" ;;
  *) echo "unsupported host for package build: $(uname -s)/$(uname -m)" >&2; exit 2 ;;
esac

bazel_args=()
if [[ -n "${MPMC_BAZEL_ARGS:-}" ]]; then
  read -r -a bazel_args <<<"$MPMC_BAZEL_ARGS"
fi
if [[ "$rid" == "linux-arm64" && ${#bazel_args[@]} -eq 0 ]]; then
  bazel_args+=(--config=arm64-lse)
fi

cd "$root"
bazel build "${bazel_args[@]}" //bindings/c:mpmc_shared
native=""
while IFS= read -r file; do
  case "$file" in
    */libmpmc_shared.so|*/libmpmc_shared.dylib) native="$root/$file" ;;
  esac
done < <(bazel cquery "${bazel_args[@]}" --output=files //bindings/c:mpmc_shared)

if [[ -z "$native" || ! -f "$native" ]]; then
  echo "pack: could not find the Bazel shared library" >&2
  exit 1
fi

mkdir -p "$pack_root/runtimes/$rid/native" "$out_dir"
cp -L "$native" "$pack_root/runtimes/$rid/native/$lib"

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
"${DOTNET:-dotnet}" pack \
  "$root/bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj" \
  -c Release \
  -p:MpmcCSharpTesting=false \
  -p:MpmcNativeRoot="$pack_root" \
  -o "$out_dir"

echo "package written under $out_dir"
