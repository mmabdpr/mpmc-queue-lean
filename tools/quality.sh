#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Run the pinned source-quality checks, including the containerized GCC 13
# compile lane that approximates the hosted GCC build.
#
# Install the tools once with tools/quality/install_tools.sh.  The check
# commands are also used directly by the CI quality job.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"

quality_tools="${QUALITY_TOOLS_DIR:-$root/.quality-tools}"
if [[ -d "$quality_tools" ]]; then
  export PATH="$quality_tools/bin:$quality_tools/venv/bin:$quality_tools/node/node_modules/.bin:$PATH"
fi

required=(
  actionlint
  buildifier
  cargo-audit
  editorconfig-checker
  gersemi
  lychee
  markdownlint-cli2
  mypy
  npm
  pip-audit
  prettier
  reuse
  ruff
  shellcheck
  shfmt
  taplo
  typos
  yamllint
  zizmor
)
for tool in "${required[@]}"; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "quality: missing $tool; run tools/quality/install_tools.sh" >&2
    exit 1
  fi
done

cargo_audit_version=$(cargo-audit --version)
if [[ "$cargo_audit_version" != 'cargo-audit 0.23.0' ]]; then
  echo "quality: cargo-audit reported '$cargo_audit_version', expected 0.23.0" >&2
  exit 1
fi

pip_audit_version=$(pip-audit --version)
if [[ "$pip_audit_version" != 'pip-audit 2.10.1' ]]; then
  echo "quality: pip-audit reported '$pip_audit_version', expected 2.10.1" >&2
  exit 1
fi

workdir=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-quality.XXXXXX")
trap 'rm -rf "$workdir"' EXIT
tracked_list="$workdir/tracked"

# Enumerate once and fail closed.  Process substitution would hide the Git
# status, and an incomplete list would silently narrow every check below.
if ! git ls-files -z >"$tracked_list"; then
  echo "quality: git ls-files failed; refusing to run a partial check" >&2
  exit 1
fi
tracked_files=()
while IFS= read -r -d '' file; do
  tracked_files+=("$file")
done <"$tracked_list"
if ((${#tracked_files[@]} == 0)); then
  echo "quality: git ls-files returned no tracked files" >&2
  exit 1
fi

is_bazel_file() {
  case "${1##*/}" in
    BUILD | MODULE.bazel | WORKSPACE | *.bazel | *.bzl) return 0 ;;
  esac
  return 1
}

# YAML inputs are every `.yml`/`.yaml` file plus the extensionless YAML
# configuration basenames the analyzer manifest owns.  The basename match keeps
# a nested `.clang-format` or `.yamllint` scanned here, so the manifest does not
# claim coverage that this lane never runs.  `cmake/.gersemirc` stays an exact
# path because `.gersemirc` is only YAML in that location.
is_yaml_file() {
  case "$1" in
    *.yml | *.yaml | cmake/.gersemirc) return 0 ;;
  esac
  case "${1##*/}" in
    .yamllint | .clang-format | .clang-tidy) return 0 ;;
  esac
  return 1
}

# The suppression scan covers exactly the first-party C/C++ inventory that
# tools/clang_tidy.py analyzes: its FIRST_PARTY_PREFIXES and FILTER_SUFFIXES
# selectors, so a third-party or SDK path never enters the gate and no
# first-party source escapes it.
is_first_party_c_source() {
  case "$1" in
    bindings/* | examples/* | bench/* | verification/* | tests/*) ;;
    *) return 1 ;;
  esac
  case "$1" in
    *.c | *.cc | *.cpp | *.cxx | *.h | *.hh | *.hpp | *.hxx | *.inc) return 0 ;;
  esac
  return 1
}

# Representative-path self-test: any .bazel file (not only the two conventional
# BUILD.bazel/WORKSPACE.bazel names) is a Starlark input, while other suffixes
# stay out.
for bazel_fixture in BUILD WORKSPACE MODULE.bazel BUILD.bazel custom.bazel tools/defs.bzl; do
  if ! is_bazel_file "$bazel_fixture"; then
    echo "quality: Bazel selector rejected $bazel_fixture" >&2
    exit 1
  fi
done
for non_bazel_fixture in custom.txt BUILD.lock notes.bazel.txt; do
  if is_bazel_file "$non_bazel_fixture"; then
    echo "quality: Bazel selector accepted $non_bazel_fixture" >&2
    exit 1
  fi
done

# Representative-path self-test: extensionless YAML configuration basenames
# are selected at any depth, while lookalike names stay out.
for yaml_fixture in .yamllint .clang-format .clang-tidy \
  nested/.yamllint nested/.clang-format nested/.clang-tidy \
  cmake/.gersemirc config.yml; do
  if ! is_yaml_file "$yaml_fixture"; then
    echo "quality: YAML selector rejected $yaml_fixture" >&2
    exit 1
  fi
done
for non_yaml_fixture in .clang-format.bak nested/.clang-tidy-extra notes.txt \
  tools/quality.sh; do
  if is_yaml_file "$non_yaml_fixture"; then
    echo "quality: YAML selector accepted $non_yaml_fixture" >&2
    exit 1
  fi
done

# Representative-path self-test: the suppression scan selects first-party C and
# C++ sources and headers at any depth, while non-C/C++, out-of-prefix, and
# lookalike paths stay out.
for c_fixture in bindings/c/src/mpmc_shm.c bindings/c/include/mpmc.h \
  bindings/c/include/mpmc/detail/kernel.inc examples/cpp/example_format.h \
  bench/shm/bench_common.h tests/consumer/main.cpp \
  verification/cbmc/kernel_fifo.c; do
  if ! is_first_party_c_source "$c_fixture"; then
    echo "quality: C/C++ selector rejected $c_fixture" >&2
    exit 1
  fi
done
for non_c_fixture in bindings/c/src/mpmc_shm.cmake bindings/rust/src/lib.rs \
  docs/operations/quality.md tools/clang_tidy.py \
  external/bindings/c/src/a.c nested/tests/consumer/main.c; do
  if is_first_party_c_source "$non_c_fixture"; then
    echo "quality: C/C++ selector accepted $non_c_fixture" >&2
    exit 1
  fi
done

shell_files=()
markdown_files=()
yaml_files=()
toml_files=()
cmake_files=()
bazel_files=()
cargo_lockfiles=()
for file in "${tracked_files[@]}"; do
  case "$file" in
    *.sh | *.bash)
      shell_files+=("$file")
      ;;
    *.md)
      markdown_files+=("$file")
      ;;
    *.toml)
      toml_files+=("$file")
      ;;
    *Cargo.lock)
      cargo_lockfiles+=("$file")
      ;;
  esac
  if is_yaml_file "$file"; then
    yaml_files+=("$file")
  fi
  base="${file##*/}"
  case "$base" in
    CMakeLists.txt | CMakeLists.txt.in | *.cmake | *.cmake.in)
      cmake_files+=("$file")
      ;;
  esac
  if is_bazel_file "$base"; then
    bazel_files+=("$file")
  fi
done

# Sourced shell inputs carry no `.sh` suffix.  Recognise the ShellCheck
# directive instead of hard-coding one path, then require the inputs this
# repository is known to source so a deleted directive cannot drop them.
for file in "${tracked_files[@]}"; do
  case "$file" in
    *.sh | *.bash) continue ;;
  esac
  if ! first_line=$(head -n 1 -- "$file"); then
    echo "quality: cannot read tracked file $file" >&2
    exit 1
  fi
  if [[ "$first_line" == '# shellcheck shell='* ]]; then
    shell_files+=("$file")
  fi
done
required_shell_inputs=(tools/quality/toolchains.env)
required_yaml_inputs=(.yamllint .clang-format .clang-tidy cmake/.gersemirc)
required_cmake_inputs=(
  cmake/mpmcConfig.cmake.in
  cmake/mpmcConfigVersion.cmake.in
)
required_cargo_lockfiles=(
  bindings/rust/Cargo.lock
  examples/rust/Cargo.lock
  bench/large_compare/iceoryx2/Cargo.lock
  bench/comparators/iceoryx2/Cargo.lock
)
require_input() {
  local needle="$1" item
  shift
  for item in "$@"; do
    if [[ "$item" == "$needle" ]]; then
      return 0
    fi
  done
  echo "quality: required input $needle is not covered" >&2
  return 1
}
for required_input in "${required_shell_inputs[@]}"; do
  require_input "$required_input" "${shell_files[@]}" || exit 1
done
for required_input in "${required_yaml_inputs[@]}"; do
  require_input "$required_input" "${yaml_files[@]}" || exit 1
done
for required_input in "${required_cmake_inputs[@]}"; do
  require_input "$required_input" "${cmake_files[@]}" || exit 1
done
for required_input in "${required_cargo_lockfiles[@]}"; do
  require_input "$required_input" "${cargo_lockfiles[@]}" || exit 1
done

if ((${#shell_files[@]} == 0 || ${#markdown_files[@]} == 0 ||
  ${#yaml_files[@]} == 0 || ${#cmake_files[@]} == 0 ||
  ${#cargo_lockfiles[@]} == 0)); then
  echo "quality: a tracked-file enumeration is empty" >&2
  exit 1
fi

printf '== analyzer set\n'
python3 tools/check_analyzer_set.py --selftest
python3 tools/check_analyzer_set.py

# Analyzer suppressions must be exact and line-local, because a block- or
# file-scoped disable makes the analyzer gate fail open for a whole region: a
# new real diagnostic inside it is silently hidden.  A `NOLINTBEGIN`/
# `NOLINTEND` region fails here, and so does a bare `NOLINT`, which suppresses
# every check family and, written alone on a line, is the file-scoped form
# reviewers reach for.  An own-line `NOLINT(<checks>)` carries the same
# file-level intent.  A trailing `NOLINT(<checks>)` on a reviewed code line and
# every `NOLINTNEXTLINE` form stay permitted: each names its check and sits on
# the exact line it suppresses.  The scan is line-based and anchors on the
# `//`/`/*` that opens a comment, so prose that merely mentions `NOLINT` inside
# a wrapped block comment is not mistaken for a directive.
block_disable_scan() {
  local file pattern status=0 offenders
  local -a first_party_sources=()
  pattern='NOLINTBEGIN|NOLINTEND'
  pattern+='|(//|/\*)[[:space:]]*NOLINT([^(N]|$)'
  pattern+='|^[[:space:]]*(//|/\*)[[:space:]]*NOLINT\('
  for file in "${tracked_files[@]}"; do
    if is_first_party_c_source "$file"; then
      first_party_sources+=("$file")
    fi
  done
  if ((${#first_party_sources[@]} == 0)); then
    echo "quality: no first-party C/C++ sources to scan for block disables" >&2
    return 1
  fi
  offenders=$(grep -nHE -e "$pattern" -- "${first_party_sources[@]}") || status=$?
  if ((status == 1)); then
    return 0
  fi
  if ((status != 0)); then
    echo "quality: suppression scan failed to read first-party C/C++ sources" >&2
    return 1
  fi
  printf '%s\n' "$offenders"
  echo "quality: block- and file-scoped analyzer disables are forbidden;" >&2
  echo "quality: fix the code or add one reasoned NOLINTNEXTLINE(<check>)" >&2
  return 1
}

printf '== analyzer suppressions\n'
if ! output=$(block_disable_scan 2>&1); then
  printf '%s\n' "$output"
  exit 1
fi

printf '== container lane lock\n'
if ! output=$(bash tools/quality/lane_lock.sh --selftest 2>&1); then
  printf '%s\n' "$output"
  printf '%s\n' 'quality: the container-lane lock selftest failed' >&2
  exit 1
fi

# The hosted GCC 13 build is the backstop for GCC-only diagnostics; this lane
# reproduces it locally with the same flags.  A host without podman reports a
# visible skip (exit 77) instead of passing silently, because the macOS and
# Linux hosted Quality runners do not ship podman.  A present but unusable
# engine, a changed image, or any compiler diagnostic is a hard failure.
printf '== gcc 13 compile\n'
gcc_compile_status=0
gcc_compile_skipped=0
gcc_compile_output=$(bash tools/quality/gcc_compile.sh 2>&1) ||
  gcc_compile_status=$?
printf '%s\n' "$gcc_compile_output"
if ((gcc_compile_status == 77)); then
  gcc_compile_skipped=1
  printf '%s\n' 'quality: GCC 13 compile lane skipped (see message above)' >&2
elif ((gcc_compile_status == 75)); then
  printf '%s\n' 'quality: environment error: the GCC 13 compile lane could not acquire the host container-lane lock; rerun it alone after the peer lane finishes' >&2
  exit 75
elif ((gcc_compile_status != 0)); then
  printf '%s\n' 'quality: GCC 13 compile lane failed' >&2
  exit 1
fi

# Compiling for Linux is not evidence that a test behaves on Linux.  The
# regression this lane prevents passed the compilers on every platform and
# failed only when the binary executed.  It also compiles every classified
# test translation unit under bindings/c/tests and bindings/cpp/tests with
# the hosted strict warning set (including -Wshadow and -Wundef), so a
# shadowing declaration that only the hosted GCC 13 job caught fails here
# before delivery.  A new, renamed, or untracked test source in those trees
# fails closed instead of escaping the inventory; the host needs a Git
# checkout because it enumerates the tracked sources with git ls-files.  A
# host without podman reports a visible skip (exit 77) instead of passing
# silently.  On a host whose
# architecture differs from linux/amd64, a runtime that cannot start the
# pinned image at all (exec-format or platform error, i.e. no amd64 emulation)
# reports a loud, named skip (exit 77) too; the hosted x86_64 Quality job is
# the proof for that direction.  A present but unusable engine, a changed
# image, a probe that starts but reports the wrong architecture, or any
# failing case is a hard failure, so an unusable runtime can never masquerade
# as green and the lane never falls back to the host architecture.
printf '== linux amd64 test run\n'
linux_run_status=0
linux_run_skipped=0
linux_run_output=$(bash tools/quality/linux_run.sh 2>&1) ||
  linux_run_status=$?
printf '%s\n' "$linux_run_output"
if ((linux_run_status == 77)); then
  linux_run_skipped=1
  printf '%s\n' 'quality: Linux amd64 test lane skipped (see message above)' >&2
elif ((linux_run_status == 75)); then
  printf '%s\n' 'quality: environment error: the Linux amd64 test lane could not acquire the host container-lane lock; rerun it alone after the peer lane finishes' >&2
  exit 75
elif ((linux_run_status != 0)); then
  printf '%s\n' 'quality: Linux amd64 test lane failed' >&2
  exit 1
fi

# The hosted C/C++ static-analysis job runs clang-tidy on Linux with the glibc
# header model.  This lane reproduces that model locally in the same pinned
# image as the GCC lane and applies the same reviewed profiles and
# include-cleaner baseline.  A host without podman reports a visible skip (exit
# 77) and the final gate summary names the skipped lane, so the Darwin-only
# analyzer run cannot pass silently.  A present but unusable engine, a changed
# image, a changed tool version, or any diagnostic is a hard failure.
printf '== linux clang-tidy\n'
linux_clang_tidy_status=0
linux_clang_tidy_skipped=0
linux_clang_tidy_output=$(bash tools/quality/linux_clang_tidy.sh 2>&1) ||
  linux_clang_tidy_status=$?
printf '%s\n' "$linux_clang_tidy_output"
if ((linux_clang_tidy_status == 77)); then
  linux_clang_tidy_skipped=1
  printf '%s\n' 'quality: Linux clang-tidy lane skipped (see message above)' >&2
elif ((linux_clang_tidy_status == 75)); then
  printf '%s\n' 'quality: environment error: the Linux clang-tidy lane could not acquire the host container-lane lock; rerun it alone after the peer lane finishes' >&2
  exit 75
elif ((linux_clang_tidy_status != 0)); then
  printf '%s\n' 'quality: Linux clang-tidy lane failed' >&2
  exit 1
fi

printf '== dependency advisories\n'
# Every audit reads a committed lockfile.  cargo-audit 0.23.0 reads the
# lockfile instead of resolving it and has no `--locked` option, so pin each
# gate to the committed file and then compare the digests: an audit must never
# rewrite the file it inspects.
audit_inputs=(
  "${cargo_lockfiles[@]}"
  tools/quality/package-lock.json
  tools/quality/requirements.txt
)
digest_files() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$@"
  else
    shasum -a 256 "$@"
  fi
}
audit_digests_before=$(digest_files "${audit_inputs[@]}")
for lockfile in "${cargo_lockfiles[@]}"; do
  cargo-audit audit --file "$lockfile" --deny warnings
done
# Audit the committed npm lock without installing or rewriting it.  A low
# severity still fails: the quality toolchain is development-only, but an
# unreviewed advisory in it is not silently accepted.
(
  cd tools/quality
  npm audit --audit-level=low --package-lock-only --ignore-scripts --no-fund
)
# The hash-locked Python environment contains the complete transitive set, so
# audit the exact committed requirements without invoking pip's resolver.
pip-audit --require-hashes --disable-pip --strict --progress-spinner off \
  -r tools/quality/requirements.txt
audit_digests_after=$(digest_files "${audit_inputs[@]}")
if [[ "$audit_digests_before" != "$audit_digests_after" ]]; then
  echo "quality: a dependency audit changed a tracked lockfile" >&2
  exit 1
fi

# Fail-closed probes: both audit tools must reject malformed lock inputs
# instead of reporting success.
audit_selftest="$workdir/audit-selftest"
mkdir -p "$audit_selftest/npm"
printf '{"name":"audit-selftest","private":true}\n' \
  >"$audit_selftest/npm/package.json"
printf '{not json\n' >"$audit_selftest/npm/package-lock.json"
if (
  cd "$audit_selftest/npm"
  npm audit --audit-level=low --package-lock-only --ignore-scripts --no-fund \
    >/dev/null 2>&1
); then
  echo "quality: npm audit accepted a malformed lockfile" >&2
  exit 1
fi
printf 'not a requirement\n' >"$audit_selftest/malformed-requirements.txt"
if pip-audit --require-hashes --disable-pip --strict --progress-spinner off \
  -r "$audit_selftest/malformed-requirements.txt" >/dev/null 2>&1; then
  echo "quality: pip-audit accepted a malformed requirements file" >&2
  exit 1
fi

printf '== shell\n'
shellcheck -x "${shell_files[@]}"
shfmt -d -i 2 -ci "${shell_files[@]}"
# ShellCheck and shfmt must cover inline scripts too.  actionlint runs
# ShellCheck on workflow steps but cannot parse composite actions, and shfmt
# does not see either kind.  This checker extracts every run: scalar from the
# tracked workflows and composite actions and applies the same two commands.
python3 tools/check_yaml_shell.py --selftest
python3 tools/check_yaml_shell.py

printf '== actions\n'
actionlint -no-color -shellcheck "$(command -v shellcheck)"
zizmor --offline --strict-collection --format plain .github
# The extensionless .yamllint, .clang-format, and .clang-tidy files are YAML
# configuration at any depth; yamllint parses them with the same strict rules.
yamllint -f parsable "${yaml_files[@]}"

printf '== starlark\n'
buildifier -mode=check -lint=warn "${bazel_files[@]}"

printf '== markdown and text\n'
prettier --check "${markdown_files[@]}"
markdownlint-cli2 --no-globs "${markdown_files[@]}"
# Online external-link checking stays out of the required gate: remote link
# state is unbounded and transient, so a network timeout would fail unrelated
# changes.  The tracked Markdown is still checked offline, including local
# anchors, against the repository's own files.
lychee --offline --no-progress --include-fragments=anchor-only "${markdown_files[@]}"
typos "${tracked_files[@]}"
# Indentation is formatter-owned for languages with a pinned formatter (and for
# the generated lake manifest and verbatim license texts); .editorconfig scopes
# `indent_size = unset` to those files and still checks charset, line endings,
# final newlines, and trailing whitespace everywhere.
editorconfig-checker -no-color "${tracked_files[@]}"

printf '== licensing\n'
reuse lint

printf '== python\n'
python_files=()
for file in "${tracked_files[@]}"; do
  case "$file" in
    *.py)
      python_files+=("$file")
      ;;
  esac
done
if ((${#python_files[@]} == 0)); then
  echo "quality: git ls-files returned no tracked Python files" >&2
  exit 1
fi
python3 tools/check_embedded_python.py
ruff check "${python_files[@]}"
ruff format --check "${python_files[@]}"
mypy "${python_files[@]}"

printf '== toml, cmake, and structured config\n'
taplo fmt --check "${toml_files[@]}"
taplo lint --no-schema "${toml_files[@]}"
# Every tracked CMake input and every install template is parsed and checked.
# cmake/.gersemirc keeps the installed-package templates at the 2-space,
# 100-column layout that tools/install.sh renders; no region disables gersemi.
gersemi --check --diff --safe "${cmake_files[@]}"
python3 tools/check_config.py

printf '== coverage dispositions\n'
# The shell disposition table is a merge gate, not a report: every tracked
# tools/**/*.sh script needs exactly one row, and every row needs a script that
# is still tracked.  tools/coverage.sh owns that comparison, so run it here;
# otherwise drift only shows up when someone runs the check by hand, after the
# change has already landed.  On drift the check exits non-zero and prints the
# stray paths from `comm -3`: unindented paths are tracked scripts that need a
# row, tab-indented paths are rows whose script is no longer tracked.
if ! disposition_output=$(bash tools/coverage.sh shell 2>&1); then
  printf '%s\n' "$disposition_output" >&2
  printf '%s\n' \
    'quality: every tracked tools/**/*.sh script needs exactly one row in' \
    'quality: tools/coverage.sh shell_dispositions, and every row needs its' \
    'quality: script; add or remove the exact row and update' \
    'quality: docs/operations/coverage.md in the same change' >&2
  exit 1
fi

printf '== coverage policy\n'
# R-0020 is toolchain-independent: a suppressions.txt file must fail the gate
# even when the measured lane is delegated to CI or explicitly skipped locally.
if ! coverage_policy_output=$(bash tools/coverage.sh policy 2>&1); then
  printf '%s\n' "$coverage_policy_output" >&2
  printf '%s\n' 'quality: coverage suppression policy failed' >&2
  exit 1
fi

printf '== coverage gate\n'
# The 100% C and C++ merge gate is a required local check.  The pinned LLVM
# release defines the measured branch denominator, so a host without it reports
# a visible, named skip (exit 77) instead of silently measuring with another
# toolchain; the hosted Coverage (C and C++) job is the authoritative check.
# A hosted source-quality job sets QUALITY_COVERAGE_DELEGATED=1 because the
# measured denominator is only reproducible on the Apple arm64 baseline; that
# job still runs the toolchain-independent policy above, and the required
# Coverage (C and C++) and Rust branch coverage jobs run the measurement.
coverage_delegated=0
coverage_skipped=0
coverage_llvm_version=$(sed -n 's/^COVERAGE_LLVM_VERSION=//p' \
  tools/quality/toolchains.env | tail -1)
if [[ -z $coverage_llvm_version ]]; then
  printf '%s\n' \
    'quality: tools/quality/toolchains.env has no COVERAGE_LLVM_VERSION' >&2
  exit 1
fi
if [[ ${QUALITY_COVERAGE_DELEGATED:-0} == 1 ]]; then
  coverage_delegated=1
  printf 'quality: coverage measurement delegated to the hosted Coverage (C and C++) and Rust branch coverage jobs; this source job does not install LLVM %s\n' \
    "$coverage_llvm_version" >&2
else
  coverage_toolchain_status=0
  coverage_toolchain_output=$(
    COVERAGE_TOOLCHAIN_CHECK=1 bash tools/coverage.sh toolchain 2>&1
  ) || coverage_toolchain_status=$?
  if ((coverage_toolchain_status == 77)); then
    printf '%s\n' "$coverage_toolchain_output" >&2
    if [[ ${COVERAGE_ALLOW_SKIP:-0} != 1 ]]; then
      printf 'quality: coverage gate failed: the pinned LLVM %s toolchain is not available, so coverage did NOT run; install it (macOS: brew install llvm@23; Linux: the matching release archive) and set LLVM_BIN to its bin directory. See CONTRIBUTING.md Coverage. To run the remaining local checks on a host that cannot install it, set COVERAGE_ALLOW_SKIP=1; the hosted Coverage (C and C++) and Rust branch coverage CI jobs still enforce the gates.\n' \
        "$coverage_llvm_version" >&2
      exit 1
    fi
    coverage_skipped=1
    printf 'quality: COVERAGE DID NOT RUN (COVERAGE_ALLOW_SKIP=1): the pinned LLVM %s toolchain is not available, so the C/C++ and Rust line and branch coverage gates were not measured locally; install it (macOS: brew install llvm@23; Linux: the matching release archive) and set LLVM_BIN to its bin directory. See CONTRIBUTING.md Coverage. Unset COVERAGE_ALLOW_SKIP to fail closed. The hosted Coverage (C and C++) and Rust branch coverage CI jobs still enforce the gates.\n' \
      "$coverage_llvm_version" >&2
  elif ((coverage_toolchain_status != 0)); then
    printf '%s\n' "$coverage_toolchain_output" >&2
    printf '%s\n' 'quality: coverage toolchain check failed' >&2
    exit 1
  else
    printf '%s\n' "$coverage_toolchain_output"
    for coverage_command in selftest gate; do
      coverage_status=0
      coverage_output=$(bash tools/coverage.sh "$coverage_command" 2>&1) ||
        coverage_status=$?
      printf '%s\n' "$coverage_output"
      if ((coverage_status != 0)); then
        printf 'quality: coverage %s failed\n' "$coverage_command" >&2
        exit 1
      fi
    done
    # The Rust crate has a documented 100% line and branch target that only the
    # pinned nightly lane can measure.  Run it here so a local quality run cannot
    # pass without measuring it.  This section is sequential and starts after
    # the container lanes above, so it never overlaps a container-backed lane on
    # this host.
    printf '== rust branch coverage gate\n'
    rust_coverage_status=0
    rust_coverage_output=$(bash tools/coverage/rust_branch.sh 2>&1) ||
      rust_coverage_status=$?
    printf '%s\n' "$rust_coverage_output"
    if ((rust_coverage_status != 0)); then
      printf '%s\n' 'quality: Rust branch coverage failed' >&2
      exit 1
    fi
  fi
fi

printf '== documentation structure and links\n'
python3 tools/check_docs.py --selftest
python3 tools/check_docs.py

skipped_lanes=()
if ((gcc_compile_skipped)); then
  skipped_lanes+=('GCC 13 compile lane')
fi
if ((linux_clang_tidy_skipped)); then
  skipped_lanes+=('Linux clang-tidy lane')
fi
if ((linux_run_skipped)); then
  skipped_lanes+=('Linux amd64 test lane')
fi
if ((coverage_skipped)); then
  skipped_lanes+=("Coverage gates (LLVM ${coverage_llvm_version} and Rust branch)")
fi
if ((coverage_delegated)); then
  printf 'quality: coverage measurement delegated to the hosted Coverage (C and C++) and Rust branch coverage jobs\n'
fi
if ((${#skipped_lanes[@]} == 0)); then
  printf 'quality: all checks passed\n'
else
  skipped_summary=${skipped_lanes[0]}
  for ((lane = 1; lane < ${#skipped_lanes[@]}; lane++)); do
    skipped_summary+=" and ${skipped_lanes[lane]}"
  done
  printf 'quality: all checks passed (%s SKIPPED)\n' "$skipped_summary"
fi
