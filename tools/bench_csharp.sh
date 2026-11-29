#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Reproducible admission-gate vs per-operation SafeHandle AddRef comparison.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${MPMC_CSHARP_BENCH_BUILD:-$root/build-csharp/bench-native}"
arch_flags="${MPMC_ARCH_FLAGS:-}"
case "$(uname -s):$(uname -m)" in
  Linux:aarch64|Linux:arm64) arch_flags="${arch_flags:--march=armv8.1-a+lse}" ;;
esac

cmake -S "$root" -B "$build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON \
  -DMPMC_BUILD_TESTS=OFF \
  -DMPMC_BUILD_BENCH=OFF \
  -DMPMC_INSTALL=OFF \
  ${CC:+-DCMAKE_C_COMPILER="$CC"} \
  ${arch_flags:+-DCMAKE_C_FLAGS="$arch_flags"}
cmake --build "$build" --target mpmc -j "${MPMC_JOBS:-4}"

case "$(uname -s)" in
  Darwin) native="$build/libmpmc.dylib" ;;
  Linux) native="$build/libmpmc.so" ;;
  *) echo "unsupported host: $(uname -s)" >&2; exit 2 ;;
esac
if [[ ! -f "$native" ]]; then
  echo "benchmark native library missing: $native" >&2
  exit 1
fi

export MPMC_LIBRARY_PATH="$native"
export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
"${DOTNET:-dotnet}" build "$root/bench/csharp/Mpmc.Lean.Benchmarks.csproj" -c Release -warnaserror
"${DOTNET:-dotnet}" run --project "$root/bench/csharp/Mpmc.Lean.Benchmarks.csproj" -c Release --no-build
