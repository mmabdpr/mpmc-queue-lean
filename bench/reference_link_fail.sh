#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# The analysis-only reference header declares the external queue interface but
# defines none of its members.  A translation unit may include and compile it,
# but a program that calls the members must fail to link.  Bazel has no
# first-class expected-link-failure rule, so this sh_test invokes the host
# compiler and checks both steps explicitly.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -n "${TEST_SRCDIR:-}" ]]; then
  if [[ -n "${TEST_WORKSPACE:-}" &&
    -d "${TEST_SRCDIR}/${TEST_WORKSPACE}/bench/reference" ]]; then
    root="${TEST_SRCDIR}/${TEST_WORKSPACE}"
  elif [[ -d "${TEST_SRCDIR}/_main/bench/reference" ]]; then
    root="${TEST_SRCDIR}/_main"
  elif [[ -d "${TEST_SRCDIR}/mpmc-lean/bench/reference" ]]; then
    root="${TEST_SRCDIR}/mpmc-lean"
  else
    echo "FAIL: cannot locate bench/reference in TEST_SRCDIR" >&2
    exit 1
  fi
else
  root="$(cd "${script_dir}/.." && pwd)"
fi

cxx="${CXX:-c++}"
if ! command -v "${cxx}" >/dev/null 2>&1; then
  echo "FAIL: no C++ compiler found (CXX=${cxx})" >&2
  exit 1
fi

tmp="$(mktemp -d "${TEST_TMPDIR:-${TMPDIR:-/tmp}}/mpmc-reference-link.XXXXXX")"
trap 'rm -rf "${tmp}"' EXIT

cat >"${tmp}/reference_user.cpp" <<'EOF'
#define MPMC_REFERENCE_ANALYSIS_ONLY 1
#include <mpmc/mpmc_queue.hpp>

#include <cstdint>

int main() {
  mpmc::mpmc_queue<std::uint64_t, 4096, std::uint32_t> queue;
  std::uint64_t value = 0;
  return queue.try_push(value) && queue.try_pop(value) ? 0 : 1;
}
EOF

include_flags=(-I"${root}/bench/reference")

# The analysis compile must succeed: the header is usable for parsing and
# static analysis.
if ! "${cxx}" -std=c++17 "${include_flags[@]}" -c \
  "${tmp}/reference_user.cpp" -o "${tmp}/reference_user.o"; then
  echo "FAIL: analysis-only reference header did not compile" >&2
  exit 1
fi

# Control link: a translation unit that includes the same header but never
# names a reference member must link.  This proves a later linker failure is
# caused by the unresolved queue members, not by a missing runtime or a bad
# compiler invocation.
cat >"${tmp}/control.cpp" <<'EOF'
#define MPMC_REFERENCE_ANALYSIS_ONLY 1
#include <mpmc/mpmc_queue.hpp>

int main() { return 0; }
EOF
if ! "${cxx}" -std=c++17 "${include_flags[@]}" \
  "${tmp}/control.cpp" -o "${tmp}/control"; then
  echo "FAIL: control program using the reference header did not link" >&2
  exit 1
fi

# The executable link must fail with unresolved declarations of both queue
# operations.  Any other linker failure is not evidence for the stub.
if "${cxx}" "${tmp}/reference_user.o" -o "${tmp}/reference_user" \
  >"${tmp}/link.stdout" 2>"${tmp}/link.stderr"; then
  echo "FAIL: stub-backed executable linked; the reference is not un-linkable" >&2
  exit 1
fi
if ! grep -Eq 'Undefined symbols|undefined reference' "${tmp}/link.stderr" &&
  ! grep -Eq 'Undefined symbols|undefined reference' "${tmp}/link.stdout"; then
  echo "FAIL: link failed without unresolved-symbol diagnostics" >&2
  cat "${tmp}/link.stderr" >&2
  exit 1
fi
for symbol in try_push try_pop; do
  if ! grep -Fq "$symbol" "${tmp}/link.stderr" &&
    ! grep -Fq "$symbol" "${tmp}/link.stdout"; then
    echo "FAIL: link diagnostics do not name the unresolved $symbol symbol" >&2
    cat "${tmp}/link.stderr" >&2
    exit 1
  fi
done

echo "reference_link_fail: analysis compile and control link succeeded; link" \
  "failed on both unresolved queue symbols"
