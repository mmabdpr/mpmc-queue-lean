#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Run clang-tidy 18 over the first-party C/C++ translation units with the
# Linux header model inside a pinned container image.
#
# The hosted `C/C++ static analysis` job runs tools/clang_tidy.py on Linux.  A
# local gate that only analyzes Darwin can miss diagnostics that exist only
# against glibc headers (`misc-include-cleaner` for statfs/fstatfs, the
# `insecureAPI.DeprecatedOrUnsafeBufferHandling` analyzer on memset/memcpy,
# `bugprone-not-null-terminated-result`, magic numbers).  This lane runs the
# same reviewed `.clang-tidy` profiles and the same include-cleaner baseline
# against a real Linux glibc/libstdc++ header model.
#
# The image is the multi-arch `gcc:13` image already pinned by
# tools/quality/gcc_compile.sh.  It is not a compiler here: it supplies the
# Debian glibc 2.36 headers and the libstdc++ headers that a Linux clang-tidy
# run needs, and its digest is verified before use.  The clang-tidy binary is
# the official LLVM 18.1.8 Linux release archive whose SHA-256 the Quality
# workflow pins; it is downloaded once into a content-addressed cache, checked
# against that digest on every run, and mounted read-only.  Everything runs
# with `--network=none`.
#
# The translation units and flags mirror tools/quality/gcc_compile.sh and the
# explicit profiles in tools/clang_tidy.py: production C, the testing core,
# C harnesses, header-only consumers, the LSE gate, C++17/C++20 groups, the
# public header profiles, and the CBMC harnesses.  Every tracked C/C++ source
# must be classified; an unclassified file or an empty group is a hard
# failure.
#
# Two kinds of pass run.  The full `.clang-tidy` profile pass uses the
# `gcc:13` image's Debian glibc 2.36 header model and fails on any diagnostic.
# The audit pass copies the first-party tree, removes every
# `misc-include-cleaner` NOLINT, runs only that check, and requires the result
# to equal the reviewed LINUX_INCLUDE_CLEANER_ALLOWLIST imported from
# tools/clang_tidy.py.
#
# The audit runs twice: once against the same Debian model and once against
# the hosted `C/C++ static analysis` runner's Ubuntu 24.04 glibc 2.39 headers.
# libc versions move standard macros between headers: `AT_HWCAP` lives in
# `<elf.h>` from glibc 2.37, while on 2.36 it arrived through the private
# `<bits/auxv.h>` that `<sys/auxv.h>` pulled in, so a provider that is
# invisible on the Debian model is a diagnostic on the runner.  The Ubuntu
# model is prepared once on the host from the exact pinned `libc6-dev` and
# `linux-libc-dev` packages, verified by SHA-256 and package version, and
# mounted read-only.  Only the audit is duplicated, not the full profile: the
# audit is the drift class and duplicating it costs one include-cleaner parse
# per translation unit instead of a second full-profile run.
#
# A new diagnostic, a stale entry, unparsable output, a lost job, or a model
# that cannot be prepared fails closed.  A host without a container runtime
# prints a visible skip and exits 77 (the hosted Linux job remains the
# backstop).  A missing explicitly configured runtime, an unreachable engine,
# a changed image, an unreviewed clang-tidy version, a changed header package,
# or any diagnostic is a hard failure.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"

# The container lanes share one podman/docker machine per host, so every lane
# takes the same host-wide flock before it touches the runtime.  The wrapper
# holds the lock on an inherited descriptor for the lane's lifetime and exits
# 75 (environment error) if a peer does not finish within the timeout.
if [[ ${MPMC_LANE_LOCK_HELD:-} != 1 ]]; then
  exec bash "$root/tools/quality/lane_lock.sh" --lane linux_clang_tidy \
    --worktree "$root" -- bash "${BASH_SOURCE[0]}" "$@"
fi

# shellcheck source=tools/quality/toolchains.env
source tools/quality/toolchains.env

# shellcheck disable=SC2153  # defined by tools/quality/toolchains.env
clang_tidy_version=$CLANG_TIDY_VERSION
skip_status=77

# The gcc:13 pins are intentionally identical to tools/quality/gcc_compile.sh:
# both lanes run the same reviewed image.  Update both lanes together.
image=docker.io/library/gcc:13
image_index_digest=sha256:923dc680fad02d5dd652b722bd0db26a616aa017d6674389bcaa6141c2e0e872
image_pull_ref=docker.io/library/gcc@$image_index_digest
image_version_major=13

# The hosted `C/C++ static analysis` job runs on Ubuntu 24.04 (glibc 2.39),
# so the include-cleaner audit is also checked against those exact headers.
# The two source packages are pinned by version and SHA-256 for each host
# architecture; Launchpad keeps every published package version, so the URL is
# immutable.  The amd64 packages come from the primary archive and the arm64
# packages from ports, both through launchpad.net.  The model is extracted
# once into the content-addressed cache and mounted read-only for the run.
ubuntu_glibc_version=2.39-0ubuntu8.13
ubuntu_kernel_version=6.8.0-90.91
ubuntu_model_mount=/opt/ubuntu-24.04
ubuntu_package_url=https://launchpad.net/ubuntu/+archive/primary/+files

ubuntu_libc6_dev_sha_for_arch() {
  case "$1" in
    amd64) printf '%s' '130349d4f3ac508d349fcd822aa7b27516c27d21996e6fd1c448bc36741c2a49' ;;
    arm64) printf '%s' '36fa41ee151b706365f87075c58a531d80dded104d453d1c4d1d759a2ccbf667' ;;
    *) return 1 ;;
  esac
}

ubuntu_linux_libc_dev_sha_for_arch() {
  case "$1" in
    amd64) printf '%s' '78ff166228204268ef886fe2e2ddfb4ba10251f3e680e4e22a6e80f69df6073b' ;;
    arm64) printf '%s' 'dcc6710d700b125e311f415093a056dbfa6eeeeafe797dba6ef0f454cbe983e9' ;;
    *) return 1 ;;
  esac
}

llvm_amd64_asset=clang+llvm-18.1.8-x86_64-linux-gnu-ubuntu-18.04.tar.xz
llvm_amd64_sha=54ec30358afcc9fb8aa74307db3046f5187f9fb89fb37064cdde906e062ebf36
llvm_arm64_asset=clang+llvm-18.1.8-aarch64-linux-gnu.tar.xz
llvm_arm64_sha=dcaa1bebbfbb86953fdfbdc7f938800229f75ad26c5c9375ef242edad737d999
llvm_release_url=https://github.com/llvm/llvm-project/releases/download/llvmorg-18.1.8

# The x86_64 LLVM archive is linked against Ubuntu 18.04's ncurses5 ABI.  The
# exact jammy libtinfo5 package supplies libtinfo.so.5; it is extracted next to
# the archive and mounted for the x86_64 run only.
libtinfo_deb=libtinfo5_6.3-2ubuntu0.3_amd64.deb
libtinfo_sha=4df4288404108f1a156d014e8764a064e977e34e6d44931ab60451694c03c90d
libtinfo_url=https://snapshot.ubuntu.com/ubuntu/20260902T000000Z/pool/universe/n/ncurses/$libtinfo_deb

cache=${MPMC_QUALITY_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/mpmc-quality}

fail() {
  printf 'linux_clang_tidy: %s\n' "$@" >&2
  exit 1
}

skip() {
  printf 'linux_clang_tidy: %s\n' "$@" >&2
  printf '%s\n' \
    'linux_clang_tidy: lane skipped because no container runtime is available;' \
    'linux_clang_tidy: the hosted Linux C/C++ static analysis job remains the' \
    'linux_clang_tidy: backstop.  Install podman to run it locally.' >&2
  exit "$skip_status"
}

normalize_arch() {
  case "$1" in
    x86_64 | amd64) printf 'amd64' ;;
    aarch64 | arm64) printf 'arm64' ;;
    *) printf '%s' "$1" ;;
  esac
}

# Per-arch content pins from the same multi-arch index.  The manifest digest is
# what podman reports for an architecture-specific image; the config digest is
# the image ID.
manifest_id_for_arch() {
  case "$1" in
    amd64) printf '%s' 'sha256:00b150bbefd0ec28549738358c0515bf3f672fd4f1da9284e9a9bdd00b356665' ;;
    arm64) printf '%s' 'sha256:d28c14fba5b34152012168e38496c5e90be77b3c76192a6fb3ee0f385895fe14' ;;
    *) return 1 ;;
  esac
}

config_id_for_arch() {
  case "$1" in
    amd64) printf '%s' '6ceb33eee1c88efe5f4bc53ee71cc80e7e3026e8c336cb016e4a726b263ed7a6' ;;
    arm64) printf '%s' '36b7496f6791b0a2822c691f065b9c49886fc6d564186c8890ea3f6b2529a783' ;;
    *) return 1 ;;
  esac
}

runtime=${MPMC_CONTAINER_RUNTIME:-}
if [[ -n $runtime ]]; then
  if ! command -v "$runtime" >/dev/null 2>&1; then
    fail "MPMC_CONTAINER_RUNTIME=$runtime is not an executable; fix the value or unset it to use podman"
  fi
elif command -v podman >/dev/null 2>&1; then
  runtime=podman
else
  skip 'podman was not found (install it, or set MPMC_CONTAINER_RUNTIME to a container runtime)'
fi

if ! "$runtime" info >/dev/null 2>&1; then
  fail "'$runtime info' failed; start the container engine first (for example 'podman machine start')"
fi

image_id_of() {
  local ref=$1 id
  id=$("$runtime" image inspect --format '{{.Id}}' "$ref" 2>/dev/null || true)
  printf '%s' "${id#sha256:}"
}

image_arch_of() {
  local ref=$1 arch
  arch=$("$runtime" image inspect --format '{{.Architecture}}' "$ref" 2>/dev/null || true)
  normalize_arch "$arch"
}

host_arch=$(normalize_arch "$(uname -m)")
expected_config=$(config_id_for_arch "$host_arch") ||
  fail "unsupported host architecture $host_arch; the lane supports amd64 and arm64"

select_local_image() {
  local ref=$1 expected id arch
  "$runtime" image inspect "$ref" >/dev/null 2>&1 || return 1
  arch=$(image_arch_of "$ref")
  if [[ $arch != "$host_arch" ]]; then
    printf 'linux_clang_tidy: ignoring %s: image is %s, host is %s\n' \
      "$ref" "$arch" "$host_arch" >&2
    return 1
  fi
  expected=$(config_id_for_arch "$arch") || return 1
  id=$(image_id_of "$ref")
  if [[ $id != "$expected" ]]; then
    printf 'linux_clang_tidy: ignoring %s: config %s does not match the pinned index\n' \
      "$ref" "${id:-nothing}" >&2
    return 1
  fi
  return 0
}

image_ref=
pulled=0
if select_local_image "$image_pull_ref"; then
  image_ref=$image_pull_ref
elif select_local_image "$image"; then
  image_ref=$image
else
  printf 'linux_clang_tidy: pulling %s\n' "$image_pull_ref"
  for attempt in 1 2 3 4 5; do
    if "$runtime" pull "$image_pull_ref"; then
      pulled=1
      break
    fi
    printf 'linux_clang_tidy: pull attempt %d failed; retrying\n' "$attempt" >&2
    sleep $((attempt * 5))
  done
  if ((pulled == 0)); then
    fail "could not pull $image_pull_ref after 5 attempts"
  fi
  image_ref=$image_pull_ref
fi

image_arch=$(image_arch_of "$image_ref")
if [[ $image_arch != "$host_arch" ]]; then
  fail "resolved image is $image_arch, host is $host_arch"
fi
expected_config=$(config_id_for_arch "$image_arch") ||
  fail "no config pin for architecture $image_arch"
image_id=$(image_id_of "$image_ref")
if [[ $image_id != "$expected_config" ]]; then
  fail "$image_ref resolved to config ${image_id:-nothing}, expected $expected_config; review the image and update the pin"
fi

repo_digests=$("$runtime" image inspect --format '{{join .RepoDigests "\n"}}' "$image_ref" 2>/dev/null || true)
image_digest=$("$runtime" image inspect --format '{{.Digest}}' "$image_ref" 2>/dev/null || true)
expected_manifest=$(manifest_id_for_arch "$image_arch") ||
  fail "no manifest pin for architecture $image_arch"
digest_ok=0
case $repo_digests in
  *"$image_index_digest"* | *"$expected_manifest"*) digest_ok=1 ;;
esac
case $image_digest in
  "$image_index_digest" | "$expected_manifest") digest_ok=1 ;;
esac
if ((pulled == 1)) && ((digest_ok == 0)); then
  fail "pulled image does not resolve to the pinned index $image_index_digest"
fi

# Verify the image still carries the Linux header model this lane relies on.
# shellcheck disable=SC2016  # the $(...) runs inside the pinned container
image_check=$("$runtime" run --rm --pull=never --network=none "$image_ref" sh -c \
  'gcc -dumpfullversion; gcc -dumpmachine; test -d "/usr/local/lib/gcc/$(gcc -dumpmachine)/$(gcc -dumpfullversion)"; test -f /usr/include/stdio.h; test -f /usr/include/sys/types.h; printf headers-ok')
image_version=$(printf '%s\n' "$image_check" | sed -n '1p')
gcc_triple=$(printf '%s\n' "$image_check" | sed -n '2p')
case $image_version in
  "$image_version_major".*) ;;
  *) fail "image gcc reported $image_version, expected $image_version_major.x" ;;
esac
if [[ -z $gcc_triple ]]; then
  fail 'the pinned image did not report a GCC target triple'
fi
case $image_check in
  *headers-ok) ;;
  *) fail 'the pinned image is missing the Linux C header model' ;;
esac
# Point clang at the image's GCC 13.5 installation so libstdc++ 13 headers
# (including <format>) are selected instead of the older distro libstdc++.
gcc_install=/usr/local/lib/gcc/$gcc_triple/$image_version

sha256_of() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

fetch_pinned() {
  local url=$1 destination=$2 expected=$3 actual attempt
  if [[ -f $destination ]]; then
    actual=$(sha256_of "$destination")
    if [[ $actual != "$expected" ]]; then
      fail "cached $destination has SHA-256 $actual, expected $expected; remove it and rerun"
    fi
    return 0
  fi
  mkdir -p "$(dirname -- "$destination")"
  for attempt in 1 2 3 4 5; do
    if curl -fL --connect-timeout 20 --retry 5 --retry-delay 5 \
      --retry-all-errors --retry-max-time 600 \
      -o "$destination.part" "$url"; then
      actual=$(sha256_of "$destination.part")
      if [[ $actual != "$expected" ]]; then
        rm -f "$destination.part"
        fail "downloaded $url has SHA-256 $actual, expected $expected"
      fi
      mv "$destination.part" "$destination"
      return 0
    fi
    rm -f "$destination.part"
    printf 'linux_clang_tidy: download attempt %d failed; retrying\n' "$attempt" >&2
    sleep $((attempt * 5))
  done
  fail "could not download $url after 5 attempts"
}

# Read the package metadata from the pinned .deb.  dpkg-deb lives in the
# analysis image, so the host needs no dpkg; the pinned package is hashed by
# fetch_pinned before this runs.
package_metadata() {
  local deb=$1
  "$runtime" run --rm --pull=never --network=none --security-opt label=disable \
    -v "$deb:/package.deb:ro" "$image_ref" \
    sh -c 'set -e; dpkg-deb -f /package.deb Package; dpkg-deb -f /package.deb Version; dpkg-deb -f /package.deb Depends 2>/dev/null || true'
}

# Unpack the .deb inside the image and stream the tree to the host, so the
# cache is owned by the invoking user even with a rootful runtime.  The image
# only writes to its own temporary directory.
extract_package() {
  local deb=$1 destination=$2
  # shellcheck disable=SC2016  # the $(...) and $root run inside the container
  "$runtime" run --rm --pull=never --network=none --security-opt label=disable \
    -v "$deb:/package.deb:ro" "$image_ref" \
    sh -c 'set -e; root=$(mktemp -d); trap "rm -rf \"$root\"" EXIT; dpkg-deb -x /package.deb "$root"; tar -C "$root" -cf - .' |
    tar -C "$destination" -xf - ||
    fail "could not extract $deb"
}

# Verify the extracted model on every run.  The directory name carries the
# pinned versions and the marker records them; content probes prove the tree
# is glibc 2.39 (not a partially written or swapped tree).  The source .deb
# digests are verified on the fetch/unpack path, not here.
verify_ubuntu_model() {
  local dir=$1 marker
  if [[ ! -f $dir/.mpmc-model ]]; then
    fail "the Ubuntu header model at $dir has no version marker; remove it and rerun"
  fi
  marker=$(cat "$dir/.mpmc-model")
  if [[ $marker != "libc6-dev=$ubuntu_glibc_version linux-libc-dev=$ubuntu_kernel_version" ]]; then
    fail "the Ubuntu header model at $dir is marked '$marker', expected libc6-dev=$ubuntu_glibc_version linux-libc-dev=$ubuntu_kernel_version"
  fi
  if [[ ! -f $dir/usr/include/stdio.h || ! -f $dir/usr/include/elf.h ]]; then
    fail "the Ubuntu header model at $dir is missing its libc headers"
  fi
  if ! grep -Eq '^[[:space:]]*#define[[:space:]]+__GLIBC__[[:space:]]+2$' \
    "$dir/usr/include/features.h"; then
    fail "the Ubuntu header model at $dir does not declare glibc 2.x"
  fi
  if ! grep -Eq '^[[:space:]]*#define[[:space:]]+__GLIBC_MINOR__[[:space:]]+39$' \
    "$dir/usr/include/features.h"; then
    fail "the Ubuntu header model at $dir is not glibc 2.39"
  fi
  if ! grep -Eq 'AT_HWCAP([^A-Za-z0-9_]|$)' "$dir/usr/include/elf.h"; then
    fail "the Ubuntu header model at $dir does not provide AT_HWCAP from <elf.h>"
  fi
  if [[ ! -d $dir/usr/include/$gcc_triple/bits ]]; then
    fail "the Ubuntu header model at $dir is missing the $gcc_triple headers"
  fi
}

prepare_ubuntu_model() {
  local dir=$1 work package version sha url deb metadata meta_package
  local meta_version meta_depends spec
  if [[ -d $dir ]]; then
    verify_ubuntu_model "$dir"
    return 0
  fi
  work=$dir.extract
  rm -rf "$work"
  mkdir -p "$work"
  for spec in "libc6-dev:$ubuntu_glibc_version" "linux-libc-dev:$ubuntu_kernel_version"; do
    package=${spec%%:*}
    version=${spec#*:}
    case $package in
      libc6-dev) sha=$(ubuntu_libc6_dev_sha_for_arch "$host_arch") || sha= ;;
      linux-libc-dev) sha=$(ubuntu_linux_libc_dev_sha_for_arch "$host_arch") || sha= ;;
      *) fail "no Ubuntu package pin for $package" ;;
    esac
    if [[ -z $sha ]]; then
      fail "no Ubuntu $package digest pin for $host_arch"
    fi
    url=$ubuntu_package_url/${package}_${version}_${host_arch}.deb
    deb=$cache/${package}_${version}_${host_arch}.deb
    fetch_pinned "$url" "$deb" "$sha"
    if ! metadata=$(package_metadata "$deb"); then
      fail "could not read the pinned $package package metadata"
    fi
    meta_package=$(printf '%s\n' "$metadata" | sed -n 1p)
    meta_version=$(printf '%s\n' "$metadata" | sed -n 2p)
    meta_depends=$(printf '%s\n' "$metadata" | sed -n 3p)
    if [[ $meta_package != "$package" ]]; then
      fail "$deb reports package '$meta_package', expected $package"
    fi
    if [[ $meta_version != "$version" ]]; then
      fail "$deb reports version '$meta_version', expected $version"
    fi
    if [[ $package == libc6-dev ]]; then
      case $meta_depends in
        *"libc6 (= $version)"*) ;;
        *) fail "$deb does not require libc6 (= $version), got '$meta_depends'" ;;
      esac
    fi
    extract_package "$deb" "$work" || fail "could not extract $deb"
  done
  printf 'libc6-dev=%s linux-libc-dev=%s\n' \
    "$ubuntu_glibc_version" "$ubuntu_kernel_version" >"$work/.mpmc-model"
  verify_ubuntu_model "$work"
  rm -rf "$dir"
  mv "$work" "$dir"
  verify_ubuntu_model "$dir"
}

ubuntu_model=$cache/ubuntu-24.04-glibc-$ubuntu_glibc_version-linux-$ubuntu_kernel_version-$host_arch
prepare_ubuntu_model "$ubuntu_model"
printf 'linux_clang_tidy: Ubuntu 24.04 glibc %s header model ready (%s)\n' \
  "$ubuntu_glibc_version" "$ubuntu_model"

case $host_arch in
  amd64)
    llvm_asset=$llvm_amd64_asset
    llvm_sha=$llvm_amd64_sha
    ;;
  arm64)
    llvm_asset=$llvm_arm64_asset
    llvm_sha=$llvm_arm64_sha
    ;;
  *)
    fail "no LLVM archive pin for $host_arch"
    ;;
esac

llvm_dir=$cache/llvm-$clang_tidy_version-$host_arch
if [[ ! -x $llvm_dir/bin/clang-tidy ]] ||
  [[ ! -f $llvm_dir/lib/clang/18/include/stddef.h ]]; then
  archive=$cache/$llvm_asset
  fetch_pinned "$llvm_release_url/$llvm_asset" "$archive" "$llvm_sha"
  extract_dir=$llvm_dir.extract
  rm -rf "$extract_dir"
  mkdir -p "$extract_dir"
  top=${llvm_asset%.tar.xz}
  # Only the binary and its resource headers are mounted.  The official
  # clang-tidy binary is statically linked against LLVM, so the 7 GiB
  # development tree is unnecessary.
  tar -xJf "$archive" -C "$extract_dir" --strip-components=1 \
    "$top/bin/clang-tidy" "$top/lib/clang"
  rm -rf "$llvm_dir"
  mv "$extract_dir" "$llvm_dir"
fi
if [[ ! -x $llvm_dir/bin/clang-tidy ]]; then
  fail "clang-tidy is missing from $llvm_dir"
fi

libtinfo_mount=()
libtinfo_env=()
if [[ $host_arch == amd64 ]]; then
  libtinfo_dir=$cache/libtinfo5-$libtinfo_sha
  if [[ ! -e $libtinfo_dir/lib/x86_64-linux-gnu/libtinfo.so.5 ]]; then
    deb=$cache/$libtinfo_deb
    fetch_pinned "$libtinfo_url" "$deb" "$libtinfo_sha"
    extract_deb=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-libtinfo.XXXXXX")
    (
      cd "$extract_deb"
      ar x "$deb"
    )
    data_member=
    for member in "$extract_deb"/data.tar.*; do
      if [[ -e $member ]]; then
        data_member=${member##*/}
        break
      fi
    done
    if [[ -z $data_member ]]; then
      fail 'the pinned libtinfo5 package has no data.tar member'
    fi
    rm -rf "$libtinfo_dir"
    mkdir -p "$libtinfo_dir"
    case $data_member in
      *.zst)
        if ! command -v zstd >/dev/null 2>&1; then
          fail "zstd is required to extract $data_member; install zstd and rerun"
        fi
        zstd -d -c "$extract_deb/$data_member" |
          tar -xf - -C "$libtinfo_dir" ./lib/x86_64-linux-gnu ||
          fail "could not extract $data_member"
        ;;
      *.xz)
        tar -xJf "$extract_deb/$data_member" -C "$libtinfo_dir" ./lib/x86_64-linux-gnu || fail "could not extract $data_member"
        ;;
      *)
        fail "unsupported libtinfo5 data member $data_member"
        ;;
    esac
    rm -rf "$extract_deb"
  fi
  libtinfo_mount=(-v "$libtinfo_dir/lib/x86_64-linux-gnu:/opt/libtinfo5:ro")
  libtinfo_env=(--env LD_LIBRARY_PATH=/opt/libtinfo5)
fi

container=(
  "$runtime" run --rm --pull=never --network=none --security-opt label=disable
  -v "$llvm_dir:/opt/llvm:ro"
  "${libtinfo_mount[@]}"
  "${libtinfo_env[@]}"
)

installed_version=$("${container[@]}" "$image_ref" /opt/llvm/bin/clang-tidy --version 2>&1) ||
  fail 'could not run the pinned clang-tidy binary in the Linux image'
require_version clang-tidy "$clang_tidy_version" "$installed_version"
if ((digest_ok == 1)); then
  printf 'linux_clang_tidy: clang-tidy %s on linux/%s (gcc image config sha256:%s, index %s)\n' \
    "$clang_tidy_version" "$image_arch" "$image_id" "$image_index_digest"
else
  printf 'linux_clang_tidy: clang-tidy %s on linux/%s (gcc image config sha256:%s)\n' \
    "$clang_tidy_version" "$image_arch" "$image_id"
fi

listing=$(mktemp "${TMPDIR:-/tmp}/mpmc-linux-clang-tidy.XXXXXX")
workdir=$(mktemp -d "$cache/lane.XXXXXX")
audit_copy=
cleanup() {
  rm -f "$listing"
  rm -rf "$workdir"
  if [[ -n $audit_copy ]]; then
    rm -rf "$audit_copy"
  fi
}
trap cleanup EXIT

if ! git ls-files -z -- '*.c' '*.cpp' '*.cc' '*.cxx' >"$listing"; then
  fail 'git ls-files failed; refusing to analyze a partial inventory'
fi

production_c=()
testing_core=()
harnesses=()
header_only=()
lse_gate=()
examples_c=()
consumer_c=()
verification_c=()
cxx17=()
cxx20=()
cxx20_bench=()
cxx20_reference=()
unclassified=()
while IFS= read -r -d '' file; do
  case "$file" in
    verification/cbmc/*)
      # CBMC proof harnesses are analyzed through their explicit profiles
      # below; they are not Bazel compile actions.
      continue
      ;;
    bindings/c/src/*.c)
      production_c+=("$file")
      testing_core+=("$file")
      ;;
    bindings/c/tests/test_header_only.c | bench/bench_header.c)
      header_only+=("$file")
      ;;
    bindings/c/tests/test_lse_gate.c)
      lse_gate+=("$file")
      ;;
    bindings/c/tests/*.c)
      harnesses+=("$file")
      ;;
    examples/c/*.c)
      examples_c+=("$file")
      ;;
    tests/consumer/*.c)
      consumer_c+=("$file")
      ;;
    verification/*.c)
      verification_c+=("$file")
      ;;
    bench/compare.cpp)
      cxx20_reference+=("$file")
      ;;
    bench/*.cpp)
      cxx20_bench+=("$file")
      ;;
    bindings/cpp/tests/*.cpp | examples/*.cpp | tests/consumer/*.cpp)
      if grep -q 'shm_fluent' "$file" || grep -q '#include <span>' "$file"; then
        cxx20+=("$file")
      else
        cxx17+=("$file")
      fi
      ;;
    *)
      unclassified+=("$file")
      ;;
  esac
done <"$listing"

if ((${#unclassified[@]} != 0)); then
  for file in "${unclassified[@]}"; do
    printf 'linux_clang_tidy: unclassified source %s\n' "$file" >&2
  done
  fail 'add every tracked C/C++ source to the lane inventory'
fi
if ((${#production_c[@]} == 0 || ${#harnesses[@]} == 0 ||
  ${#header_only[@]} == 0 || ${#lse_gate[@]} == 0 ||
  ${#cxx17[@]} == 0 || ${#cxx20[@]} == 0 ||
  ${#cxx20_bench[@]} == 0 || ${#cxx20_reference[@]} == 0)); then
  fail 'the tracked C/C++ inventory is incomplete'
fi

mkdir -p "$workdir/jobs/main" "$workdir/jobs/audit" \
  "$workdir/jobs/audit-ubuntu" "$workdir/out/main" "$workdir/out/audit" \
  "$workdir/out/audit-ubuntu"

if ! python3 tools/quality/linux_clang_tidy_audit.py --line-filter \
  >"$workdir/line-filter.json"; then
  fail 'could not generate the first-party line filter'
fi
line_filter=$(cat "$workdir/line-filter.json")
if [[ -z $line_filter ]]; then
  fail 'the first-party line filter is empty'
fi

job_count=0
shell_quote() {
  case $1 in
    *"'"*) fail "argument contains a single quote: $1" ;;
  esac
  printf "'%s'" "$1"
}

# Write one main-pass and two audit-pass job scripts.  The main pass uses the
# reviewed profile selected exactly like tools/clang_tidy.py; both audit passes
# use the root profile with only misc-include-cleaner enabled, and the second
# adds the pinned Ubuntu 24.04 include dirs for the hosted runner's model.
add_job() {
  local main_config=$1 source=$2
  local label=$3
  shift 3
  local name quoted=()
  job_count=$((job_count + 1))
  name=$(printf '%03d' "$job_count")
  local flag
  for flag in "$@"; do
    quoted+=("$(shell_quote "$flag")")
  done
  {
    printf '#!/bin/sh\n'
    printf 'log=%s\n' "$(shell_quote "/work/out/main/$name.log")"
    printf 'rc=%s\n' "$(shell_quote "/work/out/main/$name.rc")"
    # shellcheck disable=SC2016  # emit a literal command for the job script
    printf '/opt/llvm/bin/clang-tidy %s %s --quiet %s -- %s >"$log" 2>&1\n' \
      "$(shell_quote "--config-file=$main_config")" \
      "$(shell_quote "--line-filter=$line_filter")" \
      "$(shell_quote "$source")" "${quoted[*]}"
    # shellcheck disable=SC2016  # emit a literal command for the job script
    printf 'printf %%s "$?" >"$rc"\n'
  } >"$workdir/jobs/main/$name.sh"
  {
    printf '#!/bin/sh\n'
    printf 'log=%s\n' "$(shell_quote "/work/out/audit/$name.log")"
    printf 'rc=%s\n' "$(shell_quote "/work/out/audit/$name.rc")"
    # shellcheck disable=SC2016  # emit a literal command for the job script
    printf '/opt/llvm/bin/clang-tidy %s %s --quiet %s -- %s >"$log" 2>&1\n' \
      "$(shell_quote '--config-file=/repo/.clang-tidy')" \
      "$(shell_quote '--checks=-*,misc-include-cleaner')" \
      "$(shell_quote "$source")" "${quoted[*]}"
    # shellcheck disable=SC2016  # emit a literal command for the job script
    printf 'printf %%s "$?" >"$rc"\n'
  } >"$workdir/jobs/audit/$name.sh"
  local ubuntu_quoted=() ubuntu_flag
  for ubuntu_flag in "${ubuntu_audit_flags[@]}"; do
    ubuntu_quoted+=("$(shell_quote "$ubuntu_flag")")
  done
  {
    printf '#!/bin/sh\n'
    printf 'log=%s\n' "$(shell_quote "/work/out/audit-ubuntu/$name.log")"
    printf 'rc=%s\n' "$(shell_quote "/work/out/audit-ubuntu/$name.rc")"
    # shellcheck disable=SC2016  # emit a literal command for the job script
    printf '/opt/llvm/bin/clang-tidy %s %s --quiet %s -- %s %s >"$log" 2>&1\n' \
      "$(shell_quote '--config-file=/repo/.clang-tidy')" \
      "$(shell_quote '--checks=-*,misc-include-cleaner')" \
      "$(shell_quote "$source")" "${quoted[*]}" "${ubuntu_quoted[*]}"
    # shellcheck disable=SC2016  # emit a literal command for the job script
    printf 'printf %%s "$?" >"$rc"\n'
  } >"$workdir/jobs/audit-ubuntu/$name.sh"
  printf '%s\n' "$label" >"$workdir/jobs/main/$name.label"
}

# Flags that mirror the Bazel `-c opt` compile actions.  Explicit profiles
# (public headers and CBMC harnesses) use only their reviewed profile flags, as
# tools/clang_tidy.py does; adding -DNDEBUG there would compile out the
# assertions those harnesses exist to check.
bazel_flags=(
  -D_FORTIFY_SOURCE=1
  -fstack-protector
  -fno-omit-frame-pointer
  -g0
  -O2
  -DNDEBUG
  -Wall
  -Wextra
  -Wpedantic
  -Wthread-safety
  -Wself-assign
  -iquote /src
)
platform_flags=()
if [[ $image_arch == amd64 ]]; then
  platform_flags+=(-mcx16)
fi
toolchain_flags=("--gcc-install-dir=$gcc_install")
# The include-cleaner audit's second model shadows the image's Debian glibc
# headers with the pinned Ubuntu 24.04 headers.  `-isystem` paths precede the
# compiler's default system include dirs, so every glibc header resolves to
# the hosted runner's version while the gcc image still supplies libstdc++.
ubuntu_audit_flags=(
  -isystem "$ubuntu_model_mount/usr/include"
  -isystem "$ubuntu_model_mount/usr/include/$gcc_triple"
)

c_include=(-I/src/bindings/c/include)
c_src=(-I/src/bindings/c/src)
c_test=(-I/src/bindings/c/test_support)
cpp_include=(-I/src/bindings/cpp/include)
linked=(-DMPMC_LINKED)
testing=(-DMPMC_LINKED -DMPMC_SHM_TESTING=1)

config_for() {
  case "$1" in
    bindings/c/tests/* | bindings/cpp/tests/* | bench/* | examples/* | tests/consumer/*)
      printf '%s' /src/tools/quality/clang-tidy-tests.yaml
      ;;
    *) printf '%s' /src/.clang-tidy ;;
  esac
}

add_source() {
  local source=$1
  shift
  add_job "$(config_for "$source")" "/src/$source" "$source" \
    "${bazel_flags[@]}" "${platform_flags[@]}" "${toolchain_flags[@]}" "$@"
}

for file in "${production_c[@]}"; do
  add_source "$file" "${linked[@]}" "${c_include[@]}"
done
printf 'linux_clang_tidy: production C (%d files)\n' "${#production_c[@]}"

for file in "${testing_core[@]}"; do
  add_source "$file" "${testing[@]}" "${c_include[@]}" "${c_src[@]}" "${c_test[@]}"
done
printf 'linux_clang_tidy: testing core (%d files)\n' "${#testing_core[@]}"

for file in "${harnesses[@]}"; do
  add_source "$file" "${testing[@]}" "${c_include[@]}" "${c_src[@]}" "${c_test[@]}"
done
printf 'linux_clang_tidy: test harnesses (%d files)\n' "${#harnesses[@]}"

for file in "${header_only[@]}"; do
  add_source "$file" "${c_include[@]}" "${c_test[@]}"
done
printf 'linux_clang_tidy: header-only consumers (%d files)\n' "${#header_only[@]}"

for file in "${lse_gate[@]}"; do
  add_source "$file" -DMPMC_TEST_LSE_UNAVAILABLE=1 "${c_include[@]}"
done
printf 'linux_clang_tidy: LSE gate (%d files)\n' "${#lse_gate[@]}"

for file in "${examples_c[@]}" "${consumer_c[@]}"; do
  add_source "$file" "${linked[@]}" "${c_include[@]}" "${c_src[@]}"
done
printf 'linux_clang_tidy: C examples and consumers (%d files)\n' \
  "$((${#examples_c[@]} + ${#consumer_c[@]}))"

for file in "${verification_c[@]}"; do
  add_source "$file" "${linked[@]}" "${c_include[@]}" "${c_src[@]}"
done
printf 'linux_clang_tidy: verification C (%d files)\n' "${#verification_c[@]}"

for file in "${cxx17[@]}"; do
  add_source "$file" -std=c++17 "${linked[@]}" "${c_include[@]}" "${cpp_include[@]}"
done
printf 'linux_clang_tidy: C++17 consumers and tests (%d files)\n' "${#cxx17[@]}"

for file in "${cxx20[@]}"; do
  add_source "$file" -std=c++20 "${linked[@]}" "${c_include[@]}" "${cpp_include[@]}"
done
printf 'linux_clang_tidy: C++20 fluent and span consumers (%d files)\n' \
  "${#cxx20[@]}"

for file in "${cxx20_bench[@]}"; do
  add_source "$file" -std=c++20 "${linked[@]}" "${c_include[@]}" "${cpp_include[@]}" \
    -I/src/bench/large_compare
done
printf 'linux_clang_tidy: C++20 benchmarks (%d files)\n' "${#cxx20_bench[@]}"

for file in "${cxx20_reference[@]}"; do
  add_source "$file" -std=c++20 "${linked[@]}" -DMPMC_REFERENCE_ANALYSIS_ONLY=1 \
    "${c_include[@]}" "${cpp_include[@]}" -I/src/bench/reference
done
printf 'linux_clang_tidy: C++20 analysis-only reference (%d files)\n' \
  "${#cxx20_reference[@]}"

# Public header-only translation units.  Bazel has no compile action that
# carries a header, so tools/clang_tidy.py analyzes each through an explicit
# profile; do the same here.
add_job /src/.clang-tidy /src/bindings/c/include/mpmc.h bindings/c/include/mpmc.h \
  "${platform_flags[@]}" "${toolchain_flags[@]}" -x c-header -std=c11 \
  "${c_include[@]}"
add_job /src/.clang-tidy /src/bindings/c/include/mpmc.h 'bindings/c/include/mpmc.h (C++)' \
  "${platform_flags[@]}" "${toolchain_flags[@]}" -x c++-header -std=c++17 \
  "${c_include[@]}"
add_job /src/.clang-tidy /src/bindings/cpp/include/mpmc/shm.hpp \
  bindings/cpp/include/mpmc/shm.hpp \
  "${platform_flags[@]}" "${toolchain_flags[@]}" -x c++-header -std=c++17 \
  "${c_include[@]}" "${cpp_include[@]}"
add_job /src/.clang-tidy /src/bindings/cpp/include/mpmc/shm_fluent.hpp \
  bindings/cpp/include/mpmc/shm_fluent.hpp \
  "${platform_flags[@]}" "${toolchain_flags[@]}" -x c++-header -std=c++20 \
  "${c_include[@]}" "${cpp_include[@]}"
printf 'linux_clang_tidy: public header profiles (4 files)\n'

# CBMC source-level harnesses, with the same flags as tools/verify_cbmc.sh and
# the EXPLICIT_PROFILES table in tools/clang_tidy.py.
cbmc_common=("${platform_flags[@]}" "${toolchain_flags[@]}" -std=c11 "${c_include[@]}" "${c_src[@]}")
add_job /src/.clang-tidy /src/verification/cbmc/queue_bytes.c \
  verification/cbmc/queue_bytes.c "${cbmc_common[@]}"
add_job /src/.clang-tidy /src/verification/cbmc/shm_layout.c \
  verification/cbmc/shm_layout.c "${cbmc_common[@]}" "${c_test[@]}" -DMPMC_SHM_TESTING=1
add_job /src/.clang-tidy /src/verification/cbmc/shm_name.c \
  verification/cbmc/shm_name.c "${cbmc_common[@]}" "${c_test[@]}" -DMPMC_SHM_TESTING=1
add_job /src/.clang-tidy /src/verification/cbmc/queue_init.c \
  verification/cbmc/queue_init.c "${cbmc_common[@]}" -DMPMC_CBMC=1 -D__CPROVER__=1 \
  '-D__CPROVER_assume(x)=((void)(x))'
add_job /src/.clang-tidy /src/verification/cbmc/kernel_fifo.c \
  verification/cbmc/kernel_fifo.c "${cbmc_common[@]}" -DMPMC_CBMC=1 -D__CPROVER__=1
printf 'linux_clang_tidy: CBMC harness profiles (5 files)\n'

if ((job_count == 0)); then
  fail 'no translation units were selected'
fi

jobs=${MPMC_TIDY_JOBS:-}
if [[ -z $jobs ]]; then
  jobs=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || printf '2')
fi
if ! [[ $jobs =~ ^[1-9][0-9]*$ ]]; then
  fail "MPMC_TIDY_JOBS must be a positive integer, got '$jobs'"
fi
if ((jobs > 8)); then
  jobs=8
fi

cat >"$workdir/run.sh" <<'EOF'
#!/bin/sh
set -u
find "$1" -type f -name '*.sh' -print0 |
  xargs -0 -P "$MPMC_TIDY_JOBS" -n 1 sh
EOF
printf '%d translation units per pass, %d parallel jobs\n' "$job_count" "$jobs"

check_jobs() {
  local pass=$1 expected=$2 directory actual
  directory=$workdir/out/$pass
  actual=$(find "$directory" -type f -name '*.rc' | wc -l | tr -d ' ')
  if [[ $actual != "$expected" ]]; then
    fail "$pass pass produced $actual exit statuses, expected $expected"
  fi
}

printf 'linux_clang_tidy: running the full profile\n'
"${container[@]}" -v "$root:/src:ro" -v "$workdir:/work" \
  -w /src --env "MPMC_TIDY_JOBS=$jobs" "$image_ref" sh /work/run.sh /work/jobs/main ||
  fail 'the Linux clang-tidy full-profile pass failed to run'
check_jobs main "$job_count"

failed=0
while IFS= read -r rc_file; do
  returncode=$(cat "$rc_file")
  if [[ $returncode != 0 ]]; then
    failed=1
    name=$(basename -- "$rc_file" .rc)
    label=$(cat "$workdir/jobs/main/$name.label")
    printf 'linux_clang_tidy: %s (exit %s)\n' "$label" "$returncode" >&2
    cat "$workdir/out/main/$name.log" >&2
  fi
done < <(find "$workdir/out/main" -type f -name '*.rc' | LC_ALL=C sort)
if ((failed == 1)); then
  fail 'the Linux clang-tidy full-profile pass reported findings'
fi
printf 'linux_clang_tidy: full profile passed (%d translation units)\n' "$job_count"

audit_copy=$(mktemp -d "$cache/audit.XXXXXX")
if ! python3 tools/quality/linux_clang_tidy_audit.py --prepare "$audit_copy"; then
  fail 'could not build the annotation-stripped include-cleaner audit copy'
fi

printf 'linux_clang_tidy: running the include-cleaner audit\n'
"${container[@]}" -v "$audit_copy:/src:ro" -v "$root:/repo:ro" \
  -v "$workdir:/work" -w /src --env "MPMC_TIDY_JOBS=$jobs" "$image_ref" \
  sh /work/run.sh /work/jobs/audit ||
  fail 'the Linux clang-tidy include-cleaner pass failed to run'
check_jobs audit "$job_count"

if ! python3 tools/quality/linux_clang_tidy_audit.py --check "$workdir/out/audit" \
  --copy-root /src --tool-version "$clang_tidy_version"; then
  fail 'the include-cleaner audit does not match the reviewed Linux baseline'
fi

printf 'linux_clang_tidy: running the include-cleaner audit against the Ubuntu 24.04 glibc %s header model\n' \
  "$ubuntu_glibc_version"
"${container[@]}" -v "$ubuntu_model:$ubuntu_model_mount:ro" \
  -v "$audit_copy:/src:ro" -v "$root:/repo:ro" -v "$workdir:/work" -w /src \
  --env "MPMC_TIDY_JOBS=$jobs" "$image_ref" \
  sh /work/run.sh /work/jobs/audit-ubuntu ||
  fail 'the Ubuntu 24.04 include-cleaner pass failed to run'
check_jobs audit-ubuntu "$job_count"

if ! python3 tools/quality/linux_clang_tidy_audit.py --check \
  "$workdir/out/audit-ubuntu" --copy-root /src \
  --tool-version "$clang_tidy_version"; then
  fail 'the include-cleaner audit does not match the reviewed Linux baseline on the Ubuntu 24.04 header model'
fi

printf 'linux_clang_tidy: %d translation units passed the full profile and the include-cleaner audit on the Debian glibc 2.36 and Ubuntu glibc %s header models\n' \
  "$job_count" "$ubuntu_glibc_version"
