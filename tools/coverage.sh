#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Deterministic unit-coverage runner for the first-party languages.
#
# The runner writes only under .coverage/ (or COVERAGE_OUT), prints one
# deterministic report per language, and never edits tracked files.  Run
# "tools/coverage.sh install" once to create the pinned Python coverage
# environment, then "tools/coverage.sh all" for every measurable language.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${COVERAGE_OUT:-$root/.coverage}
quality_tools=${QUALITY_TOOLS_DIR:-$root/.quality-tools}
python_bin=${PYTHON:-python3}
summary_tool="$root/tools/coverage_summary.py"
missed_gate="$root/tools/coverage_missed_gate.py"
c_gaps="$root/tools/coverage/c-gaps.txt"
cpp_gaps="$root/tools/coverage/cpp-gaps.txt"
generated_policy="$root/tools/coverage/generated.txt"
toolchains="$root/tools/quality/toolchains.env"

cc=
cxx=
llvm_cov=
llvm_profdata=
platform=$(uname -s)
# Set only for the selftest command.  The COVERAGE_SELFTEST_* overrides are
# read only while this flag is 1, so a leaked environment variable cannot make
# the gate measure the fixtures instead of the product sources.
selftest_active=0

usage() {
  cat <<'EOF'
usage: tools/coverage.sh <command>

commands:
  all       measure C, C++, Rust, C#, and Python; report Lean/shell policy
  gate      fail unless C and C++ in-scope line and branch coverage is 100%
  policy    verify the toolchain-independent coverage policies
  c         C production sources and headers
  cpp       C++ production headers
  rust      Rust binding library
  csharp    C# binding library
  python    tools/*.py
  lean      print the Lean coverage policy
  shell     print and verify the per-script shell dispositions
  install   create the pinned Python coverage environment
  selftest  drive the real C and C++ lanes against uncovered fixtures
  toolchain print the resolved pinned LLVM tools, or exit 77 when unavailable
  clean     remove the coverage artifacts

environment:
  COVERAGE_OUT       artifact directory (default: <root>/.coverage)
  QUALITY_TOOLS_DIR  pinned tool directory (default: <root>/.quality-tools)
  LLVM_BIN           directory containing matching clang, clang++, llvm-cov,
                     and llvm-profdata
  COVERAGE_CC        C compiler override (must match llvm-cov)
  COVERAGE_CXX       C++ compiler override
  PYTHON             Python 3 interpreter used to run the tools
EOF
}

die() {
  printf 'coverage: %s\n' "$*" >&2
  exit 1
}

log() {
  printf 'coverage: %s\n' "$*" >&2
}

run() {
  printf '+ %s\n' "$*" >&2
  "$@"
}

require_command() {
  command -v "$1" >/dev/null 2>&1 || die "missing required command: $1"
}

pinned_llvm_version() {
  local version
  version=$(sed -n 's/^COVERAGE_LLVM_VERSION=//p' "$toolchains" 2>/dev/null |
    tail -1)
  [[ -n $version ]] ||
    die "cannot read COVERAGE_LLVM_VERSION from $toolchains"
  printf '%s' "$version"
}

# The build lanes treat a missing or mismatched LLVM release as a hard error.
# The quality runner's preflight sets COVERAGE_TOOLCHAIN_CHECK=1 so it can
# report a visible, named skip (77) instead of claiming the gate ran.
toolchain_failure() {
  printf 'coverage: %s\n' "$*" >&2
  if [[ ${COVERAGE_TOOLCHAIN_CHECK:-0} == 1 ]]; then
    exit 77
  fi
  exit 1
}

absolute_source() {
  case "$1" in
    /*) printf '%s' "$1" ;;
    *) printf '%s/%s' "$root" "$1" ;;
  esac
}

# R-0020: a coverage suppression is prohibited.  Any suppression file, even an
# empty or stale one, fails the lane closed so a future record cannot be added
# silently.  The root is a parameter so the selftest can exercise the check in
# a temporary tree.
require_no_c_suppressions() {
  local suppressions_root=$1
  if [[ -e $suppressions_root/tools/coverage/suppressions.txt ]]; then
    die "c: tools/coverage/suppressions.txt must not exist; C coverage suppressions are prohibited; delete the file and cover every line and branch"
  fi
}

clean_dir() {
  rm -rf "${out:?}/$1"
  mkdir -p "$out/$1"
}

resolve_llvm() {
  local candidate_cc=
  local candidate_cxx=
  local candidate_cov=
  local candidate_prof=
  if [[ -n ${LLVM_BIN:-} ]]; then
    candidate_cc="$LLVM_BIN/clang"
    candidate_cxx="$LLVM_BIN/clang++"
    candidate_cov="$LLVM_BIN/llvm-cov"
    candidate_prof="$LLVM_BIN/llvm-profdata"
  elif [[ -n ${COVERAGE_CC:-} ]]; then
    candidate_cc=$COVERAGE_CC
    candidate_cxx=${COVERAGE_CXX:-${COVERAGE_CC%clang}clang++}
    candidate_cov=$(command -v llvm-cov || true)
    candidate_prof=$(command -v llvm-profdata || true)
    if [[ -z $candidate_cov || -z $candidate_prof ]] &&
      [[ -x /opt/homebrew/opt/llvm/bin/llvm-cov ]]; then
      candidate_cov=/opt/homebrew/opt/llvm/bin/llvm-cov
      candidate_prof=/opt/homebrew/opt/llvm/bin/llvm-profdata
    fi
  elif command -v llvm-cov >/dev/null 2>&1 &&
    command -v llvm-profdata >/dev/null 2>&1; then
    candidate_cc=$(command -v clang)
    candidate_cxx=$(command -v clang++)
    candidate_cov=$(command -v llvm-cov)
    candidate_prof=$(command -v llvm-profdata)
  elif [[ -x /opt/homebrew/opt/llvm/bin/llvm-cov ]]; then
    candidate_cc=/opt/homebrew/opt/llvm/bin/clang
    candidate_cxx=/opt/homebrew/opt/llvm/bin/clang++
    candidate_cov=/opt/homebrew/opt/llvm/bin/llvm-cov
    candidate_prof=/opt/homebrew/opt/llvm/bin/llvm-profdata
  fi
  [[ -n $candidate_cc && -x $candidate_cc ]] ||
    toolchain_failure "no clang found; set LLVM_BIN or COVERAGE_CC"
  [[ -n $candidate_cxx && -x $candidate_cxx ]] ||
    toolchain_failure "no clang++ found; set LLVM_BIN or COVERAGE_CXX"
  [[ -n $candidate_cov && -x $candidate_cov ]] ||
    toolchain_failure "no llvm-cov found; set LLVM_BIN or install the pinned LLVM release"
  [[ -n $candidate_prof && -x $candidate_prof ]] ||
    toolchain_failure "no llvm-profdata found; set LLVM_BIN or install the pinned LLVM release"
  local pinned_version
  local candidate
  local release
  pinned_version=$(pinned_llvm_version)
  # Every coverage binary must come from the exact pinned release.  A
  # matching major (or even a different patch release) can change the branch
  # denominator, so compare the complete version of all four tools before
  # measuring anything.
  for candidate in "$candidate_cc" "$candidate_cxx" "$candidate_cov" \
    "$candidate_prof"; do
    release=$(
      "$candidate" --version |
        sed -n 's/.*[^0-9]\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p' |
        head -1
    )
    [[ -n $release && $release == "$pinned_version" ]] ||
      toolchain_failure "$(basename "$candidate") release '${release:-unknown}' does not match COVERAGE_LLVM_VERSION '$pinned_version'; the coverage gate must run on the exact pinned LLVM release so the line and branch denominator is comparable"
  done
  cc=$candidate_cc
  cxx=$candidate_cxx
  llvm_cov=$candidate_cov
  llvm_profdata=$candidate_prof
}

c_flags=(
  -std=c11 -O0 -gline-tables-only
  -fprofile-instr-generate -fcoverage-mapping
  -DMPMC_COVERAGE_PROFILE=1
  -Wall -Wextra -Wpedantic
  -I"$root/bindings/c/include"
  -I"$root/bindings/c/test_support"
  -pthread
)

cpp_flags=(
  -O0 -gline-tables-only
  -fprofile-instr-generate -fcoverage-mapping
  -Wall -Wextra -Wpedantic
  -I"$root/bindings/cpp/include"
  -I"$root/bindings/c/include"
  -I"$root/bindings/c/test_support"
  -pthread
)

compile_c_object() {
  local output=$1
  local source=$2
  shift 2
  run "$cc" "${c_flags[@]}" "$@" -c "$(absolute_source "$source")" -o "$output"
}

compile_cpp_object() {
  local output=$1
  local source=$2
  local standard=$3
  shift 3
  run "$cxx" -std="$standard" "${cpp_flags[@]}" "$@" \
    -c "$(absolute_source "$source")" -o "$output"
}

export_profile() {
  local language=$1
  local name=$2
  local binary=$3
  local profiles=("$out/$language/profraw/$name"-*.profraw)
  [[ -e ${profiles[0]} ]] || die "$name produced no profile data"
  mkdir -p "$out/$language/profdata" "$out/$language/lcov"
  run "$llvm_profdata" merge -sparse "${profiles[@]}" \
    -o "$out/$language/profdata/$name.profdata"
  run "$llvm_cov" export -format=lcov \
    -instr-profile="$out/$language/profdata/$name.profdata" \
    "$binary" >"$out/$language/lcov/$name.info"
}

run_logged() {
  local label=$1
  local logfile=$2
  shift 2
  if ! "$@" >"$logfile" 2>&1; then
    tail -40 "$logfile" >&2
    die "$label failed"
  fi
  log "$label: ok"
}

c_case() {
  local name=$1
  local mode=$2
  local sources=$3
  local arguments=$4
  local extra=${5:-}
  local work="$out/c/work/$name"
  local logdir="$out/c/logs"
  mkdir -p "$work" "$logdir" "$out/c/bin" "$out/c/profraw" "$out/c/lcov"
  local objects=()
  local source
  local flags=()
  local extra_flags=()
  if [[ -n $extra ]]; then
    read -r -a extra_flags <<<"$extra"
  fi
  for source in $sources; do
    flags=()
    case "$mode" in
      linked | shm)
        flags=(-DMPMC_LINKED)
        ;;
      mixed_abi)
        if [[ $source == *test_mixed_abi.c ]]; then
          flags=(-DMPMC_LINKED)
        fi
        ;;
      lse)
        flags=(-DMPMC_TEST_LSE_UNAVAILABLE=1 -march=armv8.1-a+lse)
        ;;
      header | shm_testing)
        ;;
      internals)
        flags=(-DMPMC_SHM_TESTING=1)
        ;;
    esac
    local object
    object="$work/$(basename "$source").o"
    compile_c_object "$object" "$source" \
      ${flags[@]+"${flags[@]}"} ${extra_flags[@]+"${extra_flags[@]}"}
    objects+=("$object")
  done
  local library_sources=
  local library_flags=()
  case "$mode" in
    linked)
      library_sources="bindings/c/src/mpmc.c"
      ;;
    shm)
      library_sources="bindings/c/src/mpmc.c bindings/c/src/mpmc_shm.c"
      ;;
    shm_testing)
      library_sources="bindings/c/src/mpmc_shm.c"
      library_flags=(-DMPMC_SHM_TESTING=1)
      ;;
    mixed_abi)
      library_sources="bindings/c/src/mpmc.c"
      ;;
    lse)
      library_sources="bindings/c/src/mpmc.c bindings/c/src/mpmc_shm.c"
      library_flags=(-DMPMC_TEST_LSE_UNAVAILABLE=1 -march=armv8.1-a+lse)
      ;;
    header | internals)
      library_sources=
      ;;
  esac
  for source in $library_sources; do
    local object
    object="$work/lib-$(basename "$source").o"
    compile_c_object "$object" "$source" \
      ${library_flags[@]+"${library_flags[@]}"}
    objects+=("$object")
  done
  local binary="$out/c/bin/$name"
  run "$cc" -fprofile-instr-generate -pthread \
    "${objects[@]}" ${extra_flags[@]+"${extra_flags[@]}"} -o "$binary"
  local run_args=()
  if [[ $arguments == "@kernel_traces" ]]; then
    local trace
    for trace in "$root"/bindings/c/tests/kernel_trace*.txt; do
      run_logged "$name $(basename "$trace")" \
        "$logdir/$name-$(basename "$trace").log" \
        env LLVM_PROFILE_FILE="$out/c/profraw/$name-%p-%m.profraw" \
        "$binary" "$trace"
    done
  else
    if [[ -n $arguments ]]; then
      read -r -a run_args <<<"$arguments"
    fi
    run_logged "$name" "$logdir/$name.log" \
      env LLVM_PROFILE_FILE="$out/c/profraw/$name-%p-%m.profraw" \
      "$binary" ${run_args[@]+"${run_args[@]}"}
  fi
  export_profile c "$name" "$binary"
}

# The single fail-closed enforcement path for every C report set.  The
# complete selected report (the first-party include set after the generated
# exclusion) must reach 100.0% lines and branches, and every declared gap
# range is then checked for a named missed item.  The product lane and the
# selftest fixtures both call this exact function, so deleting either check
# cannot leave the other path green.
enforce_c_report() {
  local c_root=$1
  local c_include=$2
  local c_generated=$3
  local c_gap_set=$4
  local label=$5
  shift 5
  local lcovs=("$@")
  local summary_status=0
  "$python_bin" "$summary_tool" --label "$label" --root "$c_root" \
    --lcov "${lcovs[@]}" \
    --include "$c_include" \
    --generated-policy "$c_generated" \
    --require-data --require-branches --min-lines 100 --min-branches 100 \
    --json "$out/c/summary.json" --text "$out/c/summary.txt" ||
    summary_status=$?
  local gap_status=0
  "$python_bin" "$missed_gate" --root "$c_root" \
    --lcov "${lcovs[@]}" \
    --gap-set "$c_gap_set" || gap_status=$?
  if ((summary_status != 0 || gap_status != 0)); then
    return 1
  fi
}

run_c() {
  resolve_llvm
  local c_root=$root
  local c_include='^bindings/c/(include|src)/'
  local c_gap_set=$c_gaps
  local c_generated=$generated_policy
  local selftest_sources=
  if ((selftest_active)); then
    c_root=${COVERAGE_SELFTEST_C_ROOT:-$c_root}
    c_include=${COVERAGE_SELFTEST_C_INCLUDE:-$c_include}
    c_gap_set=${COVERAGE_SELFTEST_C_GAP_SET:-$c_gap_set}
    c_generated=${COVERAGE_SELFTEST_C_GENERATED:-$c_generated}
    selftest_sources=${COVERAGE_SELFTEST_C_SOURCES:-}
  fi
  require_no_c_suppressions "$c_root"
  clean_dir c
  mkdir -p "$out/c/bin" "$out/c/profraw" "$out/c/lcov"
  if [[ -n $selftest_sources ]]; then
    local source
    for source in $selftest_sources; do
      c_case selftest header "$source" "" ""
    done
  else
    local name mode sources arguments extra
    while IFS='|' read -r name mode sources arguments extra; do
      [[ -n $name ]] || continue
      c_case "$name" "$mode" "$sources" "$arguments" "${extra:-}"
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
    if [[ $(uname -m) == arm64 ]]; then
      c_case lse_gate lse bindings/c/tests/test_lse_gate.c "" ""
    else
      log "c: lse_gate skipped (target is arm64-only)"
    fi
  fi
  local lcovs=("$out/c/lcov"/*.info)
  local unit_lcovs=()
  local lcov
  for lcov in "${lcovs[@]}"; do
    if [[ $lcov == */shm_process.info ]]; then
      continue
    fi
    unit_lcovs+=("$lcov")
  done
  # The unit and process rows are reporting-only views; the enforcement below
  # is the single gate that both the product lane and the selftest fixtures
  # execute.  Removing it makes the uncovered fixtures pass and fails the
  # selftest.
  if [[ -z $selftest_sources ]]; then
    "$python_bin" "$summary_tool" --label c-unit --root "$root" \
      --lcov "${unit_lcovs[@]}" \
      --include '^bindings/c/(include|src)/' \
      --generated-policy "$generated_policy" \
      --require-data --min-lines 0 \
      --json "$out/c/unit-summary.json" --text "$out/c/unit-summary.txt"
    # The isolated process report compiles mpmc_shm.c without
    # MPMC_SHM_TESTING, so the crash-hook test seams do not exist in that lcov
    # stream.  It still applies the exact generated-file policy.
    "$python_bin" "$summary_tool" --label c-process --root "$root" \
      --lcov "$out/c/lcov/shm_process.info" \
      --include '^bindings/c/(include|src)/' \
      --generated-policy "$generated_policy" \
      --require-data --min-lines 0 \
      --json "$out/c/process-summary.json" \
      --text "$out/c/process-summary.txt"
  fi
  # The complete selected report must reach 100.0% lines and branches.  The
  # declared gap set is then checked for diagnostics, so a missed item outside
  # a declared range cannot lower the reported total without failing.
  enforce_c_report "$c_root" "$c_include" "$c_generated" "$c_gap_set" c \
    "${lcovs[@]}"
}

cpp_case() {
  local name=$1
  local mode=$2
  local source=$3
  local standard=c++17
  local work="$out/cpp/work/$name"
  mkdir -p "$work" "$out/cpp/bin" "$out/cpp/profraw" \
    "$out/cpp/logs" "$out/cpp/lcov"
  local objects=()
  if [[ $mode == fluent ]]; then
    standard=c++20
  fi
  compile_cpp_object "$work/test.o" "$source" "$standard" -DMPMC_LINKED
  objects+=("$work/test.o")
  compile_c_object "$work/mpmc.o" bindings/c/src/mpmc.c
  objects+=("$work/mpmc.o")
  if [[ $mode == shm || $mode == fluent ]]; then
    compile_c_object "$work/mpmc_shm.o" bindings/c/src/mpmc_shm.c
    objects+=("$work/mpmc_shm.o")
  fi
  local binary="$out/cpp/bin/$name"
  run "$cxx" -fprofile-instr-generate -pthread \
    "${objects[@]}" -o "$binary"
  run_logged "cpp $name" "$out/cpp/logs/$name.log" \
    env LLVM_PROFILE_FILE="$out/cpp/profraw/$name-%p-%m.profraw" "$binary"
  export_profile cpp "$name" "$binary"
}

# The single fail-closed enforcement path for every C++ report set.  The
# complete selected report must reach 100.0% lines and branches, and every
# declared gap range is then checked for a named missed item.  The product lane
# and the selftest fixtures both call this exact function, so deleting either
# check cannot leave the other path green.
enforce_cpp_report() {
  local cpp_root=$1
  local cpp_include=$2
  local cpp_gap_set=$3
  shift 3
  local lcovs=("$@")
  local summary_status=0
  "$python_bin" "$summary_tool" --label cpp --root "$cpp_root" \
    --lcov "${lcovs[@]}" --include "$cpp_include" \
    --require-data --require-branches --min-lines 100 --min-branches 100 \
    --json "$out/cpp/summary.json" --text "$out/cpp/summary.txt" ||
    summary_status=$?
  local gap_status=0
  "$python_bin" "$missed_gate" --root "$cpp_root" --label cpp-gaps \
    --language C++ --first-party-prefix bindings/cpp/include/ \
    --lcov "${lcovs[@]}" --gap-set "$cpp_gap_set" || gap_status=$?
  if ((summary_status != 0 || gap_status != 0)); then
    return 1
  fi
}

run_cpp() {
  resolve_llvm
  clean_dir cpp
  local cpp_root=$root
  local cpp_include='^bindings/cpp/include/'
  local cpp_gap_set=$cpp_gaps
  local selftest_source=
  if ((selftest_active)); then
    cpp_root=${COVERAGE_SELFTEST_CPP_ROOT:-$cpp_root}
    cpp_include=${COVERAGE_SELFTEST_CPP_INCLUDE:-$cpp_include}
    cpp_gap_set=${COVERAGE_SELFTEST_CPP_GAP_SET:-$cpp_gap_set}
    selftest_source=${COVERAGE_SELFTEST_CPP_SOURCE:-}
  fi
  if [[ -n $selftest_source ]]; then
    cpp_case selftest queue "$selftest_source"
  else
    cpp_case cpp queue bindings/cpp/tests/test_cpp.cpp
    cpp_case shm_cpp shm bindings/cpp/tests/test_shm_cpp.cpp
    cpp_case shm_fluent_cpp fluent bindings/cpp/tests/test_shm_fluent.cpp
  fi
  local lcovs=("$out/cpp/lcov"/*.info)
  enforce_cpp_report "$cpp_root" "$cpp_include" "$cpp_gap_set" "${lcovs[@]}"
}

# The merge gate: C fails through the fail-closed suppression check, the 100%
# complete-report threshold, and the declared-gap missed diagnostics in run_c;
# C++ fails through the same 100% thresholds and its declared-gap missed
# diagnostics in run_cpp.  Both lanes exit non-zero and name the missed
# file:line before this function returns.
run_gate() {
  local gate_root=$root
  if ((selftest_active)); then
    gate_root=${COVERAGE_SELFTEST_GATE_ROOT:-$gate_root}
  fi
  require_no_c_suppressions "$gate_root"
  run_c
  run_cpp
  log "gate: C and C++ line and branch coverage is complete"
}

run_rust() {
  resolve_llvm
  require_command cargo
  clean_dir rust
  mkdir -p "$out/rust/profraw" "$out/rust/process-profraw" "$out/rust/lcov" \
    "$out/rust/process-lcov"
  local manifest="$root/bindings/rust/Cargo.toml"
  export CARGO_TARGET_DIR="$out/rust/target"
  export RUSTFLAGS="${RUSTFLAGS:-} -C instrument-coverage"
  export LLVM_PROFILE_FILE="$out/rust/profraw/%p-%m.profraw"
  run cargo test --manifest-path "$manifest" --all-targets --locked \
    -- --skip cross_process
  run env LLVM_PROFILE_FILE="$out/rust/process-profraw/%p-%m.profraw" \
    cargo test --manifest-path "$manifest" --test shm_rust --locked \
    cross_process
  run cargo test --manifest-path "$manifest" --all-targets --locked \
    --no-run --message-format=json >"$out/rust/build.json"
  "$python_bin" "$root/tools/coverage/rust_test_binaries.py" \
    "$out/rust/build.json" >"$out/rust/executables.txt"
  local binaries=()
  local line
  while IFS= read -r line; do
    binaries+=("$line")
  done <"$out/rust/executables.txt"
  ((${#binaries[@]})) || die "cargo produced no test executables"
  local profiles=("$out/rust/profraw"/*.profraw)
  [[ -e ${profiles[0]} ]] || die "cargo produced no profile data"
  run "$llvm_profdata" merge -sparse "${profiles[@]}" \
    -o "$out/rust/merged.profdata"
  local binary
  for binary in "${binaries[@]}"; do
    run "$llvm_cov" export -format=lcov \
      -instr-profile="$out/rust/merged.profdata" \
      "$binary" >"$out/rust/lcov/$(basename "$binary").info"
  done
  local lcovs=("$out/rust/lcov"/*.info)
  "$python_bin" "$summary_tool" --label rust-unit --root "$root" \
    --lcov "${lcovs[@]}" --include '^bindings/rust/src/' \
    --require-data --min-lines 0 \
    --json "$out/rust/summary.json" --text "$out/rust/summary.txt"
  local process_profiles=("$out/rust/process-profraw"/*.profraw)
  [[ -e ${process_profiles[0]} ]] ||
    die "Rust process tests produced no profile data"
  run "$llvm_profdata" merge -sparse "${process_profiles[@]}" \
    -o "$out/rust/process.profdata"
  for binary in "${binaries[@]}"; do
    run "$llvm_cov" export -format=lcov \
      -instr-profile="$out/rust/process.profdata" \
      "$binary" >"$out/rust/process-lcov/$(basename "$binary").info"
  done
  local process_lcovs=("$out/rust/process-lcov"/*.info)
  "$python_bin" "$summary_tool" --label rust-process --root "$root" \
    --lcov "${process_lcovs[@]}" --include '^bindings/rust/src/' \
    --require-data --min-lines 0 \
    --json "$out/rust/process-summary.json" \
    --text "$out/rust/process-summary.txt"
}

# Run the C# lane in a subshell: it exports MPMC_EXPECT_ATOMIC_ABI and the
# DOTNET_* switches, and those must not leak into the later Python lane, whose
# benchmark selftest asserts on the exact inherited MPMC_* environment.
run_csharp() (
  resolve_llvm
  require_command dotnet
  clean_dir csharp
  local native="$out/csharp/native"
  mkdir -p "$native"
  local library
  local shared_flags=()
  if [[ $platform == Darwin ]]; then
    library="$native/libmpmc_testing.dylib"
    shared_flags=(-dynamiclib)
    export MPMC_EXPECT_ATOMIC_ABI=4
  else
    library="$native/libmpmc_testing.so"
    shared_flags=(-shared -fPIC)
  fi
  run "$cc" -O0 "${shared_flags[@]}" -DMPMC_SHM_TESTING=1 \
    -I"$root/bindings/c/include" -I"$root/bindings/c/test_support" \
    "$root/bindings/c/src/mpmc.c" "$root/bindings/c/src/mpmc_shm.c" \
    -o "$library"
  export DOTNET_CLI_TELEMETRY_OPTOUT=1
  export DOTNET_NOLOGO=1
  local project="$root/bindings/csharp/Mpmc.Lean.Tests/Mpmc.Lean.Tests.csproj"
  local unit_dir="$out/csharp/unit"
  local process_dir="$out/csharp/process"
  run env MPMC_LIBRARY_PATH="$library" \
    dotnet test "$project" -c Release --nologo \
    --collect:"XPlat Code Coverage" --results-directory "$unit_dir" \
    --filter "FullyQualifiedName!~ProcessTests"
  run env MPMC_LIBRARY_PATH="$library" \
    dotnet test "$project" -c Release --nologo \
    --collect:"XPlat Code Coverage" --results-directory "$process_dir" \
    --filter "FullyQualifiedName~ProcessTests"
  local unit_report=
  local process_report=
  while IFS= read -r report; do
    unit_report=$report
    break
  done < <(find "$unit_dir" -name 'coverage.cobertura.xml' -type f | sort)
  while IFS= read -r report; do
    process_report=$report
    break
  done < <(find "$process_dir" -name 'coverage.cobertura.xml' -type f | sort)
  [[ -n $unit_report ]] || die "coverlet produced no unit Cobertura report"
  [[ -n $process_report ]] || die "coverlet produced no process Cobertura report"
  "$python_bin" "$summary_tool" --label csharp --root "$root" \
    --cobertura "$unit_report" \
    --include '^bindings/csharp/Mpmc\.Lean/' \
    --exclude '/(bin|obj)/' \
    --require-data --min-lines 0 \
    --json "$out/csharp/summary.json" --text "$out/csharp/summary.txt"
  "$python_bin" "$summary_tool" --label csharp-process --root "$root" \
    --cobertura "$process_report" \
    --include '^bindings/csharp/Mpmc\.Lean/' \
    --exclude '/(bin|obj)/' \
    --require-data --min-lines 0 \
    --json "$out/csharp/process-summary.json" \
    --text "$out/csharp/process-summary.txt"
)

run_python() {
  require_command "$python_bin"
  local coverage_bin="$quality_tools/coverage-venv/bin/coverage"
  [[ -x $coverage_bin ]] ||
    die "missing $coverage_bin; run tools/coverage.sh install"
  clean_dir python
  mkdir -p "$out/python/site"
  local rc="$out/python/coveragerc"
  cat >"$rc" <<EOF
[run]
branch = True
parallel = True
data_file = $out/python/.coverage
source = $root/tools

[report]
show_missing = False
EOF
  cp "$root/tools/coverage/sitecustomize.py.txt" "$out/python/site/sitecustomize.py"
  "$coverage_bin" erase --rcfile="$rc"
  (
    export PATH="$quality_tools/coverage-venv/bin:$quality_tools/bin:$quality_tools/venv/bin:$PATH"
    export COVERAGE_PROCESS_START="$rc"
    export COVERAGE_FILE="$out/python/.coverage"
    export PYTHONPATH="$out/python/site${PYTHONPATH:+:$PYTHONPATH}"
    require_command ruff
    run "$python_bin" "$root/tools/check_analyzer_set.py" --selftest
    run "$python_bin" "$root/tools/check_ci_guards.py" --selftest
    run "$python_bin" "$root/tools/check_codeql_alerts.py" --selftest
    run "$python_bin" "$root/tools/check_config.py" --selftest
    run "$python_bin" "$root/tools/check_docs.py" --selftest
    run "$python_bin" "$root/tools/check_embedded_python.py" --selftest
    run "$python_bin" "$root/tools/check_yaml_shell.py" --selftest
    run "$python_bin" "$root/tools/check_docs.py"
    run "$python_bin" "$root/tools/document_reference.py"
    run "$python_bin" "$root/tools/parse_nats_varz.py" --selftest
    run "$python_bin" "$root/tools/summarize_large_compare.py" --selftest
    run "$python_bin" "$root/tools/bench_large_compare.py" --selftest
    run "$python_bin" "$root/tools/coverage_summary.py" --selftest
    run "$python_bin" "$root/tools/coverage_summary.py" --policy-selftest
    run "$python_bin" "$root/tools/release.py" --selftest
    run "$root/tools/test_bench_summary.sh"
  )
  "$coverage_bin" combine --rcfile="$rc"
  "$coverage_bin" xml --rcfile="$rc" -o "$out/python/cobertura.xml"
  "$python_bin" "$summary_tool" --label python --root "$root" \
    --cobertura "$out/python/cobertura.xml" \
    --include '^tools/[a-z_0-9]+\.py$' \
    --require-data --min-lines 0 \
    --json "$out/python/summary.json" --text "$out/python/summary.txt"
}

lean_policy() {
  cat <<'EOF'
coverage: Lean is not measured.  Lean 4.36.0 has no line or branch
instrumentation, so no percentage is reported.  The executable reference model,
kernel interpreter, differential trace model, and C renderer are tested by
`lake exe mpmc-lean-tests` (Mpmc/Test.lean); proof terms, proof-support helpers,
and generated traces are excluded.  Policy and exclusions are recorded in
docs/operations/coverage.md.
EOF
}

shell_dispositions() {
  cat <<'EOF'
tools/bench_csharp.sh|benchmark|manual C# SafeHandle benchmark driver; no correctness gate
tools/bench_large_objects.sh|benchmark|manual large-object benchmark driver; LARGE=1 is opt-in
tools/bench_shm.sh|benchmark|manual shared-memory benchmark driver; preregistered runs are opt-in
tools/check_shm_atomics.sh|gate runner|executed by python3 tools/check_ci_guards.py atomics in CI
tools/clang_format.sh|gate runner|executed by the pinned clang-format step in the Quality workflow
tools/coverage.sh|gate runner|runs the 100% C/C++ merge gate and self-checks with tools/coverage.sh selftest
tools/coverage/rust_branch.sh|gate runner|executed by the Rust branch coverage lane in CI
tools/install.sh|integration|exercised by the install steps in the Linux, macOS, and release workflows
tools/pack_csharp.sh|integration|invoked by tools/package_smoke.sh and the C# package lane
tools/package_rust.sh|integration|exercised by the Linux, macOS, and release workflows
tools/package_smoke.sh|executable test|packaging integration test run by the Linux and macOS workflows
tools/quality.sh|gate runner|executed by the Quality workflow
tools/quality/gcc_compile.sh|gate runner|executed by tools/quality.sh and therefore the Quality workflow
tools/quality/lane_lock.sh|gate runner|selftest run by tools/quality.sh; exec wrapper serializes the container lanes
tools/quality/linux_clang_tidy.sh|gate runner|executed by tools/quality.sh and therefore the Quality workflow
tools/quality/linux_run.sh|gate runner|executed by tools/quality.sh and therefore the Quality workflow
tools/quality/install_tools.sh|gate runner|executed by the Quality workflow setup step
tools/test_bench_summary.sh|executable test|fixture assertions run in the Python coverage lane and CI
tools/test_csharp.sh|executable test|runs the Bazel NUnit suite in the Linux and macOS workflows
tools/test_csharp_negative.sh|executable test|negative-fixture builds run by tools/test_csharp.sh and tools/test_csharp_static.sh
tools/test_csharp_publish.sh|executable test|publish trim/SingleFile analyzer test run by tools/test_csharp_static.sh
tools/test_csharp_static.sh|executable test|formatting, negative fixture, and publish checks run in CI
tools/verify_cbmc.sh|gate runner|CBMC proof runner executed by the CI verification lane
EOF
}

shell_policy() {
  local tracked listed
  printf '%s\n' \
    'coverage: shell line and branch coverage is not measured.' \
    'Each tracked tools/**/*.sh script has exactly one disposition below.' \
    'The disposition names the executable test or gate that runs it, or the' \
    'concrete reason it is an operational entry point. There is no blanket' \
    'tools/*.sh exclusion, and this list is checked against git ls-files.'
  printf '%-40s %-14s %s\n' script disposition 'executable check or reason'
  while IFS='|' read -r path disposition reason; do
    [[ -n $path ]] || continue
    printf '%-40s %-14s %s\n' "$path" "$disposition" "$reason"
  done < <(shell_dispositions)
  if ! command -v git >/dev/null 2>&1 ||
    ! git -C "$root" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    return 0
  fi
  tracked=$(git -C "$root" ls-files 'tools/*.sh' 'tools/**/*.sh' | LC_ALL=C sort)
  listed=$(shell_dispositions | cut -d'|' -f1 | LC_ALL=C sort)
  if [[ $tracked != "$listed" ]]; then
    printf '%s\n' \
      'coverage: shell dispositions drifted from the tracked scripts; update' \
      'coverage: tools/coverage.sh and docs/operations/coverage.md exactly.' >&2
    comm -3 <(printf '%s\n' "$tracked") <(printf '%s\n' "$listed") >&2 || true
    die "shell disposition drift"
  fi
}

install_tools() {
  local venv="$quality_tools/coverage-venv"
  mkdir -p "$quality_tools"
  run "$python_bin" -m venv "$venv"
  run "$venv/bin/pip" install --disable-pip-version-check --no-cache-dir \
    --timeout 60 --retries 5 \
    --requirement "$root/tools/coverage/requirements.txt"
  run "$venv/bin/coverage" --version
}

selftest_c() {
  local name=$1
  local c_root=$2
  local dir=$3
  (
    COVERAGE_SELFTEST_C_ROOT="$c_root" \
      COVERAGE_SELFTEST_C_SOURCES="$c_root/bindings/c/src/$name.c" \
      COVERAGE_SELFTEST_C_INCLUDE='^bindings/c/src/' \
      COVERAGE_SELFTEST_C_GAP_SET="$dir/c-$name-gaps.txt" \
      COVERAGE_SELFTEST_C_GENERATED="$dir/empty-generated.txt" \
      run_c
  )
}

selftest_cpp() {
  local name=$1
  local cpp_root=$2
  local dir=$3
  (
    COVERAGE_SELFTEST_CPP_ROOT="$cpp_root" \
      COVERAGE_SELFTEST_CPP_SOURCE="$cpp_root/bindings/cpp/include/$name.cpp" \
      COVERAGE_SELFTEST_CPP_INCLUDE='^bindings/cpp/' \
      COVERAGE_SELFTEST_CPP_GAP_SET="$dir/cpp-$name-gaps.txt" \
      run_cpp
  )
}

# The selftest drives the real run_c/run_cpp lane code against uncovered
# fixtures.  Dropping a threshold or the missed-item gate from either lane
# therefore fails this selftest, instead of leaving a green fixture-only test.
selftest() {
  resolve_llvm
  clean_dir selftest
  local dir="$out/selftest"
  local c_root="$dir/c"
  local cpp_root="$dir/cpp"
  mkdir -p "$c_root/bindings/c/src" "$cpp_root/bindings/cpp/include"
  : >"$dir/empty-generated.txt"
  local name
  for name in partial full branch; do
    cp "$root/tools/coverage/selftest/$name.c.txt" \
      "$c_root/bindings/c/src/$name.c"
    cp "$root/tools/coverage/selftest/$name.c.txt" \
      "$cpp_root/bindings/cpp/include/$name.cpp"
    printf 'bindings/c/src/%s.c:1-9999:selftest fixture\n' "$name" \
      >"$dir/c-$name-gaps.txt"
    printf 'bindings/cpp/include/%s.cpp:1-9999:selftest fixture\n' "$name" \
      >"$dir/cpp-$name-gaps.txt"
  done
  # The negative fixtures must fail through the real lane code, so dropping a
  # threshold or a missed-item gate from run_c/run_cpp fails this selftest.
  for name in partial branch; do
    local kind=line
    local lane_status=0
    local lane_stderr=
    if [[ $name == branch ]]; then
      kind=branch
    fi
    lane_stderr=$(selftest_c "$name" "$c_root" "$dir" 2>&1 >/dev/null) ||
      lane_status=$?
    if ((lane_status == 0)); then
      die "selftest: the uncovered $name C fixture passed the C lane"
    fi
    if [[ $lane_stderr != *"bindings/c/src/$name.c:"*":$kind"* ]]; then
      printf '%s\n' "$lane_stderr" >&2
      die "selftest: the $name C fixture failed without naming :$kind"
    fi
    log "selftest: the uncovered $name C fixture failed the C lane with exit $lane_status and named :$kind"
    lane_status=0
    lane_stderr=$(selftest_cpp "$name" "$cpp_root" "$dir" 2>&1 >/dev/null) ||
      lane_status=$?
    if ((lane_status == 0)); then
      die "selftest: the uncovered $name C++ fixture passed the C++ lane"
    fi
    if [[ $lane_stderr != *"$kind coverage"* ]]; then
      printf '%s\n' "$lane_stderr" >&2
      die "selftest: the $name C++ fixture failed without naming $kind coverage"
    fi
    if [[ $lane_stderr != *"bindings/cpp/include/$name.cpp:"*":$kind"* ]]; then
      printf '%s\n' "$lane_stderr" >&2
      die "selftest: the $name C++ fixture failed without naming :$kind"
    fi
    log "selftest: the uncovered $name C++ fixture failed the C++ lane with exit $lane_status and named :$kind"
  done
  # The complete selected report must fail even when the missed line sits
  # outside every declared gap range.  This is the regression guard for a
  # narrowed c-gaps.txt that would otherwise hide a lowered total.
  local outside_gap_status=0
  local outside_gap_stderr=
  printf 'bindings/c/src/partial.c:1-6:covered prologue only\n' \
    >"$dir/c-outside-gap-gaps.txt"
  outside_gap_stderr=$(
    COVERAGE_SELFTEST_C_ROOT="$c_root" \
      COVERAGE_SELFTEST_C_SOURCES="$c_root/bindings/c/src/partial.c" \
      COVERAGE_SELFTEST_C_INCLUDE='^bindings/c/src/' \
      COVERAGE_SELFTEST_C_GAP_SET="$dir/c-outside-gap-gaps.txt" \
      COVERAGE_SELFTEST_C_GENERATED="$dir/empty-generated.txt" \
      run_c 2>&1 >/dev/null
  ) || outside_gap_status=$?
  if ((outside_gap_status == 0)); then
    die "selftest: an uncovered C line outside the declared gap set passed the C lane"
  fi
  if [[ $outside_gap_stderr != *"line coverage"* ]]; then
    printf '%s\n' "$outside_gap_stderr" >&2
    die "selftest: the outside-gap C fixture failed without naming line coverage"
  fi
  log "selftest: the complete C report rejected a miss outside the declared gap set with exit $outside_gap_status"
  # The same guard applies to the C++ report: a narrowed cpp-gaps.txt cannot
  # hide a lowered total because the complete selected report still applies
  # the 100% thresholds.
  local cpp_outside_gap_status=0
  local cpp_outside_gap_stderr=
  printf 'bindings/cpp/include/partial.cpp:1-6:covered prologue only\n' \
    >"$dir/cpp-outside-gap-gaps.txt"
  cpp_outside_gap_stderr=$(
    COVERAGE_SELFTEST_CPP_ROOT="$cpp_root" \
      COVERAGE_SELFTEST_CPP_SOURCE="$cpp_root/bindings/cpp/include/partial.cpp" \
      COVERAGE_SELFTEST_CPP_INCLUDE='^bindings/cpp/' \
      COVERAGE_SELFTEST_CPP_GAP_SET="$dir/cpp-outside-gap-gaps.txt" \
      run_cpp 2>&1 >/dev/null
  ) || cpp_outside_gap_status=$?
  if ((cpp_outside_gap_status == 0)); then
    die "selftest: an uncovered C++ line outside the declared gap set passed the C++ lane"
  fi
  if [[ $cpp_outside_gap_stderr != *"line coverage"* ]]; then
    printf '%s\n' "$cpp_outside_gap_stderr" >&2
    die "selftest: the outside-gap C++ fixture failed without naming line coverage"
  fi
  log "selftest: the complete C++ report rejected a miss outside the declared gap set with exit $cpp_outside_gap_status"
  # The fully covered control fixture must pass both lanes unchanged.
  selftest_c full "$c_root" "$dir" ||
    die "selftest: the fully covered C fixture failed the C lane"
  selftest_cpp full "$cpp_root" "$dir" ||
    die "selftest: the fully covered C++ fixture failed the C++ lane"
  log "selftest: the fully covered fixtures passed both lanes"
  # R-0020: the gate must fail closed while a suppression file exists.  Drive
  # the real run_gate entry point with a temporary root so removing or
  # reordering the check inside the gate fails this selftest.
  local suppression_root="$dir/suppression-root"
  mkdir -p "$suppression_root/tools/coverage"
  : >"$suppression_root/tools/coverage/suppressions.txt"
  local suppression_status=0
  local suppression_output
  suppression_output=$(
    COVERAGE_SELFTEST_GATE_ROOT="$suppression_root" \
      COVERAGE_SELFTEST_C_ROOT="$suppression_root" \
      run_gate 2>&1 >/dev/null
  ) || suppression_status=$?
  if ((suppression_status == 0)); then
    die "selftest: a suppressions.txt file passed the C fail-closed gate"
  fi
  if [[ $suppression_output != *"tools/coverage/suppressions.txt must not exist"* ]]; then
    printf '%s\n' "$suppression_output" >&2
    die "selftest: the C fail-closed gate did not name the suppression file"
  fi
  log "selftest: the gate rejected a C coverage suppression file as expected"
  "$python_bin" "$summary_tool" --selftest
  "$python_bin" "$summary_tool" --policy-selftest
  "$python_bin" "$missed_gate" --selftest
  log "selftest: ok"
}

toolchain_info() {
  COVERAGE_TOOLCHAIN_CHECK=1 resolve_llvm
  printf 'coverage: pinned LLVM %s\n' "$(pinned_llvm_version)"
  printf 'coverage: clang %s\n' "$("$cc" --version | head -1)"
  printf 'coverage: llvm-cov %s\n' "$("$llvm_cov" --version | head -1)"
  printf 'coverage: llvm-profdata %s\n' "$("$llvm_profdata" --version | head -1)"
}

command=${1:-all}
if [[ $command == selftest ]]; then
  selftest_active=1
fi
case "$command" in
  all)
    rm -rf "$out"
    run_c
    run_cpp
    run_rust
    run_csharp
    run_python
    lean_policy >&2
    shell_policy >&2
    ;;
  c)
    run_c
    ;;
  policy)
    require_no_c_suppressions "$root"
    log "policy: no C coverage suppressions"
    ;;
  gate)
    run_gate
    ;;
  cpp)
    run_cpp
    ;;
  toolchain)
    toolchain_info
    ;;
  rust)
    run_rust
    ;;
  csharp)
    run_csharp
    ;;
  python)
    run_python
    ;;
  lean)
    lean_policy
    ;;
  shell)
    shell_policy
    ;;
  install)
    install_tools
    ;;
  selftest)
    selftest
    ;;
  clean)
    rm -rf "$out"
    log "removed $out"
    ;;
  help | -h | --help)
    usage
    ;;
  *)
    usage >&2
    die "unknown command: $command"
    ;;
esac
