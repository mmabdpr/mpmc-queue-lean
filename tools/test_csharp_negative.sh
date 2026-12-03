#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# The scoped-callback safety claim is a compiler guarantee.  This project is
# intentionally excluded from the solution and is built once per negative case;
# each build must fail with that case's diagnostic.  A clean build, an
# unrelated compiler error, or a different diagnostic is a failure.  The
# undefined build first acts as a positive control, so a broken fixture cannot
# pass by failing for the wrong reason.
#
# A failure only counts when a compiler diagnostic names the fixture's
# Program.cs and falls inside that case's active preprocessor region.  The
# region bounds below are explicit metadata checked against the fixture, and
# every compiler error in the build must carry the case's allowed code,
# including errors from the referenced project or generated files.  A build
# that fails only with MSBuild/NETSDK errors is rejected because it has no
# parsed compiler diagnostic.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-csharp-negative.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

dotnet="${DOTNET:-dotnet}"
fixture="bindings/csharp/Mpmc.Lean.NegativeFixture/Mpmc.Lean.NegativeFixture.csproj"
fixture_source="bindings/csharp/Mpmc.Lean.NegativeFixture/Program.cs"

cases=(SPAN BORROW_RETURN BORROW_CAPTURE)
allowed=(
  'CS8352'
  'CS8352'
  'CS9108|CS8175'
)
regions=(
  '4 17'
  '19 29'
  '31 46'
)
descriptions=(
  'scoped ReadOnlySpan return'
  'scoped ShmBorrow return'
  'scoped ShmBorrow capture'
)

build_fixture() {
  local label="$1"
  shift
  "$dotnet" build "$fixture" \
    -c Debug \
    -t:Rebuild \
    -p:MpmcCSharpTesting=true \
    -p:OutputPath="${tmp}/${label}/bin/" \
    -warnaserror "$@"
}

# Print "start end" for the preprocessor region selected by one define.
region_for_define() {
  local define="$1"
  awk -v define="$define" '
    $0 == "#if " define || $0 == "#elif " define {
      active = 1
      start = NR + 1
      next
    }
    active && /^#(elif|else|endif)/ {
      print start " " NR - 1
      exit
    }
  ' "$fixture_source"
}

# Print "path<TAB>line<TAB>column<TAB>code" for each compiler error.
parse_diagnostics() {
  local log="$1" out="$2" line
  : >"$out"
  while IFS= read -r line; do
    if [[ "$line" =~ ^(.*)\(([0-9]+),([0-9]+)\):\ error\ (CS[0-9]{4}): ]]; then
      printf '%s\t%s\t%s\t%s\n' "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}" \
        "${BASH_REMATCH[3]}" "${BASH_REMATCH[4]}" >>"$out"
    fi
  done <"$log"
}

# check_diagnostics CASE ALLOWED START END DIAGNOSTICS
#
# Every parsed compiler error must use the allowed code.  At least one must
# name the fixture's Program.cs on a line inside START..END.
check_diagnostics() {
  local case_name="$1" expected_codes="$2" start="$3" end="$4"
  local diagnostics="$5"
  local count codes unexpected path line column code
  count=$(wc -l <"$diagnostics" | tr -d ' ')
  if [[ "$count" -eq 0 ]]; then
    printf 'negative case %s failed without a compiler diagnostic\n' \
      "$case_name" >&2
    return 1
  fi
  codes=$(cut -f4 "$diagnostics" | sort -u)
  unexpected=$(grep -Ev "^(${expected_codes})$" <<<"$codes" || true)
  if [[ -n "$unexpected" ]]; then
    printf 'negative case %s reported unrelated compiler errors: %s\n' \
      "$case_name" "$(tr '\n' ' ' <<<"$unexpected")" >&2
    return 1
  fi
  while IFS=$'\t' read -r path line column code; do
    if [[ "$code" =~ ^(${expected_codes})$ ]] &&
      [[ "$path" == "$fixture_source" || "$path" == *"/${fixture_source}" ]] &&
      [[ "$line" -ge "$start" && "$line" -le "$end" ]]; then
      printf 'negative case %s: %s(%s,%s) %s\n' \
        "$case_name" "$path" "$line" "$column" "$code"
      return 0
    fi
  done <"$diagnostics"
  printf 'negative case %s did not report %s in %s:%s-%s\n' \
    "$case_name" "$expected_codes" "$fixture_source" "$start" "$end" >&2
  sed -n '1,20p' "$diagnostics" >&2
  return 1
}

# Prove the parser rejects the cases that must fail before building anything.
selftest_parser() {
  local dir="$tmp/selftest"
  local region start end diagnostics="$dir/diagnostics.tsv"
  mkdir -p "$dir"

  region=$(region_for_define MPMC_NEGATIVE_SPAN)
  if [[ -z "$region" || "$region" != '4 17' ]]; then
    printf 'fixture parser self-test: SPAN region is %s, expected 4 17\n' \
      "$region" >&2
    return 1
  fi
  read -r start end <<<"$region"

  printf '%s(10,16): error CS8352: expected diagnostic\n' "$fixture_source" \
    >"$dir/expected.log"
  parse_diagnostics "$dir/expected.log" "$diagnostics"
  if ! check_diagnostics SPAN 'CS8352' "$start" "$end" "$diagnostics"; then
    printf 'fixture parser self-test: expected diagnostic was rejected\n' >&2
    return 1
  fi

  {
    printf '/checkout/%s(10,16): error CS8352: expected diagnostic\n' \
      "$fixture_source"
    printf 'bindings/csharp/Mpmc.Lean/ShmBorrow.cs(7,9): error CS0103: unrelated\n'
  } >"$dir/unrelated.log"
  parse_diagnostics "$dir/unrelated.log" "$diagnostics"
  if check_diagnostics SPAN 'CS8352' "$start" "$end" "$diagnostics" 2>/dev/null; then
    printf 'fixture parser self-test: referenced-project error was accepted\n' >&2
    return 1
  fi

  printf '%s(23,72): error CS8352: wrong case region\n' "$fixture_source" \
    >"$dir/wrong-region.log"
  parse_diagnostics "$dir/wrong-region.log" "$diagnostics"
  if check_diagnostics SPAN 'CS8352' "$start" "$end" "$diagnostics" 2>/dev/null; then
    printf 'fixture parser self-test: out-of-region diagnostic was accepted\n' >&2
    return 1
  fi

  printf 'MSBUILD : error MSB1009: Project file does not exist.\n' \
    >"$dir/msbuild.log"
  parse_diagnostics "$dir/msbuild.log" "$diagnostics"
  if check_diagnostics SPAN 'CS8352' "$start" "$end" "$diagnostics" 2>/dev/null; then
    printf 'fixture parser self-test: MSBuild-only failure was accepted\n' >&2
    return 1
  fi

  printf 'fixture parser self-test: ok\n'
}

selftest_parser

# Positive control: without a negative define the fixture must compile.  This
# also proves the reference project and the extra compiler flags are healthy.
positive_log="${tmp}/positive.log"
if ! build_fixture positive >"$positive_log" 2>&1; then
  echo "negative fixture did not compile without a negative define (positive control)" >&2
  tail -60 "$positive_log" >&2
  exit 1
fi

for index in "${!cases[@]}"; do
  case="${cases[$index]}"
  pattern="${allowed[$index]}"
  expected_region="${regions[$index]}"
  description="${descriptions[$index]}"
  define="MPMC_NEGATIVE_${case}"
  region=$(region_for_define "$define")
  if [[ "$region" != "$expected_region" ]]; then
    printf 'negative case %s region metadata is %s but the fixture reports %s\n' \
      "$case" "$expected_region" "$region" >&2
    printf 'update the regions array in tools/test_csharp_negative.sh\n' >&2
    exit 1
  fi
  read -r region_start region_end <<<"$region"
  log="${tmp}/${case}.log"

  if build_fixture "$case" \
    -p:DefineConstants="$define" >"$log" 2>&1; then
    echo "negative case ${case} unexpectedly compiled (${description})" >&2
    tail -40 "$log" >&2
    exit 1
  fi

  diagnostics="${tmp}/${case}.tsv"
  parse_diagnostics "$log" "$diagnostics"
  if ! check_diagnostics "$case" "$pattern" \
    "$region_start" "$region_end" "$diagnostics"; then
    tail -60 "$log" >&2
    exit 1
  fi

  echo "negative case rejected: ${case} (${description})"
done

echo "negative C# fixture: positive control compiled and all scoped-callback cases rejected"
