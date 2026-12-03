#!/usr/bin/env bash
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
  editorconfig-checker
  gersemi
  lychee
  markdownlint-cli2
  mypy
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

sh_files=()
while IFS= read -r file; do sh_files+=("$file"); done < <(git ls-files '*.sh')
md_files=()
while IFS= read -r file; do md_files+=("$file"); done < <(git ls-files '*.md')
yml_files=()
while IFS= read -r file; do yml_files+=("$file"); done < <(git ls-files '*.yml' '*.yaml')
toml_files=()
while IFS= read -r file; do toml_files+=("$file"); done < <(git ls-files '*.toml')
cmake_files=()
while IFS= read -r file; do cmake_files+=("$file"); done < <(
  git ls-files | grep -E '(^|/)CMakeLists\.txt$|\.cmake$'
)
bazel_files=()
while IFS= read -r file; do bazel_files+=("$file"); done < <(
  git ls-files | grep -E '(^|/)(BUILD(\.bazel)?|MODULE\.bazel|WORKSPACE(\.bazel)?|.*\.bzl)$'
)
tracked_files=()
while IFS= read -r file; do tracked_files+=("$file"); done < <(git ls-files)

printf '== shell\n'
shellcheck -x "${sh_files[@]}"
shfmt -d -i 2 -ci "${sh_files[@]}"

printf '== actions\n'
actionlint -no-color -shellcheck "$(command -v shellcheck)"
zizmor --offline --strict-collection --format plain .github
yamllint -f parsable "${yml_files[@]}"

printf '== starlark\n'
buildifier -mode=check -lint=warn "${bazel_files[@]}"

printf '== markdown and text\n'
markdownlint-cli2 --no-globs "${md_files[@]}"
lychee --offline --no-progress --include-fragments=anchor-only "${md_files[@]}"
typos "${tracked_files[@]}"
# Language formatters own indentation; keep the hygiene checks.
editorconfig-checker -disable-indent-size -no-color "${tracked_files[@]}"

printf '== python\n'
python3 tools/check_embedded_python.py
ruff check tools
ruff format --check tools
mypy

printf '== toml, cmake, and structured config\n'
taplo fmt --check "${toml_files[@]}"
taplo lint --no-schema "${toml_files[@]}"
# The installed CMake package files are shell-expanded heredocs in
# tools/install.sh, not tracked CMake inputs.  Every tracked CMakeLists.txt
# and *.cmake file is formatted here.
if ((${#cmake_files[@]} == 0)); then
  echo "quality: no tracked CMake inputs found" >&2
  exit 1
fi
gersemi --check --diff --safe "${cmake_files[@]}"
python3 tools/check_config.py

printf '== documentation links\n'
python3 tools/check_docs.py

printf 'quality: all checks passed\n'
