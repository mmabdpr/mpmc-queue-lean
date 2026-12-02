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
  Darwin:arm64)
    rid="osx-arm64"
    lib="libmpmc.dylib"
    ;;
  Linux:x86_64 | Linux:amd64)
    rid="linux-x64"
    lib="libmpmc.so"
    ;;
  Linux:aarch64 | Linux:arm64)
    rid="linux-arm64"
    lib="libmpmc.so"
    ;;
  *)
    echo "unsupported host for package build: $(uname -s)/$(uname -m)" >&2; exit 2
    ;;
esac

bazel_args=()
if [[ -n "${MPMC_BAZEL_ARGS:-}" ]]; then
  read -r -a bazel_args <<<"$MPMC_BAZEL_ARGS"
fi
if [[ "$rid" == "linux-arm64" ]]; then
  arm64_backend_selected=0
  scan_args=(${bazel_args[@]+"${bazel_args[@]}"})
  for ((i = 0; i < ${#scan_args[@]}; ++i)); do
    arg="${scan_args[$i]}"
    case "$arg" in
      --config=arm64-lse | --config=arm64-baseline | --copt=-march=armv8*)
        arm64_backend_selected=1
        ;;
      --config | --copt)
        next="${scan_args[$((i + 1))]:-}"
        case "$arg:$next" in
          --config:arm64-lse | --config:arm64-baseline | --copt:-march=armv8*)
            arm64_backend_selected=1
            ;;
        esac
        ;;
    esac
  done
  if [[ "$arm64_backend_selected" == "0" ]]; then
    bazel_args+=(--config=arm64-lse)
  fi
fi

version="$(sed -n 's:.*<Version>\([^<]*\)</Version>.*:\1:p' \
  "$root/bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj" | head -1)"
if [[ -z "$version" ]]; then
  echo "pack: could not read the Mpmc.Lean package version" >&2
  exit 1
fi

cd "$root"
bazel build -c opt ${bazel_args[@]+"${bazel_args[@]}"} //bindings/c:mpmc_shared //bindings/csharp:Mpmc.Lean
native=""
while IFS= read -r file; do
  case "$file" in
    */libmpmc_shared.so | */libmpmc_shared.dylib) native="$root/$file" ;;
  esac
done < <(bazel cquery -c opt ${bazel_args[@]+"${bazel_args[@]}"} --output=files //bindings/c:mpmc_shared)

if [[ -z "$native" || ! -f "$native" ]]; then
  echo "pack: could not find the Bazel shared library" >&2
  exit 1
fi

managed=""
managed_xml=""
while IFS= read -r file; do
  case "$file" in
    */Mpmc.Lean.dll) managed="$root/$file" ;;
    */Mpmc.Lean.xml) managed_xml="$root/$file" ;;
  esac
done < <(bazel cquery -c opt ${bazel_args[@]+"${bazel_args[@]}"} --output=files //bindings/csharp:Mpmc.Lean)

if [[ -z "$managed" || ! -f "$managed" ]]; then
  echo "pack: could not find the Bazel-built Mpmc.Lean.dll" >&2
  exit 1
fi

mkdir -p "$pack_root/runtimes/$rid/native" "$out_dir"
rm -f "$pack_root/runtimes/$rid/native/$lib"
cp -L "$native" "$pack_root/runtimes/$rid/native/$lib"

export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
"${DOTNET:-dotnet}" pack \
  "$root/bindings/csharp/Mpmc.Lean.Package/Mpmc.Lean.Package.csproj" \
  -c Release \
  -p:MpmcManagedDll="$managed" \
  -p:MpmcManagedXml="$managed_xml" \
  -p:MpmcPackageVersion="$version" \
  -p:MpmcNativeRoot="$pack_root" \
  -o "$out_dir"

echo "package written under $out_dir"
