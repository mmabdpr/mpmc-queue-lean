#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Build the production native library for this host and produce a local
# Mpmc.Lean NuGet package with the RID asset.  The package is not published.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
native_build="${MPMC_CSHARP_PRODUCTION_BUILD:-$root/build-csharp/production-native}"
pack_root="${MPMC_CSHARP_PACK_ROOT:-$root/build-csharp/package}"
out_dir="${MPMC_CSHARP_PACK_OUT:-$root/build-csharp/packages}"
arch_flags="${MPMC_ARCH_FLAGS:-}"

case "$(uname -s):$(uname -m)" in
  Darwin:arm64) rid="osx-arm64"; lib="libmpmc.dylib" ;;
  Linux:x86_64|Linux:amd64) rid="linux-x64"; lib="libmpmc.so" ;;
  Linux:aarch64|Linux:arm64)
    rid="linux-arm64"
    lib="libmpmc.so"
    arch_flags="${arch_flags:--march=armv8.1-a+lse}"
    ;;
  *) echo "unsupported host for package build: $(uname -s)/$(uname -m)" >&2; exit 2 ;;
esac

cmake_args=(
  -S "$root"
  -B "$native_build"
  -DCMAKE_BUILD_TYPE=Release
  -DBUILD_SHARED_LIBS=ON
  -DMPMC_BUILD_TESTS=OFF
  -DMPMC_BUILD_BENCH=OFF
  -DMPMC_INSTALL=OFF
)
if [[ -n "${CC:-}" ]]; then cmake_args+=("-DCMAKE_C_COMPILER=$CC"); fi
if [[ -n "$arch_flags" ]]; then cmake_args+=("-DCMAKE_C_FLAGS=$arch_flags"); fi

cmake "${cmake_args[@]}"
cmake --build "$native_build" --target mpmc -j "${MPMC_JOBS:-4}"

mkdir -p "$pack_root/runtimes/$rid/native" "$out_dir"
cp -L "$native_build/$lib" "$pack_root/runtimes/$rid/native/$lib"

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
"${DOTNET:-dotnet}" pack \
  "$root/bindings/dotnet/Mpmc.Lean/Mpmc.Lean.csproj" \
  -c Release \
  -p:MpmcCSharpTesting=false \
  -p:MpmcNativeRoot="$pack_root" \
  -o "$out_dir"

echo "package written under $out_dir"
