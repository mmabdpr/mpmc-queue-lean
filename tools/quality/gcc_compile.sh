#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Compile the first-party C and C++ sources with a pinned GCC 13 image.
#
# The local quality gate used to be clang-only, so GCC-only diagnostics (an
# unguarded `#pragma clang` block, a format-truncation, a restrict overlap)
# only failed in the hosted GCC 13 build.  This lane runs GCC 13 locally with
# the hosted flags.  It approximates, but does not replace, that build: the
# image ships GCC 13.x while the hosted pin is 13.3.0, and this lane does not
# enable the Bazel strict warning set or run the Bazel link and test steps.
#
# The image is pinned by the immutable multi-arch index digest, and the runtime
# selects the host architecture from that index (amd64 or arm64).  A per-arch
# config digest (the image ID) is recorded from the same index, so an offline
# cache or a preloaded image is still verified.  After a pull, the resolved
# image's repo digest must contain the pinned index digest; the installed
# compiler must report GCC 13.x.  Compilation runs with `--network=none`, so
# the lane is offline-friendly once the image is cached.  Docker reports image
# IDs with a `sha256:` prefix, so the prefix is normalized; podman remains the
# default runtime.
#
# On aarch64, GCC 13 is not a supported compiler for the project's
# shared-memory atomics backend (atomics.h rejects it with #error) or for the
# ACLE `__yield()` pause helper used by the benchmarks (GCC does not declare
# it).  The internals unit-test TU textually includes src/mpmc_shm.c, so it is
# skipped on arm64 for the same atomics reason.  Those translation units are
# skipped on arm64 with a visible message and the hosted aarch64 build uses
# Clang; the hosted amd64 GCC 13 job compiles the full set, including
# test_shm_internals.c, and is the proof for that TU.  Every other TU compiles
# natively on both architectures.
#
# A host without a container runtime prints a visible skip and exits 77 (the
# hosted GCC 13 build remains the backstop).  A missing explicitly configured
# runtime, an unreachable engine, a changed image, or any compiler diagnostic
# is a hard failure.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"

# The container lanes share one podman/docker machine per host, so every lane
# takes the same host-wide flock before it touches the runtime.  The wrapper
# holds the lock on an inherited descriptor for the lane's lifetime and exits
# 75 (environment error) if a peer does not finish within the timeout.
if [[ ${MPMC_LANE_LOCK_HELD:-} != 1 ]]; then
  exec bash "$root/tools/quality/lane_lock.sh" --lane gcc_compile \
    --worktree "$root" -- bash "${BASH_SOURCE[0]}" "$@"
fi

gcc_image=docker.io/library/gcc:13
# Immutable multi-arch index digest for the reviewed image.  Pulling this
# reference lets the runtime select linux/amd64 or linux/arm64 for the host.
gcc_index_digest=sha256:923dc680fad02d5dd652b722bd0db26a616aa017d6674389bcaa6141c2e0e872
gcc_pull_ref=docker.io/library/gcc@$gcc_index_digest
gcc_version_major=13
skip_status=77

fail() {
  printf 'gcc_compile: %s\n' "$@" >&2
  exit 1
}

skip() {
  printf 'gcc_compile: %s\n' "$@" >&2
  printf '%s\n' \
    'gcc_compile: lane skipped because no container runtime is available;' \
    'gcc_compile: the hosted GCC 13 build job remains the backstop.' >&2
  exit "$skip_status"
}

normalize_arch() {
  case "$1" in
    x86_64 | amd64) printf 'amd64' ;;
    aarch64 | arm64) printf 'arm64' ;;
    *) printf '%s' "$1" ;;
  esac
}

# Per-arch content pins recorded from the same index.  The manifest digest is
# what podman reports as the image digest; the config digest is the image ID.
# linux/amd64: manifest sha256:00b150bb…, config sha256:6ceb33ee….
# linux/arm64: manifest sha256:d28c14fb…, config sha256:36b7496f….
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

# A local image is usable only when it is the host architecture and its config
# digest matches the per-arch pin.  This keeps a stale or moved tag from
# silently changing the compiler while still allowing fully offline runs.
select_local_image() {
  local ref=$1 expected id arch
  "$runtime" image inspect "$ref" >/dev/null 2>&1 || return 1
  arch=$(image_arch_of "$ref")
  if [[ $arch != "$host_arch" ]]; then
    printf 'gcc_compile: ignoring %s: image is %s, host is %s\n' "$ref" "$arch" "$host_arch" >&2
    return 1
  fi
  expected=$(config_id_for_arch "$arch") || return 1
  id=$(image_id_of "$ref")
  if [[ $id != "$expected" ]]; then
    printf 'gcc_compile: ignoring %s: config %s does not match the pinned index\n' \
      "$ref" "${id:-nothing}" >&2
    return 1
  fi
  return 0
}

image_ref=
pulled=0
if select_local_image "$gcc_pull_ref"; then
  image_ref=$gcc_pull_ref
elif select_local_image "$gcc_image"; then
  image_ref=$gcc_image
else
  printf 'gcc_compile: pulling %s\n' "$gcc_pull_ref"
  for attempt in 1 2 3 4 5; do
    if "$runtime" pull "$gcc_pull_ref"; then
      pulled=1
      break
    fi
    printf 'gcc_compile: pull attempt %d failed; retrying\n' "$attempt" >&2
    sleep $((attempt * 5))
  done
  if ((pulled == 0)); then
    fail "could not pull $gcc_pull_ref after 5 attempts"
  fi
  image_ref=$gcc_pull_ref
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

# After a pull the image must be traceable to the pinned index digest.  With a
# tag cache or a preloaded image, the runtime may record only the per-arch
# manifest digest (or no repo digest at all); the config pin above is then the
# content check.  Different engines expose the index or the per-arch manifest
# through RepoDigests and .Digest, so accept either pinned digest in either
# field; a moved tag still fails the config pin above.
repo_digests=$("$runtime" image inspect --format '{{join .RepoDigests "\n"}}' "$image_ref" 2>/dev/null || true)
image_digest=$("$runtime" image inspect --format '{{.Digest}}' "$image_ref" 2>/dev/null || true)
expected_manifest=$(manifest_id_for_arch "$image_arch") ||
  fail "no manifest pin for architecture $image_arch"
digest_ok=0
case $repo_digests in
  *"$gcc_index_digest"* | *"$expected_manifest"*) digest_ok=1 ;;
esac
case $image_digest in
  "$gcc_index_digest" | "$expected_manifest") digest_ok=1 ;;
esac
if ((pulled == 1)) && ((digest_ok == 0)); then
  fail "pulled image does not resolve to the pinned index $gcc_index_digest"
fi

version=$("$runtime" run --rm --pull=never "$image_ref" gcc -dumpfullversion)
case $version in
  "$gcc_version_major".*) ;;
  *) fail "gcc reported $version, expected $gcc_version_major.x" ;;
esac
if ((digest_ok == 1)); then
  printf 'gcc_compile: GCC %s on linux/%s (config sha256:%s, index %s)\n' \
    "$version" "$image_arch" "$image_id" "$gcc_index_digest"
else
  printf 'gcc_compile: GCC %s on linux/%s (config sha256:%s)\n' \
    "$version" "$image_arch" "$image_id"
fi

# Enumerate every tracked C and C++ source once.  Process substitution would
# hide a Git failure, and an incomplete list would silently narrow the lane.
listing=$(mktemp "${TMPDIR:-/tmp}/mpmc-gcc-compile.XXXXXX")
trap 'rm -f "$listing"' EXIT
if ! git ls-files -z -- '*.c' '*.cpp' >"$listing"; then
  fail 'git ls-files failed; refusing to compile a partial inventory'
fi

production=()
harnesses=()
testing_core=()
header_only=()
lse_gate=()
cxx17=()
cxx20_core=()
cxx20_bench=()
cxx20_reference=()
while IFS= read -r -d '' file; do
  case "$file" in
    verification/cbmc/*)
      # These files are CBMC proof harnesses, not compiled translation units:
      # they intentionally consume nondeterministic inputs and rely on
      # assertions, so they cannot build under -DNDEBUG.  tools/verify_cbmc.sh
      # owns them.
      continue
      ;;
    bindings/c/src/*.c)
      production+=("$file")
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
    bench/compare.cpp)
      # Analysis-only stub for the unvendored reference queue.
      cxx20_reference+=("$file")
      ;;
    bench/*.cpp)
      cxx20_bench+=("$file")
      ;;
    *.cpp)
      if grep -q 'shm_fluent' "$file" || grep -q '#include <span>' "$file"; then
        cxx20_core+=("$file")
      else
        cxx17+=("$file")
      fi
      ;;
    *)
      production+=("$file")
      ;;
  esac
done <"$listing"

require_listed() {
  local needle=$1 item
  shift
  for item in "$@"; do
    if [[ $item == "$needle" ]]; then
      return 0
    fi
  done
  fail "required source $needle is missing from the compile inventory"
}

if ((${#production[@]} == 0 || ${#harnesses[@]} == 0 ||
  ${#header_only[@]} == 0 || ${#lse_gate[@]} == 0 ||
  ${#cxx17[@]} == 0 || ${#cxx20_core[@]} == 0 ||
  ${#cxx20_bench[@]} == 0 || ${#cxx20_reference[@]} == 0)); then
  fail 'the tracked C/C++ inventory is incomplete'
fi
require_listed bindings/c/tests/test_header_only.c "${header_only[@]}"
require_listed bench/bench_header.c "${header_only[@]}"
require_listed bindings/c/tests/test_lse_gate.c "${lse_gate[@]}"
require_listed examples/cpp/01_job_queue.cpp "${cxx17[@]}"
require_listed bindings/cpp/tests/test_shm_fluent.cpp "${cxx20_core[@]}"
require_listed bench/bench.cpp "${cxx20_bench[@]}"
require_listed bench/compare.cpp "${cxx20_reference[@]}"

# Compile to objects in the container's /tmp.  -O2 is required for
# -Wformat-truncation and -D_FORTIFY_SOURCE, and `-c` is required for those
# middle-end warnings to run; a syntax-only pass would not see them.  -mcx16
# is an x86-64 flag: the hosted build selects it only for x86-64, so select it
# here only on amd64 and keep both architectures buildable.
platform_flags=(-pthread)
if [[ $image_arch == amd64 ]]; then
  platform_flags+=(-mcx16)
fi

run_tool() {
  local compiler=$1
  shift
  "$runtime" run --rm --pull=never \
    --network=none --security-opt label=disable \
    -v "$root:/src:ro" -w /tmp "$image_ref" "$compiler" -c \
    -Werror -Wall -Wextra -O2 -D_FORTIFY_SOURCE=1 -DNDEBUG "${platform_flags[@]}" "$@"
}

# GCC 13 is not a supported aarch64 compiler for two deliberately Clang-only
# pieces: the shared-memory atomics backend (atomics.h rejects GCC with
# #error) and the ACLE __yield() pause helper used by the benchmarks (GCC's
# arm_acle.h does not declare it).  The internals harness textually includes
# src/mpmc_shm.c, so it is skipped for the atomics reason.  Those translation
# units are skipped on arm64 with a visible message; the hosted amd64 GCC 13
# job compiles them and is the proof.  The hosted aarch64 build uses Clang, and
# the amd64 path compiles every TU.  Nothing else is skipped.
clang_only_on_arm64() {
  case "$1" in
    bindings/c/src/mpmc_shm.c | bindings/c/tests/test_lse_gate.c | \
      bindings/c/tests/test_shm_internals.c | bench/bench_header.c)
      return 0
      ;;
    bench/*.cpp)
      return 0
      ;;
  esac
  return 1
}

if [[ $image_arch == arm64 ]]; then
  printf '%s\n' \
    'gcc_compile: aarch64 GCC skips the Clang-only shared-memory atomics TUs' \
    'gcc_compile: (mpmc_shm.c, test_shm_internals.c, test_lse_gate.c) and the' \
    'gcc_compile: ACLE __yield() TUs (bench_header.c, bench/*.cpp); the hosted' \
    'gcc_compile: amd64 GCC 13 job compiles the full set and is the proof.'
fi

compiled_c=0
compiled_cxx=0
container_paths=()

# Build the argument list for one group, dropping the documented arm64 skips.
select_paths() {
  local file
  container_paths=()
  for file in "$@"; do
    if [[ $image_arch == arm64 ]] && clang_only_on_arm64 "$file"; then
      continue
    fi
    container_paths+=("/src/$file")
  done
}

select_paths "${production[@]}"
if ((${#container_paths[@]} == 0)); then
  fail 'no production C sources were selected'
fi
printf 'gcc_compile: production and consumers (%d C files)\n' "${#container_paths[@]}"
run_tool gcc -DMPMC_LINKED \
  -I/src/bindings/c/include -I/src/bindings/c/src "${container_paths[@]}"
compiled_c=$((compiled_c + ${#container_paths[@]}))

select_paths "${testing_core[@]}"
if ((${#container_paths[@]} == 0)); then
  fail 'no testing C sources were selected'
fi
printf 'gcc_compile: testing core (%d C files)\n' "${#container_paths[@]}"
run_tool gcc -DMPMC_LINKED -DMPMC_SHM_TESTING=1 \
  -I/src/bindings/c/include -I/src/bindings/c/src -I/src/bindings/c/test_support \
  "${container_paths[@]}"
compiled_c=$((compiled_c + ${#container_paths[@]}))

select_paths "${harnesses[@]}"
if ((${#container_paths[@]} == 0)); then
  fail 'no C test harnesses were selected'
fi
printf 'gcc_compile: test harnesses (%d C files)\n' "${#container_paths[@]}"
run_tool gcc -DMPMC_LINKED -DMPMC_SHM_TESTING=1 \
  -I/src/bindings/c/include -I/src/bindings/c/src -I/src/bindings/c/test_support \
  "${container_paths[@]}"
compiled_c=$((compiled_c + ${#container_paths[@]}))

select_paths "${header_only[@]}"
if ((${#container_paths[@]} == 0)); then
  fail 'no header-only C consumers were selected'
fi
printf 'gcc_compile: header-only consumers (%d C files)\n' "${#container_paths[@]}"
run_tool gcc -I/src/bindings/c/include -I/src/bindings/c/test_support \
  "${container_paths[@]}"
compiled_c=$((compiled_c + ${#container_paths[@]}))

select_paths "${lse_gate[@]}"
if ((${#container_paths[@]} == 0)); then
  if [[ $image_arch != arm64 ]]; then
    fail 'the LSE gate lost its source'
  fi
  printf 'gcc_compile: LSE gate skipped on aarch64 (Clang-only SHM atomics)\n'
else
  printf 'gcc_compile: LSE gate (%d C files)\n' "${#container_paths[@]}"
  run_tool gcc -DMPMC_TEST_LSE_UNAVAILABLE=1 -I/src/bindings/c/include \
    "${container_paths[@]}"
  compiled_c=$((compiled_c + ${#container_paths[@]}))
fi

cxx_common=(-I/src/bindings/c/include -I/src/bindings/cpp/include)

select_paths "${cxx17[@]}"
if ((${#container_paths[@]} == 0)); then
  fail 'no C++17 consumers were selected'
fi
printf 'gcc_compile: C++17 consumers and tests (%d files)\n' "${#container_paths[@]}"
run_tool g++ -std=c++17 "${cxx_common[@]}" "${container_paths[@]}"
compiled_cxx=$((compiled_cxx + ${#container_paths[@]}))

select_paths "${cxx20_core[@]}"
if ((${#container_paths[@]} == 0)); then
  fail 'no C++20 fluent consumers were selected'
fi
printf 'gcc_compile: C++20 fluent and span consumers (%d files)\n' "${#container_paths[@]}"
run_tool g++ -std=c++20 "${cxx_common[@]}" "${container_paths[@]}"
compiled_cxx=$((compiled_cxx + ${#container_paths[@]}))

select_paths "${cxx20_bench[@]}"
if ((${#container_paths[@]} == 0)); then
  if [[ $image_arch != arm64 ]]; then
    fail 'the C++20 benchmarks lost their sources'
  fi
  printf 'gcc_compile: C++20 benchmarks skipped on aarch64 (Clang-only ACLE __yield)\n'
else
  printf 'gcc_compile: C++20 benchmarks (%d files)\n' "${#container_paths[@]}"
  run_tool g++ -std=c++20 "${cxx_common[@]}" -I/src/bench/large_compare \
    "${container_paths[@]}"
  compiled_cxx=$((compiled_cxx + ${#container_paths[@]}))
fi

select_paths "${cxx20_reference[@]}"
if ((${#container_paths[@]} == 0)); then
  if [[ $image_arch != arm64 ]]; then
    fail 'the C++20 analysis-only reference lost its source'
  fi
  printf 'gcc_compile: C++20 analysis-only reference skipped on aarch64 (Clang-only ACLE __yield)\n'
else
  printf 'gcc_compile: C++20 analysis-only reference (%d files)\n' "${#container_paths[@]}"
  run_tool g++ -std=c++20 -DMPMC_REFERENCE_ANALYSIS_ONLY=1 "${cxx_common[@]}" \
    -I/src/bench/reference "${container_paths[@]}"
  compiled_cxx=$((compiled_cxx + ${#container_paths[@]}))
fi

if [[ $image_arch == arm64 ]]; then
  printf 'gcc_compile: %d C and %d C++ sources passed (aarch64 skips listed above)\n' \
    "$compiled_c" "$compiled_cxx"
else
  printf 'gcc_compile: %d C and %d C++ sources passed\n' "$compiled_c" "$compiled_cxx"
fi
