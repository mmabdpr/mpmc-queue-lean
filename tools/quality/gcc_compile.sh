#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Compile the first-party C and C++ sources with a pinned GCC 13 image.
#
# The local quality gate used to be clang-only, so GCC-only diagnostics (an
# unguarded `#pragma clang` block, a format-truncation, a restrict overlap)
# only failed in the hosted GCC 13 build.  This lane runs GCC 13 locally with
# the hosted flags.  It approximates, but does not replace, that build: the
# image ships GCC 13.5.0 while the hosted pin is 13.3.0, and this lane does not
# enable the Bazel strict warning set or run the Bazel link and test steps.
#
# The image is pinned by digest and by content.  The `gcc:13` tag only locates
# a cached image; a missing image is pulled by immutable digest, so a moved tag
# cannot change the compiler.  The pulled image must still match GCC_IMAGE_ID,
# and the installed compiler version is checked before use.  Compilation runs
# with `--network=none`, so the lane is offline-friendly once the image is
# cached.  Docker reports image IDs with a `sha256:` prefix, so the prefix is
# normalized; podman remains the default runtime.
#
# A host without a container runtime prints a visible skip and exits 77 (the
# hosted GCC 13 build remains the backstop).  A missing explicitly configured
# runtime, an unreachable engine, a changed image, or any compiler diagnostic
# is a hard failure.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"

gcc_image=docker.io/library/gcc:13
# Immutable multi-arch index digest for the reviewed image.  The linux/amd64
# manifest inside is sha256:00b150bbefd0ec28549738358c0515bf3f672fd4f1da9284e9a9bdd00b356665
# and its config digest is gcc_image_id.
gcc_pull_digest=docker.io/library/gcc@sha256:923dc680fad02d5dd652b722bd0db26a616aa017d6674389bcaa6141c2e0e872
gcc_image_id=6ceb33eee1c88efe5f4bc53ee71cc80e7e3026e8c336cb016e4a726b263ed7a6
gcc_version=13.5.0
# The reviewed image is linux/amd64.  Pin the platform so an arm64 host cannot
# substitute a different image for the same tag.
gcc_platform=linux/amd64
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

image_id=$(image_id_of "$gcc_image")
if [[ $image_id != "$gcc_image_id" ]]; then
  image_id=$(image_id_of "$gcc_pull_digest")
fi
if [[ $image_id != "$gcc_image_id" ]]; then
  printf 'gcc_compile: pulling %s (%s)\n' "$gcc_pull_digest" "$gcc_platform"
  pulled=0
  for attempt in 1 2 3 4 5; do
    if "$runtime" pull --platform "$gcc_platform" "$gcc_pull_digest"; then
      pulled=1
      break
    fi
    printf 'gcc_compile: pull attempt %d failed; retrying\n' "$attempt" >&2
    sleep $((attempt * 5))
  done
  if ((pulled == 0)); then
    fail "could not pull $gcc_pull_digest after 5 attempts"
  fi
  image_id=$(image_id_of "$gcc_pull_digest")
  if [[ $image_id != "$gcc_image_id" ]]; then
    image_id=$(image_id_of "$gcc_image")
  fi
fi
if [[ $image_id != "$gcc_image_id" ]]; then
  fail "$gcc_image resolved to ${image_id:-nothing}, expected $gcc_image_id; review the image and update the pin"
fi

version=$("$runtime" run --rm --pull=never --platform "$gcc_platform" \
  "$gcc_image_id" gcc -dumpfullversion)
if [[ $version != "$gcc_version" ]]; then
  fail "gcc reported $version, expected $gcc_version"
fi
printf 'gcc_compile: GCC %s from sha256:%s\n' "$version" "$gcc_image_id"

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
c_sources=0
cxx_sources=0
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
  case "$file" in
    *.cpp) cxx_sources=$((cxx_sources + 1)) ;;
    *) c_sources=$((c_sources + 1)) ;;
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
# middle-end warnings to run; a syntax-only pass would not see them.
run_tool() {
  local compiler=$1
  shift
  "$runtime" run --rm --pull=never --platform "$gcc_platform" \
    --network=none --security-opt label=disable \
    -v "$root:/src:ro" -w /tmp "$gcc_image_id" "$compiler" -c \
    -Werror -Wall -Wextra -O2 -D_FORTIFY_SOURCE=1 -DNDEBUG -pthread -mcx16 "$@"
}

container_paths=()
for file in "${production[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: production and consumers (%d C files)\n' "${#production[@]}"
run_tool gcc -DMPMC_LINKED \
  -I/src/bindings/c/include -I/src/bindings/c/src "${container_paths[@]}"

container_paths=()
for file in "${testing_core[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: testing core (%d C files)\n' "${#testing_core[@]}"
run_tool gcc -DMPMC_LINKED -DMPMC_SHM_TESTING=1 \
  -I/src/bindings/c/include -I/src/bindings/c/src -I/src/bindings/c/test_support \
  "${container_paths[@]}"

container_paths=()
for file in "${harnesses[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: test harnesses (%d C files)\n' "${#harnesses[@]}"
run_tool gcc -DMPMC_LINKED -DMPMC_SHM_TESTING=1 \
  -I/src/bindings/c/include -I/src/bindings/c/src -I/src/bindings/c/test_support \
  "${container_paths[@]}"

container_paths=()
for file in "${header_only[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: header-only consumers (%d C files)\n' "${#header_only[@]}"
run_tool gcc -I/src/bindings/c/include -I/src/bindings/c/test_support \
  "${container_paths[@]}"

container_paths=()
for file in "${lse_gate[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: LSE gate (%d C files)\n' "${#lse_gate[@]}"
run_tool gcc -DMPMC_TEST_LSE_UNAVAILABLE=1 -I/src/bindings/c/include \
  "${container_paths[@]}"

cxx_common=(-I/src/bindings/c/include -I/src/bindings/cpp/include)

container_paths=()
for file in "${cxx17[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: C++17 consumers and tests (%d files)\n' "${#cxx17[@]}"
run_tool g++ -std=c++17 "${cxx_common[@]}" "${container_paths[@]}"

container_paths=()
for file in "${cxx20_core[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: C++20 fluent and span consumers (%d files)\n' "${#cxx20_core[@]}"
run_tool g++ -std=c++20 "${cxx_common[@]}" "${container_paths[@]}"

container_paths=()
for file in "${cxx20_bench[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: C++20 benchmarks (%d files)\n' "${#cxx20_bench[@]}"
run_tool g++ -std=c++20 "${cxx_common[@]}" -I/src/bench/large_compare \
  "${container_paths[@]}"

container_paths=()
for file in "${cxx20_reference[@]}"; do
  container_paths+=("/src/$file")
done
printf 'gcc_compile: C++20 analysis-only reference (%d files)\n' "${#cxx20_reference[@]}"
run_tool g++ -std=c++20 -DMPMC_REFERENCE_ANALYSIS_ONLY=1 "${cxx_common[@]}" \
  -I/src/bench/reference "${container_paths[@]}"

printf 'gcc_compile: %d C and %d C++ sources passed\n' "$c_sources" "$cxx_sources"
