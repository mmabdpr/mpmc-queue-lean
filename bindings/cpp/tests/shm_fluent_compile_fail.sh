#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Negative compilation checks for the C++20 fluent pointer-free surface.
# Bazel cannot express "this translation unit must not compile" in a cc_test,
# so this sh_test invokes the host compiler with -fsyntax-only.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -n "${TEST_SRCDIR:-}" ]]; then
  if [[ -n "${TEST_WORKSPACE:-}" &&
        -d "${TEST_SRCDIR}/${TEST_WORKSPACE}/bindings/cpp/include" ]]; then
    root="${TEST_SRCDIR}/${TEST_WORKSPACE}"
  elif [[ -d "${TEST_SRCDIR}/_main/bindings/cpp/include" ]]; then
    root="${TEST_SRCDIR}/_main"
  elif [[ -d "${TEST_SRCDIR}/mpmc-lean/bindings/cpp/include" ]]; then
    root="${TEST_SRCDIR}/mpmc-lean"
  else
    echo "FAIL: cannot locate bindings/cpp/include in TEST_SRCDIR" >&2
    exit 1
  fi
else
  root="$(cd "${script_dir}/../../.." && pwd)"
fi

cxx="${CXX:-c++}"
if ! command -v "${cxx}" >/dev/null 2>&1; then
  echo "FAIL: no C++ compiler found (CXX=${cxx})" >&2
  exit 1
fi

tmp="$(mktemp -d "${TEST_TMPDIR:-${TMPDIR:-/tmp}}/mpmc-fluent.XXXXXX")"
trap 'rm -rf "${tmp}"' EXIT

flags=(-std=c++20 -fsyntax-only -Wall -Wextra -Wpedantic
       -I"${root}/bindings/cpp/include" -I"${root}/bindings/c/include")

cat >"${tmp}/positive.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <utility>

void probe(mpmc::shm::fluent::borrow_ref &b) {
  (void)b.size();
  (void)b.at(0);
  (void)b[0];
  (void)b.hash();
  (void)b.find(std::byte{0});
  (void)b.starts_with(std::span<const std::byte>{});
  (void)b.crc32();
  auto pinned = std::move(b).pin();
  (void)pinned;
}
EOF

if ! "${cxx}" "${flags[@]}" "${tmp}/positive.cpp"; then
  echo "FAIL: positive control did not compile" >&2
  exit 1
fi
echo "compile-ok: positive control"

cat >"${tmp}/disposition_positive.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <chrono>
#include <cstdint>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  (void)b.size();
  (void)b.empty();
  (void)b.at(0);
  (void)b[0];
  (void)b.hash();
  (void)b.find(std::byte{0});
  (void)b.starts_with(std::span<const std::byte>{});
  (void)b.crc32();
  (void)b.load<std::uint32_t>(0);
  (void)b.load_le<std::uint16_t>(0);
  (void)b.load_be<std::uint64_t>(0);
  b.for_each_byte([](std::byte) {});
}

void compare(fluent::disposition_borrow &a,
             fluent::disposition_borrow &b) {
  (void)a.compare(b);
}

void terminal(fluent::recipe &r) {
  (void)r.timeout(std::chrono::milliseconds(1))
      .try_for_each_disposition(
          [](fluent::disposition_borrow &b) {
            (void)b.hash();
            return fluent::disposition::requeue;
          });
}
EOF

if ! "${cxx}" "${flags[@]}" "${tmp}/disposition_positive.cpp"; then
  echo "FAIL: disposition positive control did not compile" >&2
  exit 1
fi
echo "compile-ok: disposition positive control"

expect_fail() {
  local name="$1"
  local pattern="$2"
  local source="${tmp}/${name}.cpp"
  if "${cxx}" "${flags[@]}" "${source}" >"${tmp}/${name}.log" 2>&1; then
    echo "FAIL: ${name} compiled; the fluent surface must not expose it" >&2
    cat "${tmp}/${name}.log" >&2
    exit 1
  fi
  if grep -Eq 'use of undeclared identifier|unknown type name|expected .* before|was not declared in this scope|has not been declared|does not name a type' \
      "${tmp}/${name}.log"; then
    echo "FAIL: ${name} failed for an unrelated reason" >&2
    cat "${tmp}/${name}.log" >&2
    exit 1
  fi
  if ! grep -Eq "${pattern}" "${tmp}/${name}.log"; then
    echo "FAIL: ${name} did not produce the expected diagnostic" >&2
    cat "${tmp}/${name}.log" >&2
    exit 1
  fi
  echo "compile-fail ok: ${name}"
}

cat >"${tmp}/data.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) { (void)b.data(); }
EOF
expect_fail data "has no member named 'data'|no member named 'data'|no member.*data"

cat >"${tmp}/span.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) {
  std::span<const std::byte> payload = b;
  (void)payload;
}
EOF
expect_fail span "no viable conversion|no matching constructor|no known conversion|cannot convert|conversion from.*requested"

cat >"${tmp}/begin.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) { (void)b.begin(); }
EOF
expect_fail begin "no member named 'begin'|no member.*begin|no member function"

cat >"${tmp}/end.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) { (void)b.end(); }
EOF
expect_fail end "no member named 'end'|no member.*end|no member function"

cat >"${tmp}/iterator.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <iterator>

void probe(mpmc::shm::fluent::borrow_ref &b) {
  auto it = std::begin(b);
  (void)it;
}
EOF
expect_fail iterator "no member named 'begin'|no matching function|no member function"

cat >"${tmp}/string_view.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <string_view>

void probe(mpmc::shm::fluent::borrow_ref &b) {
  std::string_view view = b;
  (void)view;
}
EOF
expect_fail string_view "no viable conversion|no matching constructor|no known conversion|cannot convert|conversion from.*requested"

cat >"${tmp}/address_of.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) {
  (void)&b[0];
}
EOF
expect_fail address_of "cannot take the address of an rvalue|lvalue required as unary '&' operand"

cat >"${tmp}/address_of_at.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) {
  (void)&b.at(0);
}
EOF
expect_fail address_of_at "cannot take the address of an rvalue|lvalue required as unary '&' operand"

cat >"${tmp}/unsafe_span.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::borrow_ref &b) {
  auto payload = b.unsafe_span();
  (void)payload;
}
EOF
expect_fail unsafe_span "no member named 'unsafe_span'|no member.*unsafe_span|no member function"

cat >"${tmp}/bit_cast.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <array>
#include <bit>

void probe(mpmc::shm::fluent::borrow_ref &b) {
  using view_bytes =
      std::array<std::byte, sizeof(mpmc::shm::fluent::borrow_ref)>;
  auto copy = std::bit_cast<view_bytes>(b);
  (void)copy;
}
EOF
expect_fail bit_cast "no matching function.*bit_cast|bit_cast"

cat >"${tmp}/pinned_data.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

void probe(mpmc::shm::fluent::pinned_borrow &b) { (void)b.data(); }
EOF
expect_fail pinned_data "has no member named 'data'|no member named 'data'|no member.*data"

cat >"${tmp}/disposition_data.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) { (void)b.data(); }
EOF
expect_fail disposition_data "has no member named 'data'|no member named 'data'|no member.*data"

cat >"${tmp}/disposition_span.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  std::span<const std::byte> payload = b;
  (void)payload;
}
EOF
expect_fail disposition_span "no viable conversion|no matching constructor|no known conversion|cannot convert|conversion from.*requested"

cat >"${tmp}/disposition_begin.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) { (void)b.begin(); }
EOF
expect_fail disposition_begin "no member named 'begin'|no member.*begin|has no member.*begin"

cat >"${tmp}/disposition_end.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) { (void)b.end(); }
EOF
expect_fail disposition_end "no member named 'end'|no member.*end|has no member.*end"

cat >"${tmp}/disposition_iterator.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <iterator>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  auto it = std::begin(b);
  (void)it;
}
EOF
expect_fail disposition_iterator "no member named 'begin'|no matching function|has no member.*begin"

cat >"${tmp}/disposition_string_view.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <string_view>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  std::string_view view = b;
  (void)view;
}
EOF
expect_fail disposition_string_view "no viable conversion|no matching constructor|no known conversion|cannot convert|conversion from.*requested"

cat >"${tmp}/disposition_address_of.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  (void)&b[0];
}
EOF
expect_fail disposition_address_of "cannot take the address of an rvalue|lvalue required as unary '&' operand"

cat >"${tmp}/disposition_address_of_at.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  (void)&b.at(0);
}
EOF
expect_fail disposition_address_of_at "cannot take the address of an rvalue|lvalue required as unary '&' operand"

cat >"${tmp}/disposition_pin.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <utility>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  auto pinned = std::move(b).pin();
  (void)pinned;
}
EOF
expect_fail disposition_pin "no member named 'pin'|no member.*pin|has no member.*pin"

cat >"${tmp}/disposition_bit_cast.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <array>
#include <bit>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  using view_bytes =
      std::array<std::byte, sizeof(fluent::disposition_borrow)>;
  auto copy = std::bit_cast<view_bytes>(b);
  (void)copy;
}
EOF
expect_fail disposition_bit_cast "no matching function.*bit_cast|bit_cast|static assertion"

cat >"${tmp}/disposition_borrow_conversion.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  fluent::borrow_ref &view = b;
  (void)view;
}
EOF
expect_fail disposition_borrow_conversion "no viable conversion|invalid initialization|cannot bind|no known conversion|conversion from"

cat >"${tmp}/disposition_pinned_conversion.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  fluent::pinned_borrow pinned = b;
  (void)pinned;
}
EOF
expect_fail disposition_pinned_conversion "no matching constructor|no matching function|cannot convert|conversion from|no known conversion"

cat >"${tmp}/disposition_construct.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe() { fluent::disposition_borrow value; (void)value; }
EOF
expect_fail disposition_construct "no matching constructor|no matching function|default constructor|deleted constructor"

cat >"${tmp}/disposition_destructor.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) { b.~disposition_borrow(); }
EOF
expect_fail disposition_destructor "private|destructor"

cat >"${tmp}/disposition_copy.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) { auto copy = b; (void)copy; }
EOF
expect_fail disposition_copy "deleted constructor|call to deleted|deleted"

cat >"${tmp}/disposition_move.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <utility>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  auto moved = std::move(b);
  (void)moved;
}
EOF
expect_fail disposition_move "deleted constructor|call to deleted|deleted"

cat >"${tmp}/disposition_for_each_byte_ref.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::disposition_borrow &b) {
  b.for_each_byte([](std::byte &) {});
}
EOF
expect_fail disposition_for_each_byte_ref "static assertion|for_each_byte|invocable"


cat >"${tmp}/copy.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::borrow_ref &b) { auto copy = b; (void)copy; }
EOF
expect_fail copy "deleted constructor|call to deleted|deleted"

cat >"${tmp}/move.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

#include <utility>

void probe(fluent::borrow_ref &b) { auto moved = std::move(b); (void)moved; }
EOF
expect_fail move "deleted constructor|call to deleted|deleted"

cat >"${tmp}/construct.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe() { fluent::borrow_ref value; (void)value; }
EOF
expect_fail construct "no matching constructor|no matching function|default constructor|deleted constructor"

cat >"${tmp}/destructor.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::borrow_ref &b) { b.~borrow_ref(); }
EOF
expect_fail destructor "private|destructor"

cat >"${tmp}/destroy_at.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

#include <memory>

void probe(fluent::borrow_ref &b) { std::destroy_at(std::addressof(b)); }
EOF
expect_fail destroy_at "private|destructor"

cat >"${tmp}/pin_lvalue.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::borrow_ref &b) { (void)b.pin(); }
EOF
expect_fail pin_lvalue "rvalue|lvalue|pin"

cat >"${tmp}/action_bool.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::recipe &r) {
  (void)r.try_for_each_borrowed([](fluent::borrow_ref &) { return true; });
}
EOF
expect_fail action_bool "static assertion|static_assert"

cat >"${tmp}/stop_flag.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::recipe &r) { (void)r.stop_flag(true); }
EOF
expect_fail stop_flag "no member named 'stop_flag'|no member.*stop_flag"

cat >"${tmp}/for_each_byte_ref.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::borrow_ref &b) {
  b.for_each_byte([](std::byte &) {});
}
EOF
expect_fail for_each_byte_ref "static assertion|for_each_byte|invocable"

cat >"${tmp}/pinned_for_each_byte.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

namespace fluent = mpmc::shm::fluent;

void probe(fluent::pinned_borrow &b) {
  b.for_each_byte([](std::byte) {});
}
EOF
expect_fail pinned_for_each_byte "no member named 'for_each_byte'|no member.*for_each_byte"

cat >"${tmp}/disposition_addressof.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <memory>

void probe(mpmc::shm::fluent::disposition_borrow &b) {
  (void)std::addressof(b[0]);
}
EOF
expect_fail disposition_addressof "deleted function 'addressof'|addressof"

cat >"${tmp}/disposition_bit_cast_uintptr.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <bit>
#include <cstdint>

void probe(mpmc::shm::fluent::disposition_borrow &b) {
  (void)std::bit_cast<std::uintptr_t>(b);
}
EOF
expect_fail disposition_bit_cast_uintptr "no matching function for call to 'bit_cast'|bit_cast"

# These are deliberate, documented contract-level escape hatches, not
# compiler-enforced guarantees: a reference or pointer to the facade can be
# stored and used after its lifetime.  This positive control keeps that
# limitation explicit and tested.
cat >"${tmp}/known_reference_escape.cpp" <<'EOF'
#include "mpmc/shm_fluent.hpp"

#include <functional>
#include <memory>

namespace fluent = mpmc::shm::fluent;

void probe(fluent::borrow_ref &b) {
  fluent::borrow_ref *stored = &b;
  (void)std::addressof(b);
  std::function<int()> captured = [&b] { return static_cast<int>(b.size()); };
  (void)stored;
  (void)captured;
}
EOF
if ! "${cxx}" "${flags[@]}" "${tmp}/known_reference_escape.cpp"; then
  echo "FAIL: known reference-escape control did not compile" >&2
  exit 1
fi
echo "compile-ok: known reference escape is contract-only"

echo "shm_fluent_compile_fail: ok"
