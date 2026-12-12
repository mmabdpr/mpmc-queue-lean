#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Build and EXECUTE the C and C++ test targets on linux/amd64 in a pinned
# GCC 13 image.
#
# The other Linux lanes compile (`tools/quality/gcc_compile.sh`) and analyze
# (`tools/quality/linux_clang_tidy.sh`) the first-party sources but never run
# a test binary, so a test can pass on the Darwin host and fail on the hosted
# Linux jobs.  This lane closes that gap: it links each unit-test target the
# way its Bazel target selects its sources and defines, then runs every
# executable case and fails on the first non-zero exit.
#
# The test translation units compile with the hosted compiler surface: the
# strict warning set that bindings/c/copts.bzl enables behind
# `--define=mpmc_strict_warnings=1`, including `-Wshadow` and `-Wundef`.  A
# local that shadows a file-scope typedef is therefore a hard error here, as
# it is in the hosted `C/C++ Linux x86_64 GCC 13` job.  Every tracked test
# translation unit under `bindings/c/tests` and `bindings/cpp/tests` must
# appear in the case table, whatever its first-party extension (`.c`, `.cc`,
# `.cpp`, `.cxx`); a new, renamed, or untracked test source fails the lane
# instead of silently escaping the warnings.  The host derives that inventory
# with `git ls-files`, so this lane needs a Git checkout.  The arm64-only LSE
# gate is the one named exception, with an architecture-specific reason.
#
# The image is pinned by the immutable multi-arch index digest and the
# per-architecture manifest and config digests, exactly as the GCC compile
# lane pins them.  The lane targets linux/amd64.  On an amd64 host the runtime
# selects that architecture from the index itself.  On an arm64 host the lane
# pulls the pinned amd64 per-arch manifest (still no `--platform`) and proves
# the emulated execution by requiring `uname -m` = `x86_64` before any case
# runs.  When the host architecture differs and the runtime cannot start the
# pinned image at all because no target-architecture emulation is installed
# (an exec-format or platform-mismatch error), the lane prints a loud, named
# `SKIP (77)`; the hosted `Quality (source and config, Linux x86_64)` job is
# then the proof that the tests execute on linux/amd64.  That skip never falls
# back to running the host architecture.  A probe that starts but reports an
# unexpected `uname -m`, a missing explicitly configured runtime, an
# unreachable engine, a changed image or config, a compiler diagnostic, or a
# failing test is a hard failure.
#
# Execution runs with `--network=none`, the source tree mounted read-only, and
# a writable /tmp and /dev/shm inside the container.  A host without a
# container runtime prints a loud, named skip and exits 77; the hosted Linux
# jobs remain the backstop.
set -euo pipefail

if [[ ${1:-} == --inside-container ]]; then
  inside_container=1
  shift
else
  inside_container=0
fi

if (($# != 0)); then
  printf 'usage: %s [--inside-container]\n' "${BASH_SOURCE[0]}" >&2
  exit 2
fi

skip_status=77

fail() {
  printf 'linux_run: %s\n' "$@" >&2
  exit 1
}

skip() {
  printf 'linux_run: %s\n' "$@" >&2
  printf '%s\n' \
    'linux_run: SKIP (77): the C/C++ test lane did NOT run because no' \
    'linux_run: container runtime is available; the hosted Linux jobs remain' \
    'linux_run: the backstop for test execution.' >&2
  exit "$skip_status"
}

# The host architecture differs from the target and the runtime cannot start
# the pinned image at all, so no target-architecture emulation is installed.
# This is the one skip that is not the missing-runtime case: it names the lane
# and the architecture it could not execute, and it never substitutes a
# host-architecture run.  The hosted x86_64 Quality job is the proof.
skip_no_emulation() {
  local detail=${1:-}
  printf 'linux_run: linux/%s execution is unavailable on this %s host: the runtime reported an exec-format or platform error, so no %s emulation is available.\n' \
    "$target_arch" "$host_arch" "$target_arch" >&2
  if [[ -n $detail ]]; then
    printf '%s\n' "$detail" | tail -n 20 >&2
  fi
  printf 'linux_run: SKIP (77): the C/C++ test lane did NOT run because linux/%s cannot be executed on this %s host; the hosted %s job remains the proof for test execution.\n' \
    "$target_arch" "$host_arch" "$hosted_quality_job" >&2
  exit "$skip_status"
}

# Build and run the cases from inside the pinned Linux image.  The source tree
# is mounted read-only at /src, and only /tmp is writable.
run_inside_container() {
  local root=/src
  local work=/tmp/mpmc-linux-run
  local machine
  machine=$(uname -m)
  case "$machine" in
    x86_64) printf 'linux_run: in-container uname -m=x86_64\n' ;;
    aarch64) printf 'linux_run: in-container uname -m=aarch64\n' ;;
    *) fail "unexpected in-container architecture $machine" ;;
  esac
  printf 'linux_run: in-container gcc=%s g++=%s\n' \
    "$(gcc -dumpfullversion)" "$(g++ -dumpfullversion)"

  rm -rf "$work"
  mkdir -p "$work/bin" "$work/tmp"
  # Bazel gives each test a private TEST_TMPDIR.  The shared-memory tests keep
  # their anchor sidecars under it, so provide the same writable seam instead
  # of falling back to the container home directory.
  export TEST_TMPDIR="$work/tmp"
  export TMPDIR="$work/tmp"
  cd "$root"

  # The host enumerates the tracked test translation units and passes them
  # through the environment; the read-only source mount carries no Git
  # metadata, so this container cannot enumerate them itself.  An unset, empty,
  # or whitespace-only inventory is a hard failure: the classification below
  # must never pass by checking nothing.
  test_inventory=${MPMC_LINUX_RUN_TEST_TUS:-}
  if [[ -z ${test_inventory//[[:space:]]/} ]]; then
    fail 'the tracked test-translation-unit inventory is empty'
  fi
  local -a tracked_test_tus=()
  while IFS= read -r test_tu; do
    [[ -n $test_tu ]] || continue
    tracked_test_tus+=("$test_tu")
  done <<<"$test_inventory"
  if ((${#tracked_test_tus[@]} == 0)); then
    fail 'the tracked test-translation-unit inventory is empty'
  fi

  # The strict warning set matches STRICT_COPTS in bindings/c/copts.bzl, which
  # the hosted CI enables with --define=mpmc_strict_warnings=1.  -Wshadow and
  # -Wundef are the ones the previous local flags missed.
  local -a c_flags=(
    -std=c11 -O2 -g
    -Wall -Wextra -Wpedantic -Werror
    -Wshadow -Wundef -Wcast-qual -Wformat=2
    -Wimplicit-fallthrough -Wdouble-promotion
    -pthread
    -I/src/bindings/c/include
    -I/src/bindings/c/test_support
  )
  local -a link_flags=(-pthread)
  if [[ $machine == x86_64 ]]; then
    c_flags+=(-mcx16)
    link_flags+=(-latomic)
  fi

  local lib_mpmc="$work/lib-mpmc.o"
  local lib_mpmc_shm="$work/lib-mpmc_shm.o"
  local lib_mpmc_shm_testing="$work/lib-mpmc_shm_testing.o"

  compile_lib_mpmc() {
    [[ -f $lib_mpmc ]] && return 0
    gcc "${c_flags[@]}" -DMPMC_LINKED -c /src/bindings/c/src/mpmc.c \
      -o "$lib_mpmc"
  }

  compile_lib_mpmc_shm() {
    [[ -f $lib_mpmc_shm ]] && return 0
    gcc "${c_flags[@]}" -DMPMC_LINKED -c /src/bindings/c/src/mpmc_shm.c \
      -o "$lib_mpmc_shm"
  }

  compile_lib_mpmc_shm_testing() {
    [[ -f $lib_mpmc_shm_testing ]] && return 0
    gcc "${c_flags[@]}" -DMPMC_SHM_TESTING=1 \
      -c /src/bindings/c/src/mpmc_shm.c -o "$lib_mpmc_shm_testing"
  }

  report_failed_case() {
    local label=$1
    local log=$2
    printf 'linux_run: FAILED %s (see output below)\n' "$label" >&2
    tail -40 "$log" >&2 || true
    exit 1
  }

  run_binary() {
    local label=$1
    local log=$2
    shift 2
    if ! "$@" >"$log" 2>&1; then
      report_failed_case "$label" "$log"
    fi
    printf 'linux_run: %s: ok\n' "$label"
  }

  c_passed=0
  run_c_case() {
    local name=$1
    local mode=$2
    local sources=$3
    local arguments=$4
    local extra=${5:-}
    local -a extra_flags=()
    if [[ -n $extra ]]; then
      read -r -a extra_flags <<<"$extra"
    fi
    local -a objects=()
    local source object
    local -a flags=()
    for source in $sources; do
      flags=()
      case "$mode" in
        linked | shm) flags=(-DMPMC_LINKED) ;;
        mixed_abi)
          if [[ $source == *test_mixed_abi.c ]]; then
            flags=(-DMPMC_LINKED)
          fi
          ;;
        header | shm_testing) ;;
        internals) flags=(-DMPMC_SHM_TESTING=1) ;;
        *) fail "unknown case mode $mode" ;;
      esac
      object="$work/$name-$(basename "$source").o"
      gcc "${c_flags[@]}" ${flags[@]+"${flags[@]}"} \
        ${extra_flags[@]+"${extra_flags[@]}"} -c "/src/$source" -o "$object"
      objects+=("$object")
    done
    local -a libraries=()
    case "$mode" in
      linked | mixed_abi)
        compile_lib_mpmc
        libraries=("$lib_mpmc")
        ;;
      shm)
        compile_lib_mpmc
        compile_lib_mpmc_shm
        libraries=("$lib_mpmc" "$lib_mpmc_shm")
        ;;
      shm_testing)
        compile_lib_mpmc_shm_testing
        libraries=("$lib_mpmc_shm_testing")
        ;;
      header | internals) ;;
    esac
    gcc "${link_flags[@]}" "${objects[@]}" \
      ${libraries[@]+"${libraries[@]}"} -o "$work/bin/$name"
    if [[ $arguments == @kernel_traces ]]; then
      local trace
      for trace in /src/bindings/c/tests/kernel_trace*.txt; do
        run_binary "$name $(basename "$trace")" "$work/$name.log" \
          "$work/bin/$name" "$trace"
      done
      c_passed=$((c_passed + 1))
      return 0
    fi
    local -a run_args=()
    if [[ -n $arguments ]]; then
      read -r -a run_args <<<"$arguments"
    fi
    run_binary "$name" "$work/$name.log" \
      "$work/bin/$name" ${run_args[@]+"${run_args[@]}"}
    c_passed=$((c_passed + 1))
  }

  # The case table mirrors the Bazel cc_test targets in bindings/c/tests.  A
  # `linked` case links only mpmc.c, `shm` links both production translation
  # units, `shm_testing` links mpmc_shm.c with the test hooks, `internals`
  # textually includes the implementation, and `header` links nothing.  Parse
  # it first so every source can be checked against the tracked inventory
  # before any case runs.
  local name mode sources arguments extra source
  local -a case_lines=()
  local -a case_sources=()
  while IFS='|' read -r name mode sources arguments extra; do
    [[ -n $name ]] || continue
    case_lines+=("$name|$mode|$sources|$arguments|${extra:-}")
    for source in $sources; do
      case_sources+=("$source")
    done
  done <<'EOF'
basic|linked|bindings/c/tests/test_basic.c|
stress|linked|bindings/c/tests/test_stress.c|2 2 200000 1024|
stress_1p1c|linked|bindings/c/tests/test_stress.c|1 1 200000 8|
stress_2cap|linked|bindings/c/tests/test_stress.c|1 1 20000 2|
stress_2cap_4p4c|linked|bindings/c/tests/test_stress.c|4 4 20000 2|
stress_4p1c|linked|bindings/c/tests/test_stress.c|4 1 100000 16|
stress_1p4c|linked|bindings/c/tests/test_stress.c|1 4 100000 16|
stress_ffi|linked|bindings/c/tests/test_stress.c|2 2 100000 16|-DMPMC_TEST_USE_LIBRARY=1
mixed_2p2c_cap2|linked|bindings/c/tests/test_mixed.c|2 50000 2|
mixed_4p4c_cap8|linked|bindings/c/tests/test_mixed.c|4 50000 8|
exhaustion_concurrent|linked|bindings/c/tests/test_exhaustion_concurrent.c|
mixed_abi|mixed_abi|bindings/c/tests/test_mixed_abi.c bindings/c/tests/mixed_abi_inline.c bindings/c/tests/mixed_abi_lib.c|
header_only|header|bindings/c/tests/test_header_only.c|
layout|linked|bindings/c/tests/test_layout.c|
ffi|linked|bindings/c/tests/test_ffi.c|
shm_api|shm|bindings/c/tests/test_shm_api.c|
shm_process|shm|bindings/c/tests/test_shm_process.c|
shm_requeue|shm_testing|bindings/c/tests/test_shm_requeue.c|
shm_sizes|shm|bindings/c/tests/test_shm_sizes.c|
shm_core|shm_testing|bindings/c/tests/test_shm_core.c|
shm_internals|internals|bindings/c/tests/test_shm_internals.c|
shm_lifecycle_stress|shm_testing|bindings/c/tests/test_shm_lifecycle_stress.c|
kernel_trace|linked|bindings/c/tests/test_kernel_trace.c|@kernel_traces|
linked_c_no_mcx16|linked|bindings/c/tests/linked_smoke.c|
EOF

  local -a cxx_flags=(
    -O2 -g
    -Wall -Wextra -Wpedantic -Werror
    -Wshadow -Wundef -Wcast-qual -Wformat=2
    -Wimplicit-fallthrough -Wdouble-promotion
    -pthread
    -I/src/bindings/c/include
    -I/src/bindings/cpp/include
    -I/src/bindings/c/test_support
  )
  local -a cxx_link_flags=(-pthread)
  if [[ $machine == x86_64 ]]; then
    cxx_link_flags+=(-latomic)
  fi

  cxx_passed=0
  run_cxx_case() {
    local name=$1
    local source=$2
    local standard=$3
    local without_mcx16=$4
    local -a case_flags=("${cxx_flags[@]}")
    if [[ $machine == x86_64 && $without_mcx16 == 0 ]]; then
      case_flags+=(-mcx16)
    fi
    local object
    object="$work/$name-$(basename "$source").o"
    g++ -std="$standard" -DMPMC_LINKED "${case_flags[@]}" \
      -c "/src/$source" -o "$object"
    compile_lib_mpmc
    compile_lib_mpmc_shm
    g++ "${cxx_link_flags[@]}" "$object" "$lib_mpmc" "$lib_mpmc_shm" \
      -o "$work/bin/$name"
    run_binary "$name" "$work/$name.log" "$work/bin/$name"
    cxx_passed=$((cxx_passed + 1))
  }

  # The C++ cases are also part of the classified test inventory.
  local cxx_case cxx_name cxx_source cxx_standard cxx_without_mcx16
  local -a cxx_case_lines=()
  for cxx_case in \
    'cpp|bindings/cpp/tests/test_cpp.cpp|c++17|0' \
    'shm_cpp|bindings/cpp/tests/test_shm_cpp.cpp|c++17|0' \
    'linked_cpp_no_mcx16|bindings/cpp/tests/test_cpp.cpp|c++17|1' \
    'shm_fluent_cpp|bindings/cpp/tests/test_shm_fluent.cpp|c++20|0'; do
    IFS='|' read -r cxx_name cxx_source cxx_standard cxx_without_mcx16 <<<"$cxx_case"
    cxx_case_lines+=("$cxx_case")
    case_sources+=("$cxx_source")
  done

  # Fail closed on an unclassified test translation unit.  The arm64-only LSE
  # gate is the one named exception; its reason is architecture-specific, so a
  # linux/amd64 run never claims to have judged an arm64 build.  Every other
  # tracked test source must join the case table instead of silently escaping
  # the strict warning surface.
  local lane_arch=amd64
  if [[ $machine == aarch64 ]]; then
    lane_arch=arm64
  fi
  local lse_gate_tu=bindings/c/tests/test_lse_gate.c
  # `machine` is validated at entry as x86_64 or aarch64 (the entry case fails
  # hard on anything else), so this case has no reachable catch-all arm.
  local lse_gate_skip_reason
  case "$machine" in
    x86_64)
      lse_gate_skip_reason='arm64-only Bazel target is incompatible on linux/amd64, which has no LSE fail-closed seam'
      ;;
    aarch64)
      lse_gate_skip_reason='the gate compiles the Clang-only shared-memory atomics, which aarch64 GCC rejects at compile time (#error); the hosted Linux arm64 Clang job is the proof'
      ;;
  esac
  # Emit the named skip here, before the case list starts running, so it is
  # visible on every path: a failing arm64 case would otherwise exit before a
  # skip printed after the loop.
  printf 'linux_run: lse_gate: skipped on linux/%s (%s)\n' \
    "$lane_arch" "$lse_gate_skip_reason"

  local test_tu matched
  for test_tu in "${tracked_test_tus[@]}"; do
    matched=0
    for source in "${case_sources[@]}"; do
      if [[ $source == "$test_tu" ]]; then
        matched=1
        break
      fi
    done
    if ((matched == 0)) && [[ $test_tu == "$lse_gate_tu" ]]; then
      continue
    fi
    if ((matched == 0)); then
      fail "tracked test translation unit $test_tu is not classified by the linux/$lane_arch case table"
    fi
  done
  for source in "${case_sources[@]}"; do
    matched=0
    for test_tu in "${tracked_test_tus[@]}"; do
      if [[ $test_tu == "$source" ]]; then
        matched=1
        break
      fi
    done
    if ((matched == 0)); then
      fail "case source $source is not a tracked test translation unit"
    fi
  done

  local case_line
  for case_line in "${case_lines[@]}"; do
    IFS='|' read -r name mode sources arguments extra <<<"$case_line"
    run_c_case "$name" "$mode" "$sources" "$arguments" "$extra"
  done

  local cxx_line
  for cxx_line in "${cxx_case_lines[@]}"; do
    IFS='|' read -r cxx_name cxx_source cxx_standard cxx_without_mcx16 <<<"$cxx_line"
    run_cxx_case "$cxx_name" "$cxx_source" "$cxx_standard" "$cxx_without_mcx16"
  done

  # The fluent compile-fail target is a shell test, not a cc_test, but it is
  # the negative compilation half of the same C++ surface.
  if ! CXX=g++ bash /src/bindings/cpp/tests/shm_fluent_compile_fail.sh \
    >"$work/shm_fluent_compile_fail.log" 2>&1; then
    report_failed_case shm_fluent_compile_fail \
      "$work/shm_fluent_compile_fail.log"
  fi
  printf 'linux_run: shm_fluent_compile_fail: ok\n'

  printf 'linux_run: %d C and %d C++ executable targets passed on linux/%s\n' \
    "$c_passed" "$cxx_passed" "$machine"
}

if ((inside_container)); then
  run_inside_container
  exit 0
fi

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"

# The container lanes share one podman/docker machine per host, so every lane
# takes the same host-wide flock before it touches the runtime.  The wrapper
# holds the lock on an inherited descriptor for the lane's lifetime and exits
# 75 (environment error) if a peer does not finish within the timeout.  The
# in-container re-execution is not a host lane and skips the lock.
if [[ ${MPMC_LANE_LOCK_HELD:-} != 1 ]]; then
  exec bash "$root/tools/quality/lane_lock.sh" --lane linux_run \
    --worktree "$root" -- bash "${BASH_SOURCE[0]}" "$@"
fi

gcc_image=docker.io/library/gcc:13
# Immutable multi-arch index digest, identical to the GCC compile lane.
gcc_index_digest=sha256:923dc680fad02d5dd652b722bd0db26a616aa017d6674389bcaa6141c2e0e872
gcc_version_major=13

normalize_arch() {
  case "$1" in
    x86_64 | amd64) printf 'amd64' ;;
    aarch64 | arm64) printf 'arm64' ;;
    *) printf '%s' "$1" ;;
  esac
}

# Per-architecture content pins recorded from the same index.  The manifest
# digest is the single-architecture image manifest; the config digest is the
# image ID.  linux/amd64 is the default and the path the gate exercises; the
# arm64 pins are selected with MPMC_LINUX_RUN_ARCH=arm64 on an arm64 host.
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

target_arch=$(normalize_arch "${MPMC_LINUX_RUN_ARCH:-amd64}")
case "$target_arch" in
  amd64 | arm64) ;;
  *) fail "MPMC_LINUX_RUN_ARCH=$target_arch is not supported; use amd64 or arm64" ;;
esac
hosted_quality_job='Quality (source and config, Linux x86_64)'
if [[ $target_arch == arm64 ]]; then
  hosted_quality_job='Quality (source and config, Linux arm64)'
fi
target_manifest=$(manifest_id_for_arch "$target_arch") ||
  fail "no manifest pin for architecture $target_arch"
target_config=$(config_id_for_arch "$target_arch") ||
  fail "no config pin for architecture $target_arch"
target_ref=$gcc_image@$target_manifest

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

select_local_image() {
  local ref=$1 id arch
  "$runtime" image inspect "$ref" >/dev/null 2>&1 || return 1
  arch=$(image_arch_of "$ref")
  if [[ $arch != "$target_arch" ]]; then
    printf 'linux_run: ignoring %s: image is %s, target is %s\n' \
      "$ref" "$arch" "$target_arch" >&2
    return 1
  fi
  id=$(image_id_of "$ref")
  if [[ $id != "$target_config" ]]; then
    printf 'linux_run: ignoring %s: config %s does not match the pinned index\n' \
      "$ref" "${id:-nothing}" >&2
    return 1
  fi
  return 0
}

image_ref=
pulled=0
if select_local_image "$target_ref"; then
  image_ref=$target_ref
else
  if [[ $target_arch != "$host_arch" ]]; then
    printf 'linux_run: linux/%s is emulated on this %s host; the %s manifest is verified before use\n' \
      "$target_arch" "$host_arch" "$target_arch"
  fi
  printf 'linux_run: pulling %s\n' "$target_ref"
  for attempt in 1 2 3 4 5; do
    if "$runtime" pull "$target_ref"; then
      pulled=1
      break
    fi
    printf 'linux_run: pull attempt %d failed; retrying\n' "$attempt" >&2
    sleep $((attempt * 5))
  done
  if ((pulled == 0)); then
    fail "could not pull $target_ref after 5 attempts"
  fi
  image_ref=$target_ref
fi

image_arch=$(image_arch_of "$image_ref")
if [[ $image_arch != "$target_arch" ]]; then
  fail "resolved image is $image_arch, target is $target_arch"
fi
image_id=$(image_id_of "$image_ref")
if [[ $image_id != "$target_config" ]]; then
  fail "$image_ref resolved to config ${image_id:-nothing}, expected $target_config; review the image and update the pin"
fi

# After a pull the image must be traceable to the pinned index or the pinned
# per-arch manifest.  A preloaded image may record only the per-arch manifest
# digest; the config pin above is then the content check.
repo_digests=$("$runtime" image inspect --format '{{join .RepoDigests "\n"}}' "$image_ref" 2>/dev/null || true)
image_digest=$("$runtime" image inspect --format '{{.Digest}}' "$image_ref" 2>/dev/null || true)
digest_ok=0
case $repo_digests in
  *"$gcc_index_digest"* | *"$target_manifest"*) digest_ok=1 ;;
esac
case $image_digest in
  "$gcc_index_digest" | "$target_manifest") digest_ok=1 ;;
esac
if ((pulled == 1)) && ((digest_ok == 0)); then
  fail "pulled image does not resolve to the pinned index $gcc_index_digest"
fi

# Run a short probe in the pinned image.  A probe that exits non-zero because
# the host cannot start the target architecture at all is the no-emulation
# skip; every other non-zero exit is a hard failure.  A probe that starts but
# prints the wrong result is rejected by the caller.
run_probe() {
  local description=$1
  local output status=0 err='' err_file combined
  shift
  err_file=$(mktemp "${TMPDIR:-/tmp}/linux-run-probe.XXXXXX")
  output=$("$runtime" run --rm --pull=never --network=none \
    --security-opt label=disable "$image_ref" "$@" 2>"$err_file") || status=$?
  err=$(cat "$err_file")
  rm -f "$err_file"
  if ((status == 0)); then
    if [[ -n $err ]]; then
      printf '%s\n' "$err" >&2
    fi
    printf '%s\n' "$output"
    return 0
  fi
  combined=$output
  if [[ -n $err ]]; then
    if [[ -n $combined ]]; then
      combined+=$'\n'
    fi
    combined+=$err
  fi
  if [[ $target_arch != "$host_arch" ]] &&
    grep -Eiq 'exec format error|does not match the expected platform|platform mismatch' \
      <<<"$combined"; then
    skip_no_emulation "$combined"
  fi
  printf 'linux_run: %s probe failed with runtime exit %d:\n' \
    "$description" "$status" >&2
  printf '%s\n' "$combined" | tail -n 40 >&2
  fail "the pinned linux/$target_arch image could not run '$*'; this is a hard failure, not a skip"
}

version=$(run_probe 'gcc version' gcc -dumpfullversion)
case $version in
  "$gcc_version_major".*) ;;
  *) fail "gcc reported $version, expected $gcc_version_major.x" ;;
esac

# Prove that the container really executes the target architecture.  Without
# this, an emulation layer that cannot run the amd64 image could otherwise
# surface as a confusing exec failure inside the case runner.
probe_machine=$(run_probe 'uname architecture' uname -m)
case "$target_arch:$probe_machine" in
  amd64:x86_64) ;;
  arm64:aarch64) ;;
  *) fail "image $image_ref reported uname -m=$probe_machine for target $target_arch; execution is not usable" ;;
esac
if [[ $target_arch != "$host_arch" ]]; then
  printf 'linux_run: emulated linux/%s verified (uname -m=%s, gcc %s)\n' \
    "$target_arch" "$probe_machine" "$version"
fi
printf 'linux_run: executing C/C++ tests in gcc %s on linux/%s (uname -m=%s, index %s)\n' \
  "$version" "$target_arch" "$probe_machine" "$gcc_index_digest"

# Enumerate the tracked test translation units the container must classify.
# The read-only source mount carries no Git metadata, so the inventory is
# computed here and passed through the environment; the lane therefore needs a
# Git checkout on the host.  The suffix set matches the first-party C/C++
# selector in tools/clang_tidy.py (`SOURCE_SUFFIXES`: `.c`, `.cc`, `.cpp`,
# `.cxx`), so a test translated into any extension the repository recognizes
# enters the inventory and must be classified.  A Git failure, an empty list,
# or an untracked test source is a hard failure; the container repeats the
# emptiness check.
test_tu_inventory=$(git ls-files -- \
  'bindings/c/tests/*.c' 'bindings/c/tests/*.cc' \
  'bindings/c/tests/*.cpp' 'bindings/c/tests/*.cxx' \
  'bindings/cpp/tests/*.c' 'bindings/cpp/tests/*.cc' \
  'bindings/cpp/tests/*.cpp' 'bindings/cpp/tests/*.cxx') ||
  fail 'git ls-files failed; refusing to run an incomplete test inventory'
if [[ -z $test_tu_inventory ]]; then
  fail 'the tracked test-translation-unit inventory is empty'
fi
# An untracked or Git-ignored test source cannot be classified.  The tracked
# inventory above sees only committed files, and the reverse check only
# rejects a case source that is not tracked, so a `.gitignore` entry could
# otherwise hide a new test from this diagnostic.  Report both lists and stay
# fail-closed on either.
untracked_test_sources=$(git ls-files --others --exclude-standard -- \
  'bindings/c/tests/*.c' 'bindings/c/tests/*.cc' \
  'bindings/c/tests/*.cpp' 'bindings/c/tests/*.cxx' \
  'bindings/cpp/tests/*.c' 'bindings/cpp/tests/*.cc' \
  'bindings/cpp/tests/*.cpp' 'bindings/cpp/tests/*.cxx') ||
  fail 'git ls-files failed; refusing to run with an unknown test inventory'
ignored_test_sources=$(git ls-files --others --ignored --exclude-standard -- \
  'bindings/c/tests/*.c' 'bindings/c/tests/*.cc' \
  'bindings/c/tests/*.cpp' 'bindings/c/tests/*.cxx' \
  'bindings/cpp/tests/*.c' 'bindings/cpp/tests/*.cc' \
  'bindings/cpp/tests/*.cpp' 'bindings/cpp/tests/*.cxx') ||
  fail 'git ls-files failed; refusing to run with an unknown test inventory'
if [[ -n $untracked_test_sources ]]; then
  printf 'linux_run: untracked test sources cannot be classified:\n%s\n' \
    "$untracked_test_sources" >&2
fi
if [[ -n $ignored_test_sources ]]; then
  printf 'linux_run: Git-ignored test sources cannot be classified:\n%s\n' \
    "$ignored_test_sources" >&2
fi
if [[ -n $untracked_test_sources || -n $ignored_test_sources ]]; then
  fail 'add each new test translation unit to Git and to the case table before running this lane'
fi
export MPMC_LINUX_RUN_TEST_TUS="$test_tu_inventory"

# The shared-memory tests reject network, cluster, and FUSE superblocks: they
# need a local filesystem for coherent mmap plus flock.  On a Linux host the
# container root is ext4/overlayfs, which qualifies.  Rootless podman on macOS
# may instead run the root filesystem on fuse-overlayfs, which the library
# correctly refuses.  Give /root (the production anchor directory) and /tmp
# (the TEST_TMPDIR seam) real tmpfs mounts so the lane exercises the same
# filesystem class the hosted Linux jobs use; the source mount stays
# read-only and no test or library code is adjusted.
if ! "$runtime" run --rm --pull=never \
  --network=none --security-opt label=disable --shm-size=512m \
  --tmpfs /root:rw,exec,size=64m --tmpfs /tmp:rw,exec,size=1g \
  --env MPMC_LINUX_RUN_TEST_TUS \
  -v "$root:/src:ro" -w /tmp \
  "$image_ref" bash /src/tools/quality/linux_run.sh --inside-container; then
  fail "the linux/$target_arch test lane failed; see the failing case above"
fi

if [[ $target_arch == "$host_arch" ]]; then
  printf 'linux_run: all C/C++ test targets passed on linux/%s\n' "$target_arch"
else
  printf 'linux_run: all C/C++ test targets passed on emulated linux/%s\n' \
    "$target_arch"
fi
