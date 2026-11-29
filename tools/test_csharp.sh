#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Build the test-only native library and run the managed test suite.  All
# generated files stay under build-csharp/ or the ignored .csharp-anchor/
# directory.  The production package is exercised separately by
# tools/pack_csharp.sh / Mpmc.Lean.PackageConsumer.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="${MPMC_CSHARP_BUILD_DIR:-$root/build-csharp/native}"
anchor_dir="${MPMC_SHM_TEST_ANCHOR_DIR:-$root/.csharp-anchor}"
configuration="${CONFIGURATION:-Release}"
arch_flags="${MPMC_ARCH_FLAGS:-}"

if [[ "$(uname -s):$(uname -m)" == "Linux:aarch64" || "$(uname -s):$(uname -m)" == "Linux:arm64" ]]; then
  arch_flags="${arch_flags:--march=armv8.1-a+lse}"
fi

mkdir -p "$anchor_dir"
chmod 700 "$anchor_dir"

cmake_args=(
  -S "$root"
  -B "$build_dir"
  -DCMAKE_BUILD_TYPE=Release
  -DBUILD_SHARED_LIBS=ON
  -DMPMC_BUILD_TESTS=ON
  -DMPMC_BUILD_BENCH=OFF
  -DMPMC_INSTALL=OFF
)
if [[ -n "${CC:-}" ]]; then
  cmake_args+=("-DCMAKE_C_COMPILER=$CC")
fi
if [[ -n "${CXX:-}" ]]; then
  cmake_args+=("-DCMAKE_CXX_COMPILER=$CXX")
fi
cmake_args+=("-DCMAKE_C_FLAGS=${arch_flags:-}")

cmake "${cmake_args[@]}"
cmake --build "$build_dir" --target mpmc_testing -j "${MPMC_JOBS:-4}"

case "$(uname -s)" in
  Darwin) native_lib="$build_dir/libmpmc_testing.dylib" ;;
  Linux) native_lib="$build_dir/libmpmc_testing.so" ;;
  *)
    echo "unsupported host for C# tests: $(uname -s)" >&2
    exit 2
    ;;
esac

if [[ ! -f "$native_lib" ]]; then
  echo "native test library not found: $native_lib" >&2
  exit 1
fi

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
export MPMC_LIBRARY_PATH="$native_lib"
export MPMC_SHM_TEST_ANCHOR_DIR="$anchor_dir"

if [[ -z "${MPMC_EXPECT_ATOMIC_ABI:-}" ]]; then
  case "$(uname -s):$(uname -m)" in
    Darwin:arm64)
      if [[ "$arch_flags" == *"armv8-a"* && "$arch_flags" != *"armv8.1"* ]]; then
        MPMC_EXPECT_ATOMIC_ABI=8
      else
        MPMC_EXPECT_ATOMIC_ABI=4
      fi
      ;;
    Linux:x86_64|Linux:amd64) MPMC_EXPECT_ATOMIC_ABI=2 ;;
    Linux:aarch64|Linux:arm64)
      if [[ "$arch_flags" == *"armv8-a"* && "$arch_flags" != *"armv8.1"* ]]; then
        MPMC_EXPECT_ATOMIC_ABI=8
      else
        MPMC_EXPECT_ATOMIC_ABI=4
      fi
      ;;
  esac
fi
if [[ -n "${MPMC_EXPECT_ATOMIC_ABI:-}" ]]; then
  export MPMC_EXPECT_ATOMIC_ABI
fi

"${DOTNET:-dotnet}" build \
  "$root/bindings/dotnet/Mpmc.Lean.slnx" \
  -c "$configuration" \
  -p:MpmcCSharpTesting=true \
  -warnaserror

"${DOTNET:-dotnet}" format \
  "$root/bindings/dotnet/Mpmc.Lean.slnx" \
  --verify-no-changes \
  --no-restore

"${DOTNET:-dotnet}" build \
  "$root/bench/csharp/Mpmc.Lean.Benchmarks.csproj" \
  -c "$configuration" \
  -warnaserror

"${DOTNET:-dotnet}" format \
  "$root/bench/csharp/Mpmc.Lean.Benchmarks.csproj" \
  --verify-no-changes \
  --no-restore

export MPMC_HARNESS_DLL="$root/bindings/dotnet/Mpmc.Lean.ProcessHarness/bin/$configuration/net11.0/Mpmc.Lean.ProcessHarness.dll"

"${DOTNET:-dotnet}" test \
  "$root/bindings/dotnet/Mpmc.Lean.Tests/Mpmc.Lean.Tests.csproj" \
  -c "$configuration" \
  -p:MpmcCSharpTesting=true \
  --logger "console;verbosity=normal"
