#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Build the production native asset, pack the current RID, restore that package
# in a clean consumer, and run it without a native-path override.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
version="$(sed -n 's:.*<Version>\([^<]*\)</Version>.*:\1:p' \
  "$root/bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj" | head -1)"
if [[ -z "$version" ]]; then
  echo "could not read the Mpmc.Lean package version" >&2
  exit 1
fi

"$root/tools/pack_csharp.sh"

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
    echo "unsupported host: $(uname -s)/$(uname -m)" >&2; exit 2
    ;;
esac

package_root="${MPMC_CSHARP_PACK_ROOT:-$root/build-csharp/package}"
package_dir="${MPMC_CSHARP_PACK_OUT:-$root/build-csharp/packages}"
native="$package_root/runtimes/$rid/native/$lib"
if [[ ! -f "$native" ]]; then
  echo "packaged native asset missing: $native" >&2
  exit 1
fi

strings_output="$(strings "$native")"
if grep -q 'MPMC_SHM_TEST' <<<"$strings_output"; then
  echo "production native asset contains test-hook strings" >&2
  exit 1
fi
if grep -q 'MPMC_SHM_TEST_ANCHOR_DIR' <<<"$strings_output"; then
  echo "production native asset contains the anchor override" >&2
  exit 1
fi

package_file="$package_dir/Mpmc.Lean.$version.nupkg"
if [[ ! -f "$package_file" ]]; then
  echo "packed managed package missing: $package_file" >&2
  exit 1
fi
managed_dll="$(mktemp "${TMPDIR:-/tmp}/mpmc-managed.XXXXXX")"
trap 'rm -f "$managed_dll"' EXIT
unzip -p "$package_file" lib/net11.0/Mpmc.Lean.dll >"$managed_dll"
managed_strings="$(strings "$managed_dll")"
if grep -Eq 'SessionTestHooks|TestStateChanged|Mpmc\.Lean\.Tests|MPMC_CSHARP_TESTING' <<<"$managed_strings"; then
  echo "production managed asset contains test-only symbols" >&2
  exit 1
fi

if nm -gU "$native" >/dev/null 2>&1; then
  nm_cmd=(nm -gU "$native")
else
  nm_cmd=(nm -D --defined-only "$native")
fi
exports="$("${nm_cmd[@]}" | awk '{print $NF}' | sed 's/^_//' | grep '^mpmc_' | sort -u)"
required=(mpmc_create mpmc_destroy mpmc_push mpmc_pop mpmc_shm_connect mpmc_shm_close mpmc_shm_remove mpmc_shm_recover mpmc_shm_send mpmc_shm_try_reserve mpmc_shm_publish mpmc_shm_cancel mpmc_shm_try_recv mpmc_shm_release mpmc_shm_requeue mpmc_shm_capacity mpmc_shm_slot_size mpmc_shm_generation mpmc_shm_fork_epoch mpmc_shm_remove_if_generation mpmc_shm_atomic_backend_class mpmc_shm_kernel_abi mpmc_shm_kernel_abi64 mpmc_shm_atomic_abi mpmc_shm_strerror)
for symbol in "${required[@]}"; do
  if ! grep -qx "$symbol" <<<"$exports"; then
    echo "production native asset is missing export: $symbol" >&2
    exit 1
  fi
done
if [[ "$(wc -l <<<"$exports" | tr -d ' ')" != "${#required[@]}" ]]; then
  echo "production native asset has unexpected mpmc_* exports:" >&2
  echo "$exports" >&2
  exit 1
fi
if grep -q '^mpmc_shm_test_' <<<"$exports"; then
  echo "production native asset exports test hooks" >&2
  exit 1
fi

abi_probe="$package_root/abi-probe"
cat >"$abi_probe.c" <<'EOF'
#include <dlfcn.h>
#include <stdio.h>

typedef unsigned int (*abi32_fn)(void);
typedef unsigned long long (*abi64_fn)(void);

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: abi-probe <libmpmc>\n");
    return 2;
  }
  void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (library == NULL) {
    fprintf(stderr, "dlopen failed: %s\n", dlerror());
    return 2;
  }
  abi32_fn kernel = (abi32_fn)dlsym(library, "mpmc_shm_kernel_abi");
  abi64_fn atomic = (abi64_fn)dlsym(library, "mpmc_shm_atomic_abi");
  if (kernel == NULL || atomic == NULL) {
    fprintf(stderr, "required ABI symbols are missing\n");
    return 2;
  }
  unsigned int k = kernel();
  printf("%u %llu\n", k, atomic());
  return (k >> 28) == 1 ? 0 : 1;
}
EOF
probe_bin="$package_root/abi-probe.bin"
link_flags=()
if [[ "$(uname -s)" == "Linux" ]]; then
  link_flags+=("-ldl")
fi
"${CC:-cc}" -std=c11 "$abi_probe.c" ${link_flags[@]+"${link_flags[@]}"} -o "$probe_bin"
case "$rid" in
  linux-x64) expected_atomic=2 ;;
  *) expected_atomic=4 ;;
esac
abi_output="$("$probe_bin" "$native")"
if [[ "$abi_output" != *" $expected_atomic" ]]; then
  echo "unexpected native ABI probe output: $abi_output (expected atomic $expected_atomic)" >&2
  exit 1
fi
echo "native ABI: $abi_output"

if [[ "$(uname -s)" == "Linux" ]]; then
  if command -v objdump >/dev/null 2>&1; then
    glibc_floor="$(objdump -T "$native" | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1 || true)"
    echo "native glibc floor: ${glibc_floor:-unknown}"
  fi
  ldd "$native"
fi

consumer="$root/build-csharp/package-consumer"
nuget_cache="$root/build-csharp/nuget-packages/package-smoke"
rm -rf "$consumer" "$nuget_cache"
mkdir -p "$consumer" "$nuget_cache"
export NUGET_PACKAGES="$nuget_cache"
cat >"$consumer/NuGet.config" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<configuration>
  <packageSources>
    <clear />
    <add key="local" value="$package_dir" />
  </packageSources>
</configuration>
EOF

"${DOTNET:-dotnet}" new console \
  --framework net11.0 \
  --output "$consumer" \
  --force >/dev/null
"${DOTNET:-dotnet}" add "$consumer/package-consumer.csproj" package Mpmc.Lean \
  --version "$version" \
  --source "$package_dir" >/dev/null

cat >"$consumer/Program.cs" <<'EOF'
using Mpmc.Lean;

string name = $"package-smoke-{Environment.ProcessId}-{Guid.NewGuid():N}";
try
{
    using var channel = ShmChannel.Connect(name, new ShmOptions(8, 32, ShmPeers.SameUid));
    if (!channel.TrySend("package-smoke"u8).IsPublished)
    {
        return 1;
    }
    bool saw = false;
    var received = channel.TryReceive(
        0,
        (int _, ReadOnlySpan<byte> payload) => saw = payload.SequenceEqual("package-smoke"u8));
    if (!received.IsDelivered || !saw)
    {
        return 1;
    }
    if (!channel.TrySend("fluent"u8).IsPublished)
    {
        return 2;
    }
    var drained = channel.Consume()
        .Take(1)
        .TryForEach(static payload =>
            payload.Size == 6 ? ShmFlow.Continue : ShmFlow.Stop);
    return drained.Status == ShmDrainStatus.Completed &&
           drained.Receives == 1 && drained.Releases == 1
        ? 0
        : 3;
}
finally
{
    _ = ShmChannel.Remove(name);
}
EOF

unset MPMC_LIBRARY_PATH
"${DOTNET:-dotnet}" run --project "$consumer/package-consumer.csproj" -c Release
