#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Build the production native asset, pack the current RID, restore that package
# in a clean consumer, and run it without a native-path override.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
version="$(sed -n 's:.*<Version>\([^<]*\)</Version>.*:\1:p' \
  "$root/bindings/dotnet/Mpmc.Lean/Mpmc.Lean.csproj" | head -1)"
if [[ -z "$version" ]]; then
  echo "could not read the Mpmc.Lean package version" >&2
  exit 1
fi

"$root/tools/pack_csharp.sh"

case "$(uname -s):$(uname -m)" in
  Darwin:arm64) rid="osx-arm64"; lib="libmpmc.dylib" ;;
  Linux:x86_64|Linux:amd64) rid="linux-x64"; lib="libmpmc.so" ;;
  Linux:aarch64|Linux:arm64) rid="linux-arm64"; lib="libmpmc.so" ;;
  *) echo "unsupported host: $(uname -s)/$(uname -m)" >&2; exit 2 ;;
esac

package_root="${MPMC_CSHARP_PACK_ROOT:-$root/build-csharp/package}"
package_dir="${MPMC_CSHARP_PACK_OUT:-$root/build-csharp/packages}"
native="$package_root/runtimes/$rid/native/$lib"
if [[ ! -f "$native" ]]; then
  echo "packaged native asset missing: $native" >&2
  exit 1
fi

if strings "$native" | grep -q 'MPMC_SHM_TEST'; then
  echo "production native asset contains test-hook strings" >&2
  exit 1
fi
if strings "$native" | grep -q 'MPMC_SHM_TEST_ANCHOR_DIR'; then
  echo "production native asset contains the anchor override" >&2
  exit 1
fi

if nm -gU "$native" >/dev/null 2>&1; then
  nm_cmd=(nm -gU "$native")
else
  nm_cmd=(nm -D --defined-only "$native")
fi
exports="$("${nm_cmd[@]}" | awk '{print $NF}' | sed 's/^_//' | grep '^mpmc_' | sort -u)"
required=(mpmc_create mpmc_destroy mpmc_push mpmc_pop   mpmc_shm_connect mpmc_shm_close mpmc_shm_remove mpmc_shm_recover   mpmc_shm_send mpmc_shm_try_reserve mpmc_shm_publish mpmc_shm_cancel   mpmc_shm_try_recv mpmc_shm_release mpmc_shm_capacity mpmc_shm_slot_size   mpmc_shm_generation mpmc_shm_kernel_abi mpmc_shm_kernel_abi64   mpmc_shm_atomic_abi mpmc_shm_strerror)
for symbol in "${required[@]}"; do
  if ! grep -qx "$symbol" <<<"$exports"; then
    echo "production native asset is missing export: $symbol" >&2
    exit 1
  fi
done
if [[ "$(wc -l <<<"$exports" | tr -d ' ')" != "21" ]]; then
  echo "production native asset has unexpected mpmc_* exports:" >&2
  echo "$exports" >&2
  exit 1
fi
if "${nm_cmd[@]}" | grep -q 'mpmc_shm_test_'; then
  echo "production native asset exports test hooks" >&2
  exit 1
fi

abi_probe="$package_root/abi-probe"
cat > "$abi_probe.c" <<'EOF'
#include <stdio.h>
#include "mpmc/shm.h"
int main(void) {
  printf("%u %llu\n", (unsigned)mpmc_shm_kernel_abi(),
         (unsigned long long)mpmc_shm_atomic_abi());
  return (mpmc_shm_kernel_abi() >> 28) == 1 ? 0 : 1;
}
EOF
probe_bin="$package_root/abi-probe.bin"
link_flags=()
if [[ "$(uname -s)" == "Darwin" ]]; then
  link_flags+=("-Wl,-rpath,$package_root/runtimes/$rid/native")
fi
"${CC:-cc}" -std=c11 -I"$root/include" "$abi_probe.c" \
  -L"$package_root/runtimes/$rid/native" "${link_flags[@]}" -lmpmc -o "$probe_bin"
if [[ "$(uname -s)" == "Darwin" ]]; then
  install_name_tool -change @rpath/libmpmc.1.dylib @rpath/libmpmc.dylib "$probe_bin"
fi
case "$rid" in
  linux-x64) expected_atomic=2 ;;
  *) expected_atomic=4 ;;
esac
abi_output="$(LD_LIBRARY_PATH="$package_root/runtimes/$rid/native" \
  DYLD_LIBRARY_PATH="$package_root/runtimes/$rid/native" "$probe_bin")"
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
rm -rf "$consumer"
mkdir -p "$consumer"
cat > "$consumer/NuGet.config" <<EOF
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

cat > "$consumer/Program.cs" <<'EOF'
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
    return received.IsDelivered && saw ? 0 : 1;
}
finally
{
    _ = ShmChannel.Remove(name);
}
EOF

unset MPMC_LIBRARY_PATH
"${DOTNET:-dotnet}" run --project "$consumer/package-consumer.csproj" -c Release
