#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Reproducible MpmcQueue benchmark over the per-operation SafeHandle lease.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
arch_flags="${MPMC_ARCH_FLAGS:-}"

bazel_args=()
if [[ -n "${MPMC_BAZEL_ARGS:-}" ]]; then
  read -r -a bazel_args <<<"$MPMC_BAZEL_ARGS"
fi
if [[ "$(uname -s):$(uname -m)" == "Linux:aarch64" || "$(uname -s):$(uname -m)" == "Linux:arm64" ]]; then
  if [[ -z "$arch_flags" && ${#bazel_args[@]} -eq 0 ]]; then
    arch_flags='-march=armv8.1-a+lse'
  fi
fi
if [[ -n "$arch_flags" ]]; then
  for flag in $arch_flags; do
    bazel_args+=("--copt=$flag")
  done
fi

cd "$root"
bazel build -c opt ${bazel_args[@]+"${bazel_args[@]}"} //bindings/c:mpmc_shared
native=""
while IFS= read -r file; do
  case "$file" in
    */libmpmc_shared.so | */libmpmc_shared.dylib) native="$root/$file" ;;
  esac
done < <(bazel cquery -c opt ${bazel_args[@]+"${bazel_args[@]}"} --output=files //bindings/c:mpmc_shared)
if [[ -z "$native" || ! -f "$native" ]]; then
  echo "benchmark native library missing" >&2
  exit 1
fi

export MPMC_LIBRARY_PATH="$native"
export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
"${DOTNET:-dotnet}" build "$root/bench/csharp/Mpmc.Lean.Benchmarks.csproj" -c Release -warnaserror
"${DOTNET:-dotnet}" run --project "$root/bench/csharp/Mpmc.Lean.Benchmarks.csproj" -c Release --no-build
