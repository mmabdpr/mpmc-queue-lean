#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Run the C# suite through Bazel, then check formatting and the scoped-span
# negative fixture with the .NET SDK.  The native test library is built by
# Bazel from the real translation units.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
configuration="${CONFIGURATION:-Release}"
arch_flags="${MPMC_ARCH_FLAGS:-}"

bazel_args=()
if [[ -n "${MPMC_BAZEL_ARGS:-}" ]]; then
  read -r -a bazel_args <<<"$MPMC_BAZEL_ARGS"
fi
if [[ "$configuration" == "Release" ]]; then
  bazel_args+=(-c opt)
else
  bazel_args+=(-c dbg)
fi
if [[ -n "$arch_flags" ]]; then
  for flag in $arch_flags; do
    bazel_args+=("--copt=$flag")
  done
fi

if [[ -z "${MPMC_EXPECT_ATOMIC_ABI:-}" ]]; then
  case "$(uname -s):$(uname -m)" in
    Darwin:arm64) MPMC_EXPECT_ATOMIC_ABI=4 ;;
    Linux:x86_64 | Linux:amd64) MPMC_EXPECT_ATOMIC_ABI=2 ;;
    Linux:aarch64 | Linux:arm64)
      if [[ "$arch_flags" == *"armv8.1"* ]]; then
        MPMC_EXPECT_ATOMIC_ABI=4
      else
        MPMC_EXPECT_ATOMIC_ABI=8
      fi
      ;;
  esac
fi

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1

cd "$root"
bazel test ${bazel_args[@]+"${bazel_args[@]}"} \
  --test_output=errors \
  --test_env=MPMC_EXPECT_ATOMIC_ABI="${MPMC_EXPECT_ATOMIC_ABI:-}" \
  //bindings/csharp:Mpmc.Lean.Tests

if [[ "${MPMC_CSHARP_STATIC_CHECKS:-1}" == 1 ]]; then
  "${DOTNET:-dotnet}" restore bindings/csharp/Mpmc.Lean.slnx >/dev/null
  "${DOTNET:-dotnet}" format bindings/csharp/Mpmc.Lean.slnx \
    --verify-no-changes --no-restore
  "$root/tools/test_csharp_negative.sh"
fi
