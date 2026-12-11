#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Run the pinned source-quality checks that do not require a compiler.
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

printf '== documentation structure and links\n'
python3 tools/check_docs.py --selftest
python3 tools/check_docs.py

printf 'quality: all checks passed\n'
