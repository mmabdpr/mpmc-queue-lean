#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Run clang-tidy on every first-party Bazel C/C++ compile action.

Bazel's `-c opt` action arguments are used, so target-local defines, include
paths, language standards, and architecture flags match the production
(NDEBUG) build.  Production sources use the strict root `.clang-tidy`; test,
benchmark, example, and installed-consumer sources use a child profile that
inherits it unchanged, so they are held to the same checks.  The tool never
writes a repository compile database and ignores generated/external
translation units.

The coverage audit does not trust the translation-unit count.  Every tracked
first-party source must have a compile action or a reasoned exclusion, and
every tracked header must either have an explicit header profile or be observed
by the C preprocessor while analyzing a unit with that unit's real flags.
Bazel's reported `input_headers` are deliberately not accepted: they include
headers that the preprocessor never reaches, such as headers behind an
inactive branch.  Public installed headers are additionally required to be
reachable from an explicit header profile.

On Linux and macOS, a second `misc-include-cleaner` pass runs over a copy of
the tree with every `misc-include-cleaner` NOLINT removed.  The pass must
reproduce exactly the reviewed diagnostics for the running platform and pinned
clang-tidy version listed in ``INCLUDE_CLEANER_BASELINES``.  LLVM 18's glibc
and macOS SDK header models cannot map several declared POSIX/BSD and C++
symbols even when the declaring header is included directly.  A new diagnostic
means an annotation hides a new finding; a stale allowlist entry means the
annotation or source changed without a review, and both fail.  A tool version
without a reviewed baseline also fails.  A synthetic self-test exercises the
stripping, platform/version selection, and allowlist logic on every host.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import posixpath
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from collections.abc import Mapping

ROOT = Path(__file__).resolve().parents[1]
ROOT_CONFIG = ROOT / ".clang-tidy"
CHILD_CONFIG = ROOT / "tools/quality/clang-tidy-tests.yaml"
QUALITY_DOCS = ROOT / "docs/operations/quality.md"
PREFIXES = (
    "bindings/",
    "examples/",
    "bench/",
    "verification/",
    "tests/consumer/",
)
CHILD_PREFIXES = (
    "bindings/c/tests/",
    "bindings/cpp/tests/",
    "bench/",
    "examples/",
    "tests/consumer/",
)
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".inc"}
# Repository-exact LSE config from `.bazelrc`.  On arm64 Linux the same
# sources are also compiled with `-march=armv8.1-a+lse`, and those actions
# must be analyzed so the LSE code paths (atomics and the runtime gate) are
# not taken on trust.
LSE_CONFIG = "arm64-lse"
CONFIG_DIAGNOSTICS = (
    "unknown check",
    "invalid configuration",
    "config-file",
)
ANALYZER_CHECK = "clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling"
# Families enabled as a whole in the root profile.  A negative check entry for
# one of these is rejected unless it appears in FAMILY_NARROWING_EXCEPTIONS and
# its reason is documented in docs/operations/quality.md.
ENABLED_FAMILIES = ("modernize", "google", "llvm", "hicpp", "readability")
FAMILY_NARROWING_EXCEPTIONS: Mapping[tuple[str, str], str] = {}


@dataclass(frozen=True)
class FamilyProbe:
    """A temporary translation unit that must trigger one family check."""

    family: str
    check: str
    source: str
    std: str = "c++17"
    header: bool = False


# One probe for each exemplar family whose coverage is proved by a single
# representative check.  The files live in a temporary directory and are
# removed after the self-test.
FAMILY_PROBES = (
    FamilyProbe(
        "modernize",
        "modernize-use-trailing-return-type",
        "int modernize_probe() { return 0; }\n",
    ),
    FamilyProbe(
        "google",
        "google-runtime-int",
        "long long google_probe(long long value) { return value; }\n",
    ),
)
# The llvm and hicpp families are enabled through their family globs.  One
# probe per installed family member proves the glob is active and fails when a
# toolchain bump silently drops, renames, or stops reporting a check.
LLVM_PROBES = (
    FamilyProbe(
        "llvm",
        "llvm-else-after-return",
        "int probe(int value) {\n"
        "  if (value > 0) {\n"
        "    return 1;\n"
        "  } else {\n"
        "    return 2;\n"
        "  }\n"
        "}\n",
    ),
    FamilyProbe(
        "llvm",
        "llvm-header-guard",
        "int probe_header();\n",
        header=True,
    ),
    FamilyProbe(
        "llvm",
        "llvm-include-order",
        "#include <vector>\n#include <algorithm>\n",
    ),
    FamilyProbe(
        "llvm",
        "llvm-namespace-comment",
        "namespace probe_ns {\nint value = 0;\n}\n",
    ),
    FamilyProbe(
        "llvm",
        "llvm-prefer-isa-or-dyn-cast-in-conditionals",
        "namespace llvm {\n"
        "struct Foo {};\n"
        "template <typename T> bool isa(Foo *) { return true; }\n"
        "template <typename T> bool isa_and_nonnull(Foo *) { return true; }\n"
        "}  // namespace llvm\n"
        "void probe(llvm::Foo *value) {\n"
        "  if (value && llvm::isa<llvm::Foo>(value)) {\n"
        "  }\n"
        "}\n",
    ),
    FamilyProbe(
        "llvm",
        "llvm-prefer-register-over-unsigned",
        "namespace llvm {\n"
        "class Register {\n"
        " public:\n"
        "  operator unsigned() const;\n"
        "};\n"
        "Register get_register();\n"
        "}  // namespace llvm\n"
        "void probe() { unsigned value = llvm::get_register(); (void)value; }\n",
    ),
    FamilyProbe(
        "llvm",
        "llvm-qualified-auto",
        "int *probe_pointer();\n"
        "void probe() { auto value = probe_pointer(); (void)value; }\n",
    ),
    FamilyProbe(
        "llvm",
        "llvm-twine-local",
        "namespace llvm {\n"
        "class Twine {\n"
        " public:\n"
        "  Twine(int) {}\n"
        "};\n"
        "}  // namespace llvm\n"
        "void probe() { llvm::Twine value = 1; (void)value; }\n",
    ),
)
HICPP_PROBES = (
    FamilyProbe(
        "hicpp",
        "hicpp-avoid-c-arrays",
        "void probe() { int values[3] = {}; (void)values; }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-avoid-goto",
        "void probe(int value) {\n"
        "  if (value > 0) {\n"
        "    goto done;\n"
        "  }\n"
        "done:\n"
        "  (void)value;\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-braces-around-statements",
        "void probe(int value) { if (value > 0) ++value; }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-deprecated-headers",
        "#include <stdio.h>\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-exception-baseclass",
        "struct probe_error {};\nvoid probe() { throw probe_error{}; }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-explicit-conversions",
        "struct probe_value { probe_value(int) {} };\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-function-size",
        "void probe() {\n"
        "  int value = 0;\n"
        + "".join("  value += 1;\n" for _ in range(810))
        + "  (void)value;\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-ignored-remove-result",
        "#include <algorithm>\n"
        "void probe(int *first, int *last) { std::remove(first, last, 1); }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-invalid-access-moved",
        "#include <string>\n"
        "#include <utility>\n"
        "void probe() {\n"
        '  std::string source = "value";\n'
        "  std::string target = std::move(source);\n"
        "  (void)source.size();\n"
        "  (void)target;\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-member-init",
        "struct probe_member { int value; probe_member() {} };\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-move-const-arg",
        "#include <string>\n"
        "#include <utility>\n"
        "void probe(const std::string &source) {\n"
        "  std::string target(std::move(source));\n"
        "  (void)target;\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-multiway-paths-covered",
        "void probe(int value) {\n"
        "  switch (value) {\n"
        "    case 1:\n"
        "      break;\n"
        "  }\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-named-parameter",
        "void probe(int) {}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-new-delete-operators",
        "#include <cstddef>\nvoid *operator new(std::size_t size);\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-no-array-decay",
        "void take(int *);\nvoid probe() { int values[2] = {}; take(values); }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-no-assembler",
        'void probe() { __asm__("nop"); }\n',
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-no-malloc",
        "#include <cstdlib>\n"
        "void probe() { void *value = std::malloc(4); std::free(value); }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-noexcept-move",
        "struct probe_move { probe_move(probe_move &&) {} };\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-signed-bitwise",
        "int probe(int value) { return value & 1; }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-special-member-functions",
        "struct probe_special { ~probe_special() {} };\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-static-assert",
        "#include <cassert>\nvoid probe() { assert(true); }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-undelegated-constructor",
        "struct probe_constructor {\n"
        "  probe_constructor(int) {}\n"
        "  probe_constructor() { probe_constructor(0); }\n"
        "};\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-uppercase-literal-suffix",
        "void probe() { auto value = 1l; (void)value; }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-auto",
        "#include <vector>\n"
        "void probe(std::vector<int> &values) {\n"
        "  std::vector<int>::iterator position = values.begin();\n"
        "  (void)position;\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-emplace",
        "#include <utility>\n"
        "#include <vector>\n"
        "void probe(std::vector<std::pair<int, int>> &values) {\n"
        "  values.push_back(std::make_pair(1, 2));\n"
        "}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-equals-default",
        "struct probe_default { probe_default() {} };\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-equals-delete",
        "struct probe_delete {\n private:\n  probe_delete(const probe_delete &);\n};\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-noexcept",
        "void probe() throw() {}\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-nullptr",
        "void probe() { int *value = 0; (void)value; }\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-use-override",
        "struct probe_base { virtual void run(); };\n"
        "struct probe_derived : probe_base { void run(); };\n",
    ),
    FamilyProbe(
        "hicpp",
        "hicpp-vararg",
        "void probe_variadic(const char *, ...);\n"
        'void probe() { probe_variadic("value", 1); }\n',
    ),
)
# The readability family is enabled through its family glob.  One active probe
# per installed member proves the glob enables the whole family, not just the
# checks that happened to appear in the tree.  Two members are table-driven and
# stay silent until a style policy is configured; they are inventoried in
# READABILITY_UNCONFIGURED instead of being left out of the coverage guard.
READABILITY_PROBES = (
    FamilyProbe(
        "readability",
        "readability-avoid-const-params-in-decls",
        "void probe_f(const int value);\nvoid probe_f(int value) { (void)value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-avoid-nested-conditional-operator",
        "int probe_f(int left, int right) {\n  return left ? 1 : right ? 2 : 3;\n}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-avoid-return-with-void-value",
        "void probe_g();\nvoid probe_f() { return probe_g(); }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-avoid-unconditional-preprocessor-if",
        "#if 1\nint probe_value = 1;\n#endif\n",
    ),
    FamilyProbe(
        "readability",
        "readability-braces-around-statements",
        "void probe_f(int value) { if (value > 0) ++value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-const-return-type",
        "const int probe_f() { return 1; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-container-contains",
        # libc++ spells the standard containers through an inline namespace,
        # which the LLVM 18 check does not match.  The check's own test uses
        # this simplified declaration to exercise the matcher on every host.
        "namespace std {\n"
        "template <class Key>\n"
        "struct set {\n"
        "  unsigned count(const Key &key) const;\n"
        "  bool contains(const Key &key) const;\n"
        "};\n"
        "}  // namespace std\n"
        "bool probe_f(std::set<int> &values, int key) {\n"
        "  return values.count(key) != 0;\n"
        "}\n",
        "c++20",
    ),
    FamilyProbe(
        "readability",
        "readability-container-data-pointer",
        "#include <vector>\n"
        "int *probe_f(std::vector<int> &values) { return &values[0]; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-container-size-empty",
        "#include <vector>\n"
        "bool probe_f(std::vector<int> &values) { return values.size() == 0; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-convert-member-functions-to-static",
        "struct probe_s { int f() { return 1; } };\n",
    ),
    FamilyProbe(
        "readability",
        "readability-delete-null-pointer",
        "void probe_f(int *value) { if (value != nullptr) delete value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-duplicate-include",
        "#include <vector>\n#include <vector>\n",
    ),
    FamilyProbe(
        "readability",
        "readability-else-after-return",
        "int probe_f(int value) {\n"
        "  if (value > 0) {\n"
        "    return 1;\n"
        "  } else {\n"
        "    return 2;\n"
        "  }\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-function-cognitive-complexity",
        "int probe_f(int value) {\n"
        "  int total = 0;\n"
        "  for (int i = 0; i < value; ++i) {\n"
        + "".join(
            f"    if (i == {step}) {{ total += {step}; }}\n" for step in range(1, 14)
        )
        + "  }\n"
        "  return total;\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-function-size",
        "void probe_f() {\n"
        "  int value = 0;\n"
        + "".join("  value += 1;\n" for _ in range(810))
        + "  (void)value;\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-identifier-length",
        "int probe_f() { int x = 1; return x; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-implicit-bool-conversion",
        "bool probe_f(int *value) { return value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-inconsistent-declaration-parameter-name",
        "void probe_f(int first);\nvoid probe_f(int second) { (void)second; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-isolate-declaration",
        "void probe_f() {\n"
        "  int first = 1, second = 2;\n"
        "  (void)first;\n"
        "  (void)second;\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-magic-numbers",
        "int probe_f() { return 12345; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-make-member-function-const",
        "struct probe_s {\n  int value;\n  int f() { return value; }\n};\n",
    ),
    FamilyProbe(
        "readability",
        "readability-misleading-indentation",
        "void probe_f(bool first, bool second) {\n"
        "  if (first)\n"
        "    (void)second;\n"
        "    (void)first;\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-misplaced-array-index",
        "int probe_f(int *values, int index) { return index[values]; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-named-parameter",
        "void probe_f(int) {}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-non-const-parameter",
        "int probe_f(int *value) { return *value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-qualified-auto",
        "int *probe_g();\nvoid probe_f() { auto value = probe_g(); (void)value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-access-specifiers",
        "class probe_s {\n public:\n  int first;\n public:\n  int second;\n};\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-casting",
        "int probe_f(int value) { return (int)value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-control-flow",
        "void probe_g();\nvoid probe_f() { probe_g(); return; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-declaration",
        "extern int probe_value;\nextern int probe_value;\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-function-ptr-dereference",
        "int probe_g(int, int);\n"
        "int (*probe_pointer)(int, int) = &probe_g;\n"
        "int probe_f() { return (**probe_pointer)(10, 50); }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-inline-specifier",
        "struct probe_s { inline void f() {} };\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-member-init",
        "#include <string>\n"
        "struct probe_s {\n"
        "  std::string value;\n"
        "  probe_s() : value() {}\n"
        "};\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-preprocessor",
        "#define PROBE_A 1\n"
        "#if defined(PROBE_A)\n"
        "#if defined(PROBE_A)\n"
        "int probe_value = 1;\n"
        "#endif\n"
        "#endif\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-smartptr-get",
        "#include <memory>\n"
        "struct probe_s { int value; };\n"
        "int probe_f(std::unique_ptr<probe_s> &pointer) {\n"
        "  return pointer.get()->value;\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-string-cstr",
        "#include <string>\n"
        "void probe_g(const std::string &);\n"
        "void probe_f(std::string &value) { probe_g(value.c_str()); }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-redundant-string-init",
        '#include <string>\nvoid probe_f() { std::string value = ""; (void)value; }\n',
    ),
    FamilyProbe(
        "readability",
        "readability-reference-to-constructed-temporary",
        "struct probe_point { int first; int second; };\n"
        "void probe_f() { const probe_point &value = {1, 2}; (void)value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-simplify-boolean-expr",
        "bool probe_f(bool value) {\n"
        "  if (value) {\n"
        "    return true;\n"
        "  } else {\n"
        "    return false;\n"
        "  }\n"
        "}\n",
    ),
    FamilyProbe(
        "readability",
        "readability-simplify-subscript-expr",
        "#include <string>\n"
        "char probe_f(std::string &value) { return value.data()[0]; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-static-accessed-through-instance",
        "struct probe_s { static int f() { return 1; } };\n"
        "int probe_g(probe_s &value) { return value.f(); }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-static-definition-in-anonymous-namespace",
        "namespace { static int probe_value = 1; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-string-compare",
        "#include <string>\n"
        'bool probe_f(std::string &value) { return value.compare("x") == 0; }\n',
    ),
    FamilyProbe(
        "readability",
        "readability-suspicious-call-argument",
        "void probe_g(int first, int second);\n"
        "void probe_f(int second, int first) { probe_g(second, first); }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-uniqueptr-delete-release",
        "#include <memory>\n"
        "void probe_f(std::unique_ptr<int> &value) { delete value.release(); }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-uppercase-literal-suffix",
        "void probe_f() { auto value = 1l; (void)value; }\n",
    ),
    FamilyProbe(
        "readability",
        "readability-use-anyofallof",
        "#include <algorithm>\n"
        "#include <vector>\n"
        "bool probe_f(std::vector<int> &values) {\n"
        "  for (int value : values) {\n"
        "    if (value == 1) {\n"
        "      return true;\n"
        "    }\n"
        "  }\n"
        "  return false;\n"
        "}\n",
    ),
)
# Members that the glob enables but that report nothing until a style policy is
# configured through CheckOptions.  The value is the exact reason text required
# in docs/operations/quality.md; the self-test also proves each name is
# resolved as enabled by the root profile.
READABILITY_UNCONFIGURED: Mapping[str, str] = {
    "readability-identifier-naming": (
        "readability-identifier-naming has no naming rules in this profile, so "
        "it reports nothing until a case policy is configured"
    ),
    "readability-operators-representation": (
        "readability-operators-representation has no operator spelling "
        "preferences in this profile, so it reports nothing until CheckOptions "
        "are configured"
    ),
}
# The cppcoreguidelines checks are enabled individually rather than through
# the family glob so every family member is an explicit reviewed entry.  No
# cppcoreguidelines check is deferred.
CPPCOREGUIDELINES_DEFERRED: dict[str, str] = {}
# One probe per enabled cppcoreguidelines check.  A check without a probe is
# rejected by the self-test, so adding an entry here and to `.clang-tidy` is
# the only way to enable a new family member.
CPPCOREGUIDELINES_PROBES = (
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-c-arrays",
        "void probe_c_array() { int values[3] = {}; (void)values; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-capturing-lambda-coroutines",
        "#include <coroutine>\n"
        "struct probe_task {\n"
        "  struct promise_type {\n"
        "    auto get_return_object() -> probe_task { return {}; }\n"
        "    auto initial_suspend() -> std::suspend_never { return {}; }\n"
        "    auto final_suspend() noexcept -> std::suspend_never { return {}; }\n"
        "    void return_void() {}\n"
        "    void unhandled_exception() {}\n"
        "  };\n"
        "};\n"
        "auto probe_lambda(int value) -> probe_task {\n"
        "  auto body = [value]() -> probe_task { co_return; };\n"
        "  (void)body;\n"
        "  co_return;\n"
        "}\n",
        "c++20",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-const-or-ref-data-members",
        "struct probe_ref_member { int &value; };\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-do-while",
        "void probe_do_while(int value) { do { --value; } while (value > 0); }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-goto",
        "void probe_goto(int value) {\n"
        "  if (value > 0) {\n"
        "    goto done;\n"
        "  }\n"
        "done:\n"
        "  (void)value;\n"
        "}\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-magic-numbers",
        "auto probe_magic() -> int { return 7; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-non-const-global-variables",
        "int probe_global = 0;\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-avoid-reference-coroutine-parameters",
        "#include <coroutine>\n"
        "struct probe_task {\n"
        "  struct promise_type {\n"
        "    auto get_return_object() -> probe_task { return {}; }\n"
        "    auto initial_suspend() -> std::suspend_never { return {}; }\n"
        "    auto final_suspend() noexcept -> std::suspend_never { return {}; }\n"
        "    void return_void() {}\n"
        "    void unhandled_exception() {}\n"
        "  };\n"
        "};\n"
        "auto probe_reference(int &value) -> probe_task {\n"
        "  (void)value;\n"
        "  co_return;\n"
        "}\n",
        "c++20",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-c-copy-assignment-signature",
        "struct probe_assignment { void operator=(const probe_assignment &) {} };\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-explicit-virtual-functions",
        "struct probe_base { virtual void run() {} "
        "virtual ~probe_base() = default; };\n"
        "struct probe_derived : probe_base { virtual void run() {} };\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-init-variables",
        "auto probe_uninitialized() -> int { int value; return value; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-interfaces-global-init",
        "extern int probe_external;\nint probe_global_interface = probe_external;\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-macro-to-enum",
        "#define PROBE_MACRO_CONSTANT 1\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-macro-usage",
        "#define PROBE_FUNCTION_MACRO(x) ((x) + 1)\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-misleading-capture-default-by-value",
        "struct probe_capture {\n"
        "  int value;\n"
        "  auto run() { return [=] { return value; }; }\n"
        "};\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-missing-std-forward",
        "template <typename T> void probe_forward(T &&value) { (void)value; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-narrowing-conversions",
        "auto probe_narrowing(double value) -> int { return value; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-no-malloc",
        "#include <cstdlib>\n"
        "void probe_malloc() { void *memory = std::malloc(4); std::free(memory); }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-no-suspend-with-lock",
        "#include <coroutine>\n"
        "#include <mutex>\n"
        "struct probe_task {\n"
        "  struct promise_type {\n"
        "    auto get_return_object() -> probe_task { return {}; }\n"
        "    auto initial_suspend() -> std::suspend_never { return {}; }\n"
        "    auto final_suspend() noexcept -> std::suspend_never { return {}; }\n"
        "    void return_void() {}\n"
        "    void unhandled_exception() {}\n"
        "  };\n"
        "};\n"
        "struct probe_awaiter {\n"
        "  auto await_ready() const noexcept -> bool { return true; }\n"
        "  void await_suspend(std::coroutine_handle<>) const noexcept {}\n"
        "  void await_resume() const noexcept {}\n"
        "};\n"
        "auto probe_suspend(std::mutex &mutex) -> probe_task {\n"
        "  std::unique_lock<std::mutex> lock(mutex);\n"
        "  co_await probe_awaiter{};\n"
        "}\n",
        "c++20",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-noexcept-destructor",
        "struct probe_destructor { ~probe_destructor() noexcept(1 == 2) {} };\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-noexcept-move-operations",
        "struct probe_move { probe_move(probe_move &&) {} };\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-noexcept-swap",
        "struct probe_swap {};\nvoid swap(probe_swap &, probe_swap &) {}\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-non-private-member-variables-in-classes",
        "class probe_members {\n"
        "public:\n"
        "  int value;\n"
        "private:\n"
        "  int hidden;\n"
        "public:\n"
        "  void run() { (void)hidden; }\n"
        "};\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-owning-memory",
        "void probe_owning() { int *value = new int(1); delete value; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-prefer-member-initializer",
        "struct probe_initializer {\n"
        "  int value;\n"
        "  probe_initializer() { value = 1; }\n"
        "};\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-bounds-array-to-pointer-decay",
        "void take_pointer(int *);\n"
        "void probe_decay() { int values[4] = {}; take_pointer(values); }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-bounds-constant-array-index",
        "auto probe_index(int index) -> int {\n"
        "  int values[4] = {};\n"
        "  return values[index];\n"
        "}\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-bounds-pointer-arithmetic",
        "void probe_pointer_arithmetic(int *pointer) { ++pointer; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-const-cast",
        "void probe_const_cast(const int *value) {\n"
        "  (void)const_cast<int *>(value);\n"
        "}\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-cstyle-cast",
        "void probe_cstyle(int *value) { (void)(char *)value; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-member-init",
        "struct probe_member_init { int value; };\n"
        "void probe_member_use() { probe_member_init instance; (void)instance; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-reinterpret-cast",
        "void probe_reinterpret(int *value) {\n"
        "  (void)reinterpret_cast<char *>(value);\n"
        "}\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-static-cast-downcast",
        "struct probe_base { virtual ~probe_base() = default; };\n"
        "struct probe_derived : probe_base {};\n"
        "void probe_downcast(probe_base *value) {\n"
        "  (void)static_cast<probe_derived *>(value);\n"
        "}\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-union-access",
        "union probe_union { int integer; float real; };\n"
        "auto probe_union_access(probe_union value) -> float { return value.real; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-pro-type-vararg",
        '#include <cstdio>\nvoid probe_vararg() { std::printf("probe %d\\n", 1); }\n',
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-rvalue-reference-param-not-moved",
        "struct probe_rvalue {};\n"
        "void probe_rvalue_param(probe_rvalue &&value) { (void)value; }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-slicing",
        "struct probe_slice_base { int value; };\n"
        "struct probe_slice_derived : probe_slice_base { int extra; };\n"
        "void take_slice(probe_slice_base);\n"
        "void probe_slice(probe_slice_derived value) { take_slice(value); }\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-special-member-functions",
        "struct probe_special { ~probe_special() {} };\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-use-default-member-init",
        "struct probe_default_init {\n"
        "  int value;\n"
        "  probe_default_init() : value(1) {}\n"
        "};\n",
    ),
    FamilyProbe(
        "cppcoreguidelines",
        "cppcoreguidelines-virtual-class-destructor",
        "struct probe_virtual { virtual void run() {} ~probe_virtual() {} };\n",
    ),
)
CPPCOREGUIDELINES_CHECKS = tuple(probe.check for probe in CPPCOREGUIDELINES_PROBES)
# Every header installed by tools/install.sh.  These are the headers a
# downstream consumer can include directly, so each one must be covered by an
# explicit header profile or by the include graph rooted at one.
PUBLIC_HEADERS = (
    "bindings/c/include/mpmc.h",
    "bindings/c/include/mpmc/shm.h",
    "bindings/c/include/mpmc/detail/atomics.h",
    "bindings/c/include/mpmc/detail/impl.h",
    "bindings/c/include/mpmc/detail/kernel.inc",
    "bindings/cpp/include/mpmc/shm.hpp",
    "bindings/cpp/include/mpmc/shm_fluent.hpp",
)


def host_cx16_flags() -> tuple[str, ...]:
    """Return the CX16 target flag on x86-64 hosts, and nothing elsewhere.

    The header-only public C surface lowers its 16-byte atomics to
    `cmpxchg16b`, which the x86-64 baseline does not imply.  arm64 has
    single-copy atomics in its baseline and rejects `-mcx16`.
    """
    return ("-mcx16",) if platform.machine().lower() in ("x86_64", "amd64") else ()


CX16_FLAGS = host_cx16_flags()

# Files that are not Bazel compile actions but are part of the first-party
# tree.  The flags mirror the consumer/harness build documented in the file or
# in `tools/verify_cbmc.sh`.  A source may appear more than once when it is
# analyzed under more than one language profile.
EXPLICIT_PROFILES: tuple[tuple[str, tuple[str, ...]], ...] = (
    # arm64-only Bazel target: the x86 static-analysis runner still parses the
    # C source with the test seam enabled so the file is not silently skipped.
    (
        "bindings/c/tests/test_lse_gate.c",
        (
            "-std=c11",
            "-DMPMC_TEST_LSE_UNAVAILABLE=1",
            "-Ibindings/c/include",
        ),
    ),
    # Source-level CBMC harnesses are not Bazel targets.  They are parsed with
    # the include roots and defines used by tools/verify_cbmc.sh.  The harness
    # inputs are intentionally nondeterministic, so the only suppressions in
    # these files are line-local NOLINTs for CBMC's uninitialized-input model.
    (
        "verification/cbmc/queue_bytes.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
        ),
    ),
    (
        "verification/cbmc/shm_layout.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-Ibindings/c/test_support",
            "-DMPMC_SHM_TESTING=1",
        ),
    ),
    (
        "verification/cbmc/shm_name.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-Ibindings/c/test_support",
            "-DMPMC_SHM_TESTING=1",
        ),
    ),
    (
        "verification/cbmc/queue_init.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-DMPMC_CBMC=1",
            # CBMC predefines __CPROVER__; atomics.h rejects MPMC_CBMC
            # without it.  The assume hook is a no-op for the parser.
            "-D__CPROVER__=1",
            "-D__CPROVER_assume(x)=((void)(x))",
        ),
    ),
    (
        "verification/cbmc/kernel_fifo.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-DMPMC_CBMC=1",
            "-D__CPROVER__=1",
        ),
    ),
    # The public C header is also a standalone header-only TU: every installed
    # consumer can include it without a Bazel compile action, and the C++17
    # wrapper half only exists when it is parsed as C++.  Analyze it once as C
    # and once as C++ under the root production profile.
    (
        "bindings/c/include/mpmc.h",
        (
            "-x",
            "c-header",
            "-std=c11",
            "-Ibindings/c/include",
            *CX16_FLAGS,
        ),
    ),
    (
        "bindings/c/include/mpmc.h",
        (
            "-x",
            "c++-header",
            "-std=c++17",
            "-Ibindings/c/include",
            *CX16_FLAGS,
        ),
    ),
    # Header-only public C++ wrappers: no Bazel compile action carries them, so
    # analyze each through an explicit header translation unit under the root
    # production profile.
    (
        "bindings/cpp/include/mpmc/shm.hpp",
        (
            "-x",
            "c++-header",
            "-std=c++17",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
        ),
    ),
    (
        "bindings/cpp/include/mpmc/shm_fluent.hpp",
        (
            "-x",
            "c++-header",
            "-std=c++20",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
        ),
    ),
    (
        "bench/shm/fluent_bench.cpp",
        (
            "-std=c++20",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            "-Ibench/shm",
        ),
    ),
    # Historical comparison against the external C++ reference queue.  It is
    # not a Bazel target in the default build; bench/reference/ holds the
    # analysis-only, un-linkable stub for that queue's public interface.  The
    # analysis-only macro is defined here and only in the CodeQL target.
    (
        "bench/compare.cpp",
        (
            "-std=c++20",
            "-DMPMC_REFERENCE_ANALYSIS_ONLY=1",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            "-Ibench/reference",
        ),
    ),
    # Installed consumers include the header-only public C and C++ surfaces, so
    # they need the CX16 target on x86-64.  The FFI consumer declares its own
    # ABI and includes no mpmc header.
    ("tests/consumer/main.c", ("-std=c11", "-Ibindings/c/include", *CX16_FLAGS)),
    ("tests/consumer/main_ffi.c", ("-std=c11", "-Ibindings/c/include")),
    (
        "tests/consumer/main.cpp",
        (
            "-std=c++17",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            *CX16_FLAGS,
        ),
    ),
    (
        "tests/consumer/main_fluent.cpp",
        (
            "-std=c++20",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            *CX16_FLAGS,
        ),
    ),
)

# Tracked first-party C/C++ paths that are deliberately not analyzed.  Every
# entry needs a non-empty reason; the coverage audit fails on an unreasoned or
# stale entry.  Prefer an explicit profile over an exclusion.
EXCLUDED: dict[str, str] = {}


@dataclass(frozen=True)
class TranslationUnit:
    """One source path and the compiler flags used to analyze it."""

    source: str
    flags: tuple[str, ...]


def config_for(source: str) -> Path:
    """Return the profile config for a first-party source path."""
    return CHILD_CONFIG if source.startswith(CHILD_PREFIXES) else ROOT_CONFIG


def relative(path: Path) -> str:
    """Return a repository-relative path, or the original path when outside it."""
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def verify_config(tidy: str, config: Path) -> None:
    """Validate one config with the selected clang-tidy binary.

    The child config inherits the root profile, and clang-tidy resolves that
    inheritance from the analyzed path, so run from the repository root.  Any
    warning, error, or nonzero status is a configuration failure.
    """
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [tidy, "--verify-config", f"--config-file={config}"],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    output = (result.stdout + result.stderr).strip()
    if result.returncode != 0 or result.stderr.strip():
        msg = f"clang-tidy: invalid configuration {relative(config)}:\n{output}"
        raise SystemExit(msg)


def run_bazel(arguments: list[str]) -> str:
    """Run one Bazel query command from the repository root and return stdout."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        ["bazel", *arguments],  # noqa: S607 - bazel is resolved from PATH
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise SystemExit(result.returncode)
    return result.stdout


def command_output(command: list[str]) -> str:
    """Run one helper command and return its stripped stdout."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        command, check=True, capture_output=True, text=True
    )
    return result.stdout.strip()


def placeholders(execution_root: Path) -> dict[str, str]:
    """Return the Bazel action placeholders that need host-specific values."""
    values = {"__BAZEL_EXECUTION_ROOT__": str(execution_root)}
    if sys.platform == "darwin":
        values["__BAZEL_XCODE_SDKROOT__"] = command_output(["xcrun", "--show-sdk-path"])
        values["__BAZEL_XCODE_DEVELOPER_DIR__"] = command_output(["xcode-select", "-p"])
    return values


def substitute(value: str, values: dict[str, str]) -> str:
    """Replace every Bazel placeholder in `value` with its host value."""
    for key, replacement in values.items():
        value = value.replace(key, replacement)
    return value


def lse_profile_required() -> bool:
    """Return True when the host runs Linux on arm64.

    The repository's `arm64-lse` config is an arm64 Linux build profile.  On
    x86-64 Linux or macOS it would be rejected or analyze irrelevant flags,
    so the second aquery pass is host-gated.  On a matching host a resolution
    failure is fatal instead of silently skipping the LSE actions.
    """
    return sys.platform.startswith("linux") and platform.machine().lower() in (
        "aarch64",
        "arm64",
    )


def _first_party_source(arguments: list[str]) -> tuple[str, int] | None:
    """Return the normalized first-party source and its `-c` argument index."""
    try:
        source_index = arguments.index("-c")
        source = arguments[source_index + 1]
    except (ValueError, IndexError):
        return None
    normalized = source.removeprefix("./")
    if (
        not normalized.startswith(PREFIXES)
        or Path(normalized).suffix not in SOURCE_SUFFIXES
    ):
        return None
    return normalized, source_index


def _compile_flags(
    arguments: list[str], source_index: int, substitutions: dict[str, str]
) -> list[str]:
    """Return the action arguments except the source, `-c`, and `-o` output."""
    flags: list[str] = []
    skip_next = False
    for index, argument in enumerate(arguments[1:], start=1):
        if index in (source_index, source_index + 1):
            continue
        if skip_next:
            skip_next = False
            continue
        if argument == "-o":
            skip_next = True
            continue
        flags.append(substitute(argument, substitutions))
    return flags


def _action_units(
    data: dict[str, Any], substitutions: dict[str, str]
) -> list[TranslationUnit]:
    """Return first-party translation units from one aquery JSON payload."""
    units: list[TranslationUnit] = []
    for action in data.get("actions", []):
        arguments = action.get("arguments")
        if not arguments:
            continue
        parsed = _first_party_source(arguments)
        if parsed is None:
            continue
        source, source_index = parsed
        flags = _compile_flags(arguments, source_index, substitutions)
        for argument in flags:
            if "__BAZEL_" in argument:
                msg = f"clang-tidy: unresolved Bazel placeholder {argument}"
                raise SystemExit(msg)
        units.append(TranslationUnit(source, tuple(flags)))
    return units


def aquery_units(execution_root: Path, config: str | None) -> list[TranslationUnit]:
    """Return first-party compile actions for one Bazel configuration."""
    # Analyze the production configuration: `-c opt` supplies NDEBUG and the
    # optimized code paths.  The strict-warning and sanitizer variants are
    # covered by their own build jobs, not by this static-analysis pass.
    query = 'mnemonic("CppCompile", //...)'
    command = ["aquery", "-c", "opt"]
    if config is not None:
        command.append(f"--config={config}")
    command.extend(["--output=jsonproto", query])
    try:
        payload = run_bazel(command)
    except SystemExit as error:
        if config is None:
            raise
        msg = (
            f"clang-tidy: Bazel could not resolve --config={config}; the LSE "
            "compile actions must be analyzed on an arm64 Linux host"
        )
        raise SystemExit(msg) from error
    substitutions = placeholders(execution_root)
    units = _action_units(json.loads(payload), substitutions)
    if config is not None and not units:
        msg = (
            f"clang-tidy: --config={config} produced no first-party compile "
            "actions; the LSE profile must be analyzed on this host"
        )
        raise SystemExit(msg)
    return units


def compile_actions(execution_root: Path) -> list[TranslationUnit]:
    """Return every analyzed translation unit, including explicit profiles."""
    units: dict[tuple[str, tuple[str, ...]], TranslationUnit] = {}
    configs: list[str | None] = [None]
    if lse_profile_required():
        configs.append(LSE_CONFIG)
    for config in configs:
        for unit in aquery_units(execution_root, config):
            units[(unit.source, unit.flags)] = unit

    bazel_sources = {unit.source for unit in units.values()}
    for source, profile in EXPLICIT_PROFILES:
        if not (ROOT / source).is_file():
            msg = f"clang-tidy: missing explicit source {source}"
            raise SystemExit(msg)
        if source in bazel_sources:
            # A native Bazel action already exists for this architecture.
            continue
        units[(source, profile)] = TranslationUnit(source, profile)

    return sorted(units.values(), key=lambda unit: (unit.source, unit.flags))


def tracked_c_family(suffixes: set[str]) -> list[str]:
    """Return every tracked C/C++ file with one of the given suffixes."""
    patterns = [f"*{suffix}" for suffix in sorted(suffixes)]
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        ["git", "ls-files", "-z", "--", *patterns],  # noqa: S607
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    files = [entry.decode() for entry in result.stdout.split(b"\0") if entry]
    # Archive extraction on some hosts creates AppleDouble sidecars (`._name`)
    # that are not tracked source.  Ignore them in the coverage audit.
    return [path for path in files if not Path(path).name.startswith("._")]


# Bazel writes a depfile for every compile action.  `-M` must not inherit that
# output request, or the preprocessor scan would try to write Bazel's depfile
# and fail outside the sandbox.
DEPENDENCY_FLAGS = {"-MD", "-MMD", "-MG", "-MP"}
DEPENDENCY_VALUE_FLAGS = {"-MF", "-MT", "-MQ", "-MJ"}


def strip_dependency_flags(flags: tuple[str, ...]) -> tuple[str, ...]:
    """Remove Bazel's depfile options from one compile command."""
    stripped: list[str] = []
    skip_next = False
    for argument in flags:
        if skip_next:
            skip_next = False
            continue
        if argument in DEPENDENCY_VALUE_FLAGS:
            skip_next = True
            continue
        if argument in DEPENDENCY_FLAGS:
            continue
        if any(
            argument.startswith(option) and argument != option
            for option in DEPENDENCY_VALUE_FLAGS
        ):
            continue
        stripped.append(argument)
    return tuple(stripped)


def _makefile_words(output: str) -> list[str]:
    """Return the dependency words from one `clang -M` makefile output."""
    flattened = output.replace("\\\n", " ")
    if ":" not in flattened:
        msg = f"clang-tidy: preprocessor output has no dependency rule:\n{output}"
        raise SystemExit(msg)
    _, _, dependencies = flattened.partition(":")
    words: list[str] = []
    current: list[str] = []
    escaped = False
    for character in dependencies:
        if escaped:
            current.append(character)
            escaped = False
        elif character == "\\":
            escaped = True
        elif character.isspace():
            if current:
                words.append("".join(current))
                current = []
        else:
            current.append(character)
    if escaped:
        current.append("\\")
    if current:
        words.append("".join(current))
    return words


def _repository_path(word: str, root: Path) -> str | None:
    """Map one dependency path to a repository-relative path when it is inside."""
    path = Path(word)
    if path.is_absolute():
        try:
            return path.resolve().relative_to(root).as_posix()
        except ValueError:
            return None
    normalized = posixpath.normpath(word)
    if normalized == ".." or normalized.startswith("../"):
        return None
    return normalized


def preprocessor_headers(
    compiler: str,
    source: str,
    flags: tuple[str, ...],
    cwd: Path,
    root: Path,
) -> set[str]:
    """Return every dependency path the real preprocessor observes for a unit."""
    command = [compiler, *flags, "-M", source]
    try:
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            command,
            cwd=cwd,
            check=False,
            capture_output=True,
            text=True,
        )
    except FileNotFoundError:
        msg = f"clang-tidy: C compiler {compiler} not found; set --compiler or CC"
        raise SystemExit(msg) from None
    if result.returncode != 0:
        output = (result.stdout + result.stderr).strip()
        msg = f"clang-tidy: preprocessor scan failed for {source}:\n{output}"
        raise SystemExit(msg)
    headers: set[str] = set()
    for word in _makefile_words(result.stdout):
        path = _repository_path(word, root)
        if path is not None:
            headers.add(path)
    return headers


def _observed_headers(
    compiler: str,
    unit: TranslationUnit,
    execution_root: Path,
    known_headers: set[str],
) -> set[str]:
    """Return the tracked headers the preprocessor observes for one unit."""
    flags = strip_dependency_flags(localize_flags(unit.flags, execution_root))
    dependencies = preprocessor_headers(
        compiler, unit.source, flags, ROOT, ROOT.resolve()
    )
    return dependencies & known_headers


def coverage_audit(
    units: list[TranslationUnit], compiler: str, execution_root: Path
) -> str:
    """Fail on an unprofiled source or header; return the coverage summary.

    Sources and headers are audited separately.  A source needs a Bazel compile
    action, an explicit profile, or a reasoned exclusion.  A header needs an
    explicit header profile, a reasoned exclusion, or to be observed by the
    preprocessor while analyzing an actual unit with that unit's flags.  Bazel
    `input_headers` are not accepted because they include dead-branch inputs.
    Public installed headers are additionally required to be reached from an
    explicit header profile, so they are never covered only by a test
    translation unit that happens to include them.
    """
    sources = set(tracked_c_family(SOURCE_SUFFIXES))
    headers = set(tracked_c_family(HEADER_SUFFIXES))
    for path, reason in EXCLUDED.items():
        if not reason.strip():
            msg = f"clang-tidy: exclusion {path} has no reason"
            raise SystemExit(msg)
        if path not in sources and path not in headers:
            msg = f"clang-tidy: exclusion {path} is not a tracked C/C++ file"
            raise SystemExit(msg)

    analyzed_sources = {unit.source for unit in units}
    covered_sources = sources & analyzed_sources
    missing_sources = sorted(sources - covered_sources - set(EXCLUDED))
    if missing_sources:
        msg = f"clang-tidy: unprofiled first-party sources: {missing_sources}"
        raise SystemExit(msg)

    observed: set[str] = set()
    for unit in units:
        observed.update(_observed_headers(compiler, unit, execution_root, headers))
    header_profiles = {
        unit.source
        for unit in units
        if Path(unit.source).suffix in HEADER_SUFFIXES and unit.source in headers
    }
    covered_headers = headers & (analyzed_sources | observed)
    missing_headers = sorted(headers - covered_headers - set(EXCLUDED))
    if missing_headers:
        msg = (
            "clang-tidy: first-party headers not observed by the preprocessor "
            f"and without a header profile: {missing_headers}"
        )
        raise SystemExit(msg)

    public_observed: set[str] = set()
    for unit in units:
        if unit.source in header_profiles:
            public_observed.update(
                _observed_headers(compiler, unit, execution_root, headers)
            )
    public_reached = header_profiles | (headers & public_observed)
    missing_public = [
        header for header in PUBLIC_HEADERS if header not in public_reached
    ]
    if missing_public:
        msg = (
            "clang-tidy: public headers not observed from an explicit header "
            f"profile: {missing_public}"
        )
        raise SystemExit(msg)

    excluded_sources = sorted(path for path in EXCLUDED if path in sources)
    excluded_headers = sorted(path for path in EXCLUDED if path in headers)
    return (
        f"coverage: sources {len(covered_sources)}/{len(sources)} covered, "
        f"{len(excluded_sources)} excluded; headers {len(covered_headers)}/"
        f"{len(headers)} covered, {len(excluded_headers)} excluded "
        f"({len(PUBLIC_HEADERS)} public, preprocessor-observed)"
    )


FIRST_PARTY_PREFIXES = ("bindings/", "examples/", "bench/", "verification/", "tests/")
GENERATED_PREFIXES = ("external/", "bazel-out/")
FILTER_SUFFIXES = (
    "*.c",
    "*.cc",
    "*.cpp",
    "*.cxx",
    "*.h",
    "*.hh",
    "*.hpp",
    "*.hxx",
    "*.inc",
)
QUOTED_INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)


def tracked_first_party_files() -> list[str]:
    """Return every tracked first-party C/C++ source and header."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        ["git", "ls-files", "-z", "--", *FILTER_SUFFIXES],  # noqa: S607
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    files = [entry.decode() for entry in result.stdout.split(b"\0") if entry]
    return [
        path
        for path in files
        if path.startswith(FIRST_PARTY_PREFIXES)
        and not Path(path).name.startswith("._")
    ]


def first_party_line_filter() -> str:
    """Return the clang-tidy line filter for every first-party file.

    The filter is an allowlist of repository-relative paths with full-file
    ranges; it suppresses third-party and SDK diagnostics without excluding
    any first-party line.  clang-tidy matches a path when the diagnostic path
    ends with the filter entry, so a relative entry also covers the absolute
    path clang-tidy prints.  Quoted includes that contain `..` are kept as
    written because clang-tidy does not normalize the diagnostic path (for
    example `bench/comparators/../shm/bench_common.h`).
    """
    files = tracked_first_party_files()
    names = set(files)
    for source in files:
        text = (ROOT / source).read_text(encoding="utf-8", errors="replace")
        for include in QUOTED_INCLUDE.findall(text):
            if ".." not in include:
                continue
            candidate = posixpath.join(posixpath.dirname(source), include)
            if candidate.startswith(FIRST_PARTY_PREFIXES):
                names.add(candidate)
    entries = [{"name": name, "lines": [[1, 2**31 - 1]]} for name in sorted(names)]
    return json.dumps(entries, separators=(",", ":"))


def localize_flag(value: str, execution_root: Path) -> str:
    """Map Bazel-generated paths to the execution root for a repo-root CWD."""
    if value.startswith(GENERATED_PREFIXES):
        return str(execution_root / value)
    return value


def localize_flags(flags: tuple[str, ...], execution_root: Path) -> tuple[str, ...]:
    """Make Bazel action flags usable with a repository-root working directory.

    Sources stay repository-relative so `.clang-tidy` and first-party headers
    resolve naturally.  Generated/external include roots live under the Bazel
    execution root.  First-party include roots passed with `-isystem` are
    promoted to `-I` so LLVM does not suppress diagnostics in our own headers.
    """
    localized: list[str] = []
    include_options = {
        "-I",
        "-isystem",
        "-iquote",
        "-idirafter",
        "-include",
        "-imacros",
    }
    index = 0
    while index < len(flags):
        argument = flags[index]
        if argument in include_options:
            value = flags[index + 1] if index + 1 < len(flags) else ""
            localized_value = localize_flag(value, execution_root)
            if argument == "-isystem" and localized_value.startswith(
                FIRST_PARTY_PREFIXES
            ):
                localized.append("-I")
            else:
                localized.append(argument)
            localized.append(localized_value)
            index += 2
            continue
        if argument.startswith("-isystem") and argument != "-isystem":
            value = localize_flag(argument[len("-isystem") :], execution_root)
            localized.append(
                "-I" + value
                if value.startswith(FIRST_PARTY_PREFIXES)
                else "-isystem" + value
            )
        elif argument.startswith("-I") and argument != "-I":
            localized.append("-I" + localize_flag(argument[2:], execution_root))
        else:
            localized.append(localize_flag(argument, execution_root))
        index += 1
    return tuple(localized)


def run_tidy(
    tidy: str, execution_root: Path, unit: TranslationUnit, line_filter: str
) -> tuple[TranslationUnit, int, str]:
    """Run clang-tidy on one translation unit and return its exit status/output."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            tidy,
            f"--config-file={config_for(unit.source)}",
            f"--line-filter={line_filter}",
            unit.source,
            "--",
            *localize_flags(unit.flags, execution_root),
        ],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    output = result.stdout + result.stderr
    returncode = result.returncode
    # A successful TU may still print suppressed-diagnostic statistics.  Any
    # configuration diagnostic, however, must fail rather than be discarded.
    if returncode == 0 and any(marker in output for marker in CONFIG_DIAGNOSTICS):
        returncode = 1
    return unit, returncode, output


INCLUDE_CLEANER_CHECK = "misc-include-cleaner"
INCLUDE_CLEANER_DIAGNOSTIC = re.compile(
    r"^(?P<path>.+?):(?P<line>\d+):(?P<column>\d+): error: "
    r"(?P<message>.+?) \[misc-include-cleaner(?:,[^\]]*)?\]$"
)


@dataclass(frozen=True)
class IncludeCleanerBaseline:
    """One reviewed include-cleaner diagnostic baseline."""

    platform: str
    tool_version: str
    allowlist: Mapping[str, tuple[tuple[int, int, str], ...]]


# Exact diagnostics the annotation-stripped Darwin audit must reproduce.
# Every entry is (line, column, message) for one reviewed
# `misc-include-cleaner` diagnostic collected with LLVM 18.1.8 and the
# macOS 15 SDK, where the standard header model cannot map the named
# POSIX/BSD or C++ symbol even though the declaring header is included
# directly.  A finding outside this table is a new hidden first-party
# finding; an entry this audit no longer reproduces is stale.  Both fail,
# so a source or toolchain change cannot silently widen the exception.
DARWIN_INCLUDE_CLEANER_ALLOWLIST: dict[str, tuple[tuple[int, int, str], ...]] = {
    "bench/bench.cpp": (
        (38, 36, 'no header providing "std::format_string" is directly included'),
    ),
    "bench/bench_header.c": (
        (86, 3, 'no header providing "clock_gettime" is directly included'),
        (86, 17, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (114, 40, 'no header providing "pthread_t" is directly included'),
        (157, 7, 'no header providing "_Exit" is directly included'),
    ),
    "bench/comparators/nats_bench.cpp": (
        (45, 1, "included header new is not used directly"),
        (56, 1, "included header types.h is not used directly"),
        (98, 35, 'no header providing "UINT64_C" is directly included'),
        (152, 28, 'no header providing "std::format_string" is directly included'),
        (384, 13, 'no header providing "ssize_t" is directly included'),
        (598, 14, 'no header providing "pollfd" is directly included'),
        (601, 23, 'no header providing "POLLIN" is directly included'),
        (604, 27, 'no header providing "poll" is directly included'),
        (1114, 3, 'no header providing "pid_t" is directly included'),
        (1142, 5, 'no header providing "fcntl" is directly included'),
        (1142, 14, 'no header providing "F_SETFD" is directly included'),
        (1212, 32, 'no header providing "SIGKILL" is directly included'),
    ),
    "bench/comparators/resp_bench.cpp": (
        (57, 1, "included header types.h is not used directly"),
        (143, 28, 'no header providing "std::format_string" is directly included'),
        (386, 13, 'no header providing "ssize_t" is directly included'),
        (695, 14, 'no header providing "pollfd" is directly included'),
        (698, 23, 'no header providing "POLLIN" is directly included'),
        (701, 13, 'no header providing "poll" is directly included'),
        (1497, 22, 'no header providing "PATH_MAX" is directly included'),
        (1499, 9, 'no header providing "realpath" is directly included'),
        (1520, 3, 'no header providing "pid_t" is directly included'),
        (1527, 21, 'no header providing "fcntl" is directly included'),
        (1527, 39, 'no header providing "F_GETFD" is directly included'),
        (1530, 23, 'no header providing "F_SETFD" is directly included'),
        (1531, 64, 'no header providing "FD_CLOEXEC" is directly included'),
        (1644, 32, 'no header providing "SIGKILL" is directly included'),
    ),
    "bench/compare.cpp": (
        (78, 36, 'no header providing "std::format_string" is directly included'),
    ),
    "bench/large_compare/main.cpp": (
        (43, 1, "included header types.h is not used directly"),
        (65, 20, 'no header providing "PATH_MAX" is directly included'),
        (70, 9, 'no header providing "realpath" is directly included'),
        (225, 35, 'no header providing "pid_t" is directly included'),
        (444, 11, 'no header providing "ssize_t" is directly included'),
        (527, 50, 'no header providing "UINT64_C" is directly included'),
        (1164, 21, 'no header providing "SIGHUP" is directly included'),
        (1166, 21, 'no header providing "SIGQUIT" is directly included'),
        (1207, 3, 'no header providing "sigset_t" is directly included'),
        (1212, 27, 'no header providing "SIG_SETMASK" is directly included'),
        (1214, 21, 'no header providing "SIGPIPE" is directly included'),
    ),
    "bench/shm/fluent_bench.cpp": (
        (172, 28, 'no header providing "UINT64_C" is directly included'),
    ),
    "bench/shm/large_object_bench.cpp": (
        (47, 34, 'no header providing "UINT64_C" is directly included'),
    ),
    "bench/shm/shm_bench.cpp": (
        (74, 1, "included header types.h is not used directly"),
        (164, 3, 'no header providing "pid_t" is directly included'),
        (211, 28, 'no header providing "std::format_string" is directly included'),
        (1044, 22, 'no header providing "PATH_MAX" is directly included'),
        (1046, 9, 'no header providing "realpath" is directly included'),
        (1067, 21, 'no header providing "fcntl" is directly included'),
        (1067, 39, 'no header providing "F_GETFD" is directly included'),
        (1070, 23, 'no header providing "F_SETFD" is directly included'),
        (1071, 64, 'no header providing "FD_CLOEXEC" is directly included'),
        (1143, 10, 'no header providing "pollfd" is directly included'),
        (1146, 19, 'no header providing "POLLIN" is directly included'),
        (1150, 23, 'no header providing "poll" is directly included'),
        (1165, 11, 'no header providing "ssize_t" is directly included'),
        (1214, 32, 'no header providing "SIGKILL" is directly included'),
        (2559, 44, 'no header providing "X_OK" is directly included'),
    ),
    "bindings/c/src/mpmc_shm.c": (
        (86, 1, "included header file.h is not used directly"),
        (90, 1, "included header types.h is not used directly"),
        (131, 1, 'no header providing "static_assert" is directly included'),
        (398, 3, 'no header providing "dev_t" is directly included'),
        (400, 3, 'no header providing "ino_t" is directly included'),
        (446, 7, 'no header providing "clock_gettime" is directly included'),
        (446, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (462, 9, 'no header providing "nanosleep" is directly included'),
        (513, 20, 'no header providing "open" is directly included'),
        (513, 41, 'no header providing "O_RDONLY" is directly included'),
        (513, 52, 'no header providing "O_CLOEXEC" is directly included'),
        (513, 64, 'no header providing "O_NOFOLLOW" is directly included'),
        (519, 5, 'no header providing "ssize_t" is directly included'),
        (1128, 35, 'no header providing "off_t" is directly included'),
        (1182, 68, 'no header providing "LOCK_NB" is directly included'),
        (1184, 9, 'no header providing "flock" is directly included'),
        (1229, 40, 'no header providing "LOCK_EX" is directly included'),
        (1234, 40, 'no header providing "LOCK_SH" is directly included'),
        (1244, 9, 'no header providing "openat" is directly included'),
        (1244, 30, 'no header providing "O_RDWR" is directly included'),
        (1244, 39, 'no header providing "O_CREAT" is directly included'),
        (1262, 39, 'no header providing "AT_SYMLINK_NOFOLLOW" is directly included'),
        (1347, 42, 'no header providing "O_DIRECTORY" is directly included'),
        (1455, 27, 'no header providing "LOCK_UN" is directly included'),
        (1674, 57, 'no header providing "S_IFMT" is directly included'),
        (1711, 15, 'no header providing "fcntl" is directly included'),
        (1711, 33, 'no header providing "F_GETFD" is directly included'),
        (1715, 28, 'no header providing "F_SETFD" is directly included'),
        (1716, 50, 'no header providing "FD_CLOEXEC" is directly included'),
        (1760, 41, 'no header providing "O_EXCL" is directly included'),
        (1906, 8, 'no header providing "pthread_once_t" is directly included'),
    ),
    "bindings/c/tests/test_exhaustion_concurrent.c": (
        (80, 3, 'no header providing "pthread_t" is directly included'),
        (92, 7, 'no header providing "_Exit" is directly included'),
    ),
    "bindings/c/tests/test_mixed.c": (
        (51, 5, 'no header providing "abort" is directly included'),
        (108, 60, 'no header providing "pthread_t" is directly included'),
        (154, 7, 'no header providing "_Exit" is directly included'),
    ),
    "bindings/c/tests/test_shm_core.c": (
        (39, 1, "included header types.h is not used directly"),
        (182, 3, 'no header providing "pid_t" is directly included'),
        (213, 39, 'no header providing "O_RDWR" is directly included'),
        (278, 35, 'no header providing "O_CREAT" is directly included'),
        (278, 45, 'no header providing "O_EXCL" is directly included'),
        (369, 10, 'no header providing "ssize_t" is directly included'),
    ),
    "bindings/c/tests/test_shm_lifecycle_stress.c": (
        (51, 1, "included header types.h is not used directly"),
        (108, 10, 'no header providing "dirent" is directly included'),
        (212, 5, 'no header providing "pid_t" is directly included'),
        (286, 46, 'no header providing "O_RDWR" is directly included'),
        (347, 16, 'no header providing "SIGPIPE" is directly included'),
    ),
    "bindings/c/tests/test_shm_process.c": (
        (38, 1, "included header types.h is not used directly"),
        (218, 3, 'no header providing "ssize_t" is directly included'),
        (224, 29, 'no header providing "pid_t" is directly included'),
    ),
    "bindings/c/tests/test_shm_requeue.c": (
        (35, 1, "included header types.h is not used directly"),
        (299, 40, 'no header providing "pid_t" is directly included'),
    ),
    "bindings/c/tests/test_shm_sizes.c": (
        (38, 1, "included header types.h is not used directly"),
        (210, 3, 'no header providing "ssize_t" is directly included'),
        (220, 30, 'no header providing "pid_t" is directly included'),
    ),
    "bindings/c/tests/test_stress.c": (
        (72, 5, 'no header providing "abort" is directly included'),
        (136, 3, 'no header providing "clock_gettime" is directly included'),
        (136, 17, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (161, 42, 'no header providing "pthread_t" is directly included'),
        (234, 35, 'no header providing "size_t" is directly included'),
        (292, 7, 'no header providing "_Exit" is directly included'),
    ),
    "bindings/cpp/include/mpmc/shm_fluent.hpp": (
        (295, 24, 'no header providing "UINT64_C" is directly included'),
        (310, 34, 'no header providing "UINT32_C" is directly included'),
    ),
    "bindings/cpp/tests/test_shm_cpp.cpp": (
        (31, 1, "included header wait.h is not used directly"),
    ),
    "bindings/cpp/tests/test_shm_fluent.cpp": (
        (40, 1, "included header types.h is not used directly"),
        (207, 22, 'no header providing "std::format_string" is directly included'),
        (289, 24, 'no header providing "UINT64_C" is directly included'),
        (299, 23, 'no header providing "UINT32_C" is directly included'),
        (1733, 27, 'no header providing "pid_t" is directly included'),
        (2879, 42, 'no header providing "UINT16_C" is directly included'),
    ),
    "examples/c/01_job_queue.c": (
        (50, 5, 'no header providing "abort" is directly included'),
    ),
    "examples/c/02_worker_pool.c": (
        (64, 7, 'no header providing "strerror_r" is directly included'),
        (139, 22, 'no header providing "pthread_t" is directly included'),
    ),
    "examples/c/03_ping_pong.c": (
        (49, 1, "included header types.h is not used directly"),
        (82, 7, 'no header providing "strerror_r" is directly included'),
        (107, 7, 'no header providing "clock_gettime" is directly included'),
        (107, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (119, 9, 'no header providing "nanosleep" is directly included'),
        (349, 3, 'no header providing "pid_t" is directly included'),
    ),
    "examples/c/04_zero_copy.c": (
        (119, 7, 'no header providing "clock_gettime" is directly included'),
        (119, 21, 'no header providing "CLOCK_REALTIME" is directly included'),
    ),
    "examples/c/05_backpressure.c": (
        (73, 7, 'no header providing "clock_gettime" is directly included'),
        (73, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (85, 9, 'no header providing "nanosleep" is directly included'),
        (91, 21, 'no header providing "CLOCK_REALTIME" is directly included'),
    ),
    "examples/c/06_large_object.c": (
        (152, 7, 'no header providing "clock_gettime" is directly included'),
        (152, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (851, 23, 'no header providing "CLOCK_REALTIME" is directly included'),
        (882, 3, 'no header providing "pthread_t" is directly included'),
    ),
    "examples/cpp/03_ping_pong.cpp": (
        (48, 1, "included header types.h is not used directly"),
        (190, 5, 'no header providing "pid_t" is directly included'),
    ),
    "examples/cpp/06_large_object.cpp": (
        (43, 34, 'no header providing "UINT64_C" is directly included'),
    ),
}

# Exact diagnostics the annotation-stripped audit must reproduce on Linux with
# the pinned LLVM release clang-tidy 18.1.8.  The x86_64 and arm64 Quality lanes
# reported this identical set after every annotation was stripped.  Most are
# LLVM 18 glibc header-model gaps: the declaring header is included directly,
# but the model cannot map the named POSIX/BSD symbol or C23 macro.  The
# remaining unused-header findings are intentional transitive or platform
# includes and mirror the reviewed Darwin exceptions.  A new or stale entry
# fails.
LINUX_INCLUDE_CLEANER_ALLOWLIST: dict[str, tuple[tuple[int, int, str], ...]] = {
    "bench/bench_header.c": (
        (86, 17, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (114, 40, 'no header providing "pthread_t" is directly included'),
    ),
    "bench/comparators/nats_bench.cpp": (
        (42, 1, "included header in.h is not used directly"),
        (45, 1, "included header new is not used directly"),
        (56, 1, "included header types.h is not used directly"),
        (98, 35, 'no header providing "UINT64_C" is directly included'),
        (359, 21, 'no header providing "SOL_SOCKET" is directly included'),
        (359, 33, 'no header providing "SO_SNDBUF" is directly included'),
        (361, 33, 'no header providing "SO_RCVBUF" is directly included'),
        (598, 14, 'no header providing "pollfd" is directly included'),
        (601, 23, 'no header providing "POLLIN" is directly included'),
        (604, 27, 'no header providing "poll" is directly included'),
        (1114, 3, 'no header providing "pid_t" is directly included'),
        (1192, 63, 'no header providing "WNOHANG" is directly included'),
        (1197, 12, 'no header providing "WIFEXITED" is directly included'),
        (1197, 33, 'no header providing "WEXITSTATUS" is directly included'),
        (1480, 23, 'no header providing "mkdtemp" is directly included'),
    ),
    "bench/comparators/resp_bench.cpp": (
        (57, 1, "included header types.h is not used directly"),
        (364, 21, 'no header providing "SOL_SOCKET" is directly included'),
        (364, 33, 'no header providing "SO_SNDBUF" is directly included'),
        (366, 33, 'no header providing "SO_RCVBUF" is directly included'),
        (695, 14, 'no header providing "pollfd" is directly included'),
        (698, 23, 'no header providing "POLLIN" is directly included'),
        (701, 13, 'no header providing "poll" is directly included'),
        (1520, 3, 'no header providing "pid_t" is directly included'),
    ),
    "bench/large_compare/main.cpp": (
        (36, 1, "included header pthread.h is not used directly"),
        (77, 20, 'no header providing "PATH_MAX" is directly included'),
        (79, 9, 'no header providing "ssize_t" is directly included'),
        (527, 50, 'no header providing "UINT64_C" is directly included'),
        (1207, 3, 'no header providing "sigset_t" is directly included'),
    ),
    "bench/shm/fluent_bench.cpp": (
        (172, 28, 'no header providing "UINT64_C" is directly included'),
    ),
    "bench/shm/large_object_bench.cpp": (
        (47, 34, 'no header providing "UINT64_C" is directly included'),
        (905, 10, 'no header providing "rusage" is directly included'),
    ),
    "bench/shm/shm_bench.cpp": (
        (74, 1, "included header types.h is not used directly"),
        (1143, 10, 'no header providing "pollfd" is directly included'),
        (1146, 19, 'no header providing "POLLIN" is directly included'),
        (1150, 23, 'no header providing "poll" is directly included'),
    ),
    "bindings/c/src/mpmc_shm.c": (
        (446, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (1001, 10, 'no header providing "statfs" is directly included'),
        (1003, 7, 'no header providing "fstatfs" is directly included'),
        (1906, 8, 'no header providing "pthread_once_t" is directly included'),
    ),
    "bindings/c/tests/test_exhaustion_concurrent.c": (
        (80, 3, 'no header providing "pthread_t" is directly included'),
    ),
    "bindings/c/tests/test_mixed.c": (
        (108, 60, 'no header providing "pthread_t" is directly included'),
    ),
    "bindings/c/tests/test_shm_core.c": (
        (197, 9, 'no header providing "WIFEXITED" is directly included'),
        (197, 36, 'no header providing "WEXITSTATUS" is directly included'),
    ),
    "bindings/c/tests/test_shm_requeue.c": (
        (303, 9, 'no header providing "WIFEXITED" is directly included'),
        (305, 9, 'no header providing "WEXITSTATUS" is directly included'),
    ),
    "bindings/c/tests/test_stress.c": (
        (136, 17, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (161, 42, 'no header providing "pthread_t" is directly included'),
    ),
    "bindings/cpp/include/mpmc/shm_fluent.hpp": (
        (295, 24, 'no header providing "UINT64_C" is directly included'),
        (310, 34, 'no header providing "UINT32_C" is directly included'),
    ),
    "bindings/cpp/tests/test_shm_cpp.cpp": (
        (31, 1, "included header wait.h is not used directly"),
    ),
    "bindings/cpp/tests/test_shm_fluent.cpp": (
        (40, 1, "included header types.h is not used directly"),
        (289, 24, 'no header providing "UINT64_C" is directly included'),
        (299, 23, 'no header providing "UINT32_C" is directly included'),
        (1733, 27, 'no header providing "pid_t" is directly included'),
        (1738, 9, 'no header providing "WIFEXITED" is directly included'),
        (1741, 11, 'no header providing "WEXITSTATUS" is directly included'),
        (2879, 42, 'no header providing "UINT16_C" is directly included'),
    ),
    "examples/c/02_worker_pool.c": (
        (139, 22, 'no header providing "pthread_t" is directly included'),
    ),
    "examples/c/03_ping_pong.c": (
        (107, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
    ),
    "examples/c/04_zero_copy.c": (
        (119, 21, 'no header providing "CLOCK_REALTIME" is directly included'),
    ),
    "examples/c/05_backpressure.c": (
        (73, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (91, 21, 'no header providing "CLOCK_REALTIME" is directly included'),
    ),
    "examples/c/06_large_object.c": (
        (152, 21, 'no header providing "CLOCK_MONOTONIC" is directly included'),
        (851, 23, 'no header providing "CLOCK_REALTIME" is directly included'),
        (882, 3, 'no header providing "pthread_t" is directly included'),
    ),
    "examples/cpp/03_ping_pong.cpp": (
        (328, 17, 'no header providing "WIFEXITED" is directly included'),
        (328, 38, 'no header providing "WEXITSTATUS" is directly included'),
        (330, 11, 'no header providing "WIFSIGNALED" is directly included'),
        (336, 17, 'no header providing "WTERMSIG" is directly included'),
    ),
    "examples/cpp/06_large_object.cpp": (
        (43, 34, 'no header providing "UINT64_C" is directly included'),
    ),
}

INCLUDE_CLEANER_BASELINES: dict[tuple[str, str], IncludeCleanerBaseline] = {
    ("linux", "18.1.8"): IncludeCleanerBaseline(
        platform="linux",
        tool_version="18.1.8",
        allowlist=LINUX_INCLUDE_CLEANER_ALLOWLIST,
    ),
    ("darwin", "18.1.8"): IncludeCleanerBaseline(
        platform="darwin",
        tool_version="18.1.8",
        allowlist=DARWIN_INCLUDE_CLEANER_ALLOWLIST,
    ),
}


def include_cleaner_baseline(
    platform_name: str, tool_version: str
) -> IncludeCleanerBaseline:
    """Return the reviewed baseline for one platform and clang-tidy version."""
    if platform_name == "darwin":
        platform = "darwin"
    elif platform_name.startswith("linux"):
        platform = "linux"
    else:
        platform = platform_name
    baseline = INCLUDE_CLEANER_BASELINES.get((platform, tool_version))
    if baseline is None:
        reviewed = ", ".join(
            f"{key[0]} clang-tidy {key[1]}" for key in sorted(INCLUDE_CLEANER_BASELINES)
        )
        msg = (
            "clang-tidy: no reviewed include-cleaner baseline for "
            f"{platform} clang-tidy {tool_version}; reviewed: {reviewed}"
        )
        raise SystemExit(msg)
    return baseline


TOOL_VERSION_PATTERN = re.compile(r"\b(\d+\.\d+\.\d+)\b")


def clang_tidy_version(tidy: str) -> str:
    """Return the MAJOR.MINOR.PATCH version printed by the selected binary."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [tidy, "--version"],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    output = (result.stdout + result.stderr).strip()
    match = TOOL_VERSION_PATTERN.search(output)
    if result.returncode != 0 or match is None:
        msg = f"clang-tidy: could not determine the version of {tidy}:\n{output}"
        raise SystemExit(msg)
    return match.group(1)


NOLINT_DIRECTIVE = re.compile(
    r"NOLINT(?P<kind>BEGIN|END|NEXTLINE)?(?P<checks>\s*\([^)]*\))?"
)


def _nolint_mentions_include_cleaner(match: re.Match[str]) -> bool:
    """Return True when one NOLINT directive suppresses include-cleaner."""
    checks = match.group("checks")
    if checks is None:
        # A bare NOLINT suppresses every check, including include-cleaner.
        return True
    return INCLUDE_CLEANER_CHECK in checks


def _nolint_directives(
    lines: list[str],
) -> list[tuple[int, re.Match[str]]]:
    """Return every NOLINT directive that appears inside a C/C++ comment."""
    directives: list[tuple[int, re.Match[str]]] = []
    for index, line in enumerate(lines):
        for match in NOLINT_DIRECTIVE.finditer(line):
            comment = line.rfind("//", 0, match.start())
            block = line.rfind("/*", 0, match.start())
            if comment == -1 and block == -1:
                continue
            directives.append((index, match))
    return directives


def _include_cleaner_removals(
    directives: list[tuple[int, re.Match[str]]],
) -> set[tuple[int, int]]:
    """Return the line/column positions of include-cleaner NOLINTs to remove."""
    remove: set[tuple[int, int]] = set()
    stack: list[tuple[int, re.Match[str]]] = []
    for index, match in directives:
        kind = match.group("kind")
        if kind == "BEGIN":
            stack.append((index, match))
        elif kind == "END":
            if stack:
                begin_index, begin_match = stack.pop()
                if _nolint_mentions_include_cleaner(
                    begin_match
                ) or _nolint_mentions_include_cleaner(match):
                    remove.add((begin_index, begin_match.start()))
                    remove.add((index, match.start()))
        elif _nolint_mentions_include_cleaner(match):
            remove.add((index, match.start()))
    # An unmatched BEGIN/END still suppresses include-cleaner on its own line.
    for index, match in stack:
        if _nolint_mentions_include_cleaner(match):
            remove.add((index, match.start()))
    return remove


def _remove_nolint_directives(lines: list[str], remove: set[tuple[int, int]]) -> None:
    """Delete marked NOLINT tokens from their lines without changing line count."""
    by_line: dict[int, list[int]] = {}
    for index, start in remove:
        by_line.setdefault(index, []).append(start)
    for index, starts in by_line.items():
        line = lines[index]
        for start in sorted(starts, reverse=True):
            directive = NOLINT_DIRECTIVE.match(line, start)
            if directive is not None:
                line = line[: directive.start()] + line[directive.end() :]
        lines[index] = line


def strip_include_cleaner_nolints(text: str) -> str:
    """Remove every `misc-include-cleaner` NOLINT while preserving line count.

    NOLINTBEGIN/NOLINTEND are handled as pairs: if either end names the
    include-cleaner check, both directives are removed so the audit copy stays
    balanced.  Other check names are not relevant because the audit runs only
    the include-cleaner check.
    """
    lines = text.splitlines(keepends=True)
    remove = _include_cleaner_removals(_nolint_directives(lines))
    _remove_nolint_directives(lines, remove)
    return "".join(lines)


def _run_include_cleaner(
    tidy: str, source: str, flags: tuple[str, ...], cwd: Path
) -> tuple[str, int, str]:
    """Run only `misc-include-cleaner` on one source in an audit copy."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            tidy,
            f"--config-file={ROOT_CONFIG}",
            "--checks=-*,misc-include-cleaner",
            "--quiet",
            source,
            "--",
            *flags,
        ],
        cwd=cwd,
        check=False,
        capture_output=True,
        text=True,
    )
    return source, result.returncode, result.stdout + result.stderr


def _include_cleaner_diagnostics(
    output: str, copy_root: Path
) -> tuple[set[str], list[str]]:
    """Return the exact diagnostics in one audit output and unparsed errors."""
    prefix = f"{copy_root}/"
    found: set[str] = set()
    malformed: list[str] = []
    for raw in output.splitlines():
        if INCLUDE_CLEANER_CHECK not in raw:
            continue
        line = raw.removeprefix(prefix)
        match = INCLUDE_CLEANER_DIAGNOSTIC.match(line)
        if match is None:
            if " error: " in line:
                malformed.append(raw)
            continue
        found.add(
            f"{match.group('path')}:{match.group('line')}:"
            f"{match.group('column')}: {match.group('message')}"
        )
    return found, malformed


def _flat_include_cleaner_allowlist(
    allowlist: Mapping[str, tuple[tuple[int, int, str], ...]],
) -> set[str]:
    """Return one canonical ``path:line:column: message`` entry per diagnostic."""
    return {
        f"{path}:{line}:{column}: {message}"
        for path, entries in allowlist.items()
        for line, column, message in entries
    }


def _include_cleaner_difference(
    observed: set[str], allowlist: set[str]
) -> tuple[list[str], list[str]]:
    """Return the new and stale diagnostics for one exact allowlist."""
    return sorted(observed - allowlist), sorted(allowlist - observed)


def include_cleaner_audit(
    tidy: str,
    units: list[TranslationUnit],
    execution_root: Path,
    jobs: int,
    baseline: IncludeCleanerBaseline,
) -> None:
    """Prove the include-cleaner annotations hide no first-party finding.

    The audit copies every tracked first-party C/C++ file, removes every
    `misc-include-cleaner` NOLINT, and analyzes each unit with the copy as the
    working directory.  Relative include roots therefore resolve inside the
    copy, while Bazel output roots still resolve through the execution root.
    The selected platform/toolchain baseline must be reproduced exactly; an
    extra or missing entry fails.
    """
    expected = _flat_include_cleaner_allowlist(baseline.allowlist)
    observed: set[str] = set()
    failures: list[tuple[str, str]] = []
    with tempfile.TemporaryDirectory(prefix="mpmc-include-cleaner-") as tmp:
        copy_root = Path(tmp).resolve()
        for path in tracked_first_party_files():
            copy_source = copy_root / path
            copy_source.parent.mkdir(parents=True, exist_ok=True)
            text = (ROOT / path).read_text(encoding="utf-8", errors="replace")
            copy_source.write_text(
                strip_include_cleaner_nolints(text), encoding="utf-8"
            )
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            pending = [
                pool.submit(
                    _run_include_cleaner,
                    tidy,
                    unit.source,
                    localize_flags(unit.flags, execution_root),
                    copy_root,
                )
                for unit in units
            ]
            for future in as_completed(pending):
                failed_source, returncode, output = future.result()
                found, malformed = _include_cleaner_diagnostics(output, copy_root)
                observed.update(found)
                if malformed:
                    failures.append((failed_source, "\n".join(malformed)))
                elif returncode != 0 and not found:
                    failures.append((failed_source, output))
    new, stale = _include_cleaner_difference(observed, expected)
    for diagnostic in new:
        print(  # noqa: T201 - CLI output
            f"clang-tidy include-cleaner audit: new diagnostic: {diagnostic}",
            file=sys.stderr,
        )
    for diagnostic in stale:
        print(  # noqa: T201 - CLI output
            f"clang-tidy include-cleaner audit: stale allowlist entry: {diagnostic}",
            file=sys.stderr,
        )
    for failed_source, output in failures:
        print(  # noqa: T201 - CLI output
            f"clang-tidy include-cleaner audit: {failed_source}",
            file=sys.stderr,
        )
        print(output, file=sys.stderr)  # noqa: T201 - CLI output
    if failures or new or stale:
        msg = (
            "clang-tidy: include-cleaner audit failed after annotations were "
            f"stripped ({len(new)} new, {len(stale)} stale, "
            f"{len(failures)} unparsed)"
        )
        raise SystemExit(msg)
    if expected:
        print(  # noqa: T201 - CLI output
            "clang-tidy: include-cleaner audit: "
            f"{len(units)} units reproduced {len(expected)} reviewed "
            f"{baseline.platform} clang-tidy {baseline.tool_version} diagnostics"
        )
    else:
        print(  # noqa: T201 - CLI output
            "clang-tidy: include-cleaner audit: "
            f"{len(units)} units passed with annotations stripped"
        )


# The self-test deliberately declares the checked function itself, without a
# libc header.  Apple SDK and glibc `_FORTIFY_SOURCE` builds rewrite the real
# `memcpy` name into a macro or builtin, so a libc-based fixture would not
# exercise the check on every host.
SELFTEST_HEADER = (
    "#include <stddef.h>\n\n"
    "void *memcpy(void *destination, const void *source, size_t count);\n\n"
)
SELFTEST_CALL = (
    "  (void)memcpy(destination, source, count);"
    " // NOLINT(misc-include-cleaner): fixture\n"
)
SELFTEST_UNSAFE = (
    SELFTEST_HEADER
    + "void analyzer_probe(void *destination, const void *source, size_t count) {\n"
    + SELFTEST_CALL
    + "}\n"
)
SELFTEST_SUPPRESSED = (
    SELFTEST_HEADER
    + "void analyzer_probe(void *destination, const void *source, size_t count) {\n"
    + "  // NOLINTNEXTLINE("
    + ANALYZER_CHECK
    + "): self-test of the line-local Annex-K exemption\n"
    + SELFTEST_CALL
    + "}\n"
)


def run_dependency_selftest(compiler: str) -> None:
    """Prove the preprocessor scan ignores headers behind an inactive branch."""
    with tempfile.TemporaryDirectory(prefix="mpmc-dependency-selftest-") as tmp:
        directory = Path(tmp)
        (directory / "live.h").write_text("#pragma once\n", encoding="utf-8")
        (directory / "dead.h").write_text("#pragma once\n", encoding="utf-8")
        (directory / "source.c").write_text(
            '#include "live.h"\n'
            "#if 0\n"
            '#include "dead.h"\n'
            "#endif\n"
            "#ifdef NEVER_DEFINED\n"
            '#include "dead.h"\n'
            "#endif\n"
            "int probe;\n",
            encoding="utf-8",
        )
        headers = preprocessor_headers(compiler, "source.c", (), directory, directory)
        if "live.h" not in headers or "dead.h" in headers:
            msg = (
                "clang-tidy: dependency self-test failed; inactive-branch "
                f"headers were not excluded: {sorted(headers)}"
            )
            raise SystemExit(msg)


def run_check_specific_selftest(tidy: str) -> None:
    """Prove a check-specific NOLINT leaves other checks on the line active."""
    checks = "-*,readability-redundant-declaration,readability-identifier-length"

    def diagnose(fixture: str) -> str:
        with tempfile.TemporaryDirectory(prefix="mpmc-check-specific-") as tmp:
            source = Path(tmp) / "fixture.c"
            source.write_text(fixture, encoding="utf-8")
            result = subprocess.run(  # noqa: S603 - fixed argv, no shell
                [
                    tidy,
                    f"--config-file={ROOT_CONFIG}",
                    f"--checks={checks}",
                    "--quiet",
                    str(source),
                    "--",
                    "-std=c11",
                ],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
        return result.stdout + result.stderr

    unsuppressed = (
        "extern int fixture_probe(const char *x);\n"
        "extern int fixture_probe(const char *x);\n"
    )
    if "readability-redundant-declaration" not in diagnose(unsuppressed):
        msg = (
            "clang-tidy: check-specific NOLINT self-test failed; the "
            "unsuppressed duplicate declaration was not reported"
        )
        raise SystemExit(msg)
    fixture = (
        "extern int fixture_probe(const char *x);\n"
        "// NOLINTNEXTLINE(readability-redundant-declaration): fixture\n"
        "extern int fixture_probe(const char *x);\n"
    )
    output = diagnose(fixture)
    identifier = "readability-identifier-length" in output
    redundant = "readability-redundant-declaration" in output
    if not identifier or redundant:
        msg = (
            "clang-tidy: check-specific NOLINT self-test failed; "
            "readability-redundant-declaration must be suppressed while "
            f"readability-identifier-length still reports:\n{output}"
        )
        raise SystemExit(msg)


def run_include_cleaner_selftest(tidy: str) -> None:
    """Prove include-cleaner annotations are honored and can be stripped."""
    used = (
        "#include <stdio.h>\n"
        "#include <pthread.h>\n"
        'int main(void) { return puts("x") < 0; }\n'
    )
    suppressed = (
        "#include <stdio.h>\n"
        "// NOLINTNEXTLINE(misc-include-cleaner): fixture\n"
        "#include <pthread.h>\n"
        'int main(void) { return puts("x") < 0; }\n'
    )
    with tempfile.TemporaryDirectory(prefix="mpmc-include-cleaner-selftest-") as tmp:
        directory = Path(tmp)
        (directory / "used.c").write_text(used, encoding="utf-8")
        (directory / "suppressed.c").write_text(suppressed, encoding="utf-8")
        (directory / "stripped.c").write_text(
            strip_include_cleaner_nolints(suppressed), encoding="utf-8"
        )
        _, used_status, used_output = _run_include_cleaner(
            tidy, "used.c", (), directory
        )
        _, suppressed_status, suppressed_output = _run_include_cleaner(
            tidy, "suppressed.c", (), directory
        )
        _, stripped_status, stripped_output = _run_include_cleaner(
            tidy, "stripped.c", (), directory
        )
    if used_status == 0 or INCLUDE_CLEANER_CHECK not in used_output:
        msg = (
            "clang-tidy: include-cleaner self-test did not report the unused "
            f"header:\n{used_output}"
        )
        raise SystemExit(msg)
    if suppressed_status != 0 or INCLUDE_CLEANER_CHECK in suppressed_output:
        msg = (
            "clang-tidy: include-cleaner self-test line-local suppression "
            f"failed:\n{suppressed_output}"
        )
        raise SystemExit(msg)
    if stripped_status == 0 or INCLUDE_CLEANER_CHECK not in stripped_output:
        msg = (
            "clang-tidy: include-cleaner self-test did not restore the "
            f"finding after stripping the annotation:\n{stripped_output}"
        )
        raise SystemExit(msg)


def run_include_cleaner_allowlist_selftest() -> None:
    """Prove the platform audit compares exact diagnostics and rejects drift."""
    copy_root = Path(tempfile.gettempdir()) / "mpmc-include-cleaner-fixture"
    output = (
        f'{copy_root}/probe.c:4:7: error: no header providing "pid_t" is '
        "directly included [misc-include-cleaner,-warnings-as-errors]\n"
        f"{copy_root}/probe.c:9:2: error: included header new is not used "
        "directly [misc-include-cleaner]\n"
    )
    observed, malformed = _include_cleaner_diagnostics(output, copy_root)
    expected = {
        'probe.c:4:7: no header providing "pid_t" is directly included',
        "probe.c:9:2: included header new is not used directly",
    }
    if malformed or observed != expected:
        msg = (
            "clang-tidy: include-cleaner allowlist self-test did not parse the "
            f"fixture diagnostics: observed={observed}, malformed={malformed}"
        )
        raise SystemExit(msg)
    if _include_cleaner_difference(observed, expected) != ([], []):
        msg = "clang-tidy: include-cleaner allowlist self-test rejected an exact match"
        raise SystemExit(msg)
    new, stale = _include_cleaner_difference(
        observed | {"probe.c:12:1: new finding"}, expected
    )
    if new != ["probe.c:12:1: new finding"] or stale:
        msg = (
            "clang-tidy: include-cleaner allowlist self-test did not reject a "
            f"new diagnostic: new={new}, stale={stale}"
        )
        raise SystemExit(msg)
    new, stale = _include_cleaner_difference(
        observed, expected | {"probe.c:20:1: stale finding"}
    )
    if new or stale != ["probe.c:20:1: stale finding"]:
        msg = (
            "clang-tidy: include-cleaner allowlist self-test did not reject a "
            f"stale entry: new={new}, stale={stale}"
        )
        raise SystemExit(msg)

    _include_cleaner_baseline_selftest()


def _include_cleaner_baseline_selftest() -> None:
    """Prove baseline selection is exact and Linux drift is rejected."""
    if include_cleaner_baseline("linux", "18.1.8").platform != "linux":
        msg = "clang-tidy: include-cleaner baseline self-test rejected Linux"
        raise SystemExit(msg)
    if include_cleaner_baseline("darwin", "18.1.8").platform != "darwin":
        msg = "clang-tidy: include-cleaner baseline self-test rejected Darwin"
        raise SystemExit(msg)
    for platform_name, version in (
        ("linux", "18.1.2"),
        ("darwin", "18.1.3"),
        ("win32", "18.1.3"),
    ):
        try:
            include_cleaner_baseline(platform_name, version)
        except SystemExit:
            continue
        msg = (
            "clang-tidy: include-cleaner baseline self-test accepted an "
            f"unreviewed platform/toolchain: {platform_name} {version}"
        )
        raise SystemExit(msg)

    linux = _flat_include_cleaner_allowlist(LINUX_INCLUDE_CLEANER_ALLOWLIST)
    missing = min(linux)
    new, stale = _include_cleaner_difference(linux - {missing}, linux)
    if new or stale != [missing]:
        msg = (
            "clang-tidy: include-cleaner Linux baseline self-test did not "
            f"reject a missing entry: new={new}, stale={stale}"
        )
        raise SystemExit(msg)
    extra = "bindings/c/src/mpmc_shm.c:1:1: synthetic extra finding"
    new, stale = _include_cleaner_difference(linux | {extra}, linux)
    if new != [extra] or stale:
        msg = (
            "clang-tidy: include-cleaner Linux baseline self-test did not "
            f"reject an extra diagnostic: new={new}, stale={stale}"
        )
        raise SystemExit(msg)


def run_selftest(tidy: str) -> None:
    """Prove the Annex-K check is active and a line-local NOLINT is honored."""
    with tempfile.TemporaryDirectory(prefix="mpmc-clang-tidy-selftest-") as tmp:
        directory = Path(tmp)
        cases = (
            ("unsafe.c", SELFTEST_UNSAFE, True),
            ("suppressed.c", SELFTEST_SUPPRESSED, False),
        )
        for name, contents, expect_finding in cases:
            source = directory / name
            source.write_text(contents, encoding="utf-8")
            result = subprocess.run(  # noqa: S603 - fixed argv, no shell
                [
                    tidy,
                    f"--config-file={ROOT_CONFIG}",
                    "--quiet",
                    str(source),
                    "--",
                    "-std=c11",
                ],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            output = result.stdout + result.stderr
            reported = ANALYZER_CHECK in output
            if expect_finding and not (reported and result.returncode != 0):
                msg = (
                    "clang-tidy: self-test did not report the active "
                    f"{ANALYZER_CHECK} check:\n{output}"
                )
                raise SystemExit(msg)
            if not expect_finding and (reported or result.returncode != 0):
                msg = (
                    "clang-tidy: self-test line-local suppression failed for "
                    f"{ANALYZER_CHECK}:\n{output}"
                )
                raise SystemExit(msg)


def _family_narrowing_violations(
    config_text: str,
    docs_text: str,
    exceptions: Mapping[tuple[str, str], str],
) -> list[str]:
    """Return enabled-family checks disabled without a documented exception."""
    violations: list[str] = []
    for family in ENABLED_FAMILIES:
        pattern = re.compile(
            rf'^\s*-\s*["\']?-({re.escape(family)}-[^"\'\s]+)["\']?\s*$',
            re.MULTILINE,
        )
        for match in pattern.finditer(config_text):
            check = match.group(1)
            reason = exceptions.get((family, check))
            if reason is None:
                violations.append(f"{check} is disabled without a documented exception")
            elif reason not in docs_text:
                violations.append(
                    f"{check} exception reason {reason!r} is missing from "
                    "docs/operations/quality.md"
                )
    return violations


def _run_family_probe(
    tidy: str, probe: FamilyProbe, directory: Path
) -> tuple[str, int]:
    """Run one temporary family probe and return its output and status."""
    suffix = "h" if probe.header else "cpp"
    source = directory / f"{probe.family}-{probe.check}-probe.{suffix}"
    source.write_text(probe.source, encoding="utf-8")
    argv = [
        tidy,
        f"--config-file={ROOT_CONFIG}",
        "--quiet",
        str(source),
        "--",
        f"-std={probe.std}",
    ]
    if probe.header:
        argv.extend(("-x", "c++-header"))
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        argv,
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    return result.stdout + result.stderr, result.returncode


def run_family_selftest(tidy: str) -> None:
    """Reject undocumented narrowing and prove each enabled family is active."""
    config_text = ROOT_CONFIG.read_text(encoding="utf-8")
    docs_text = QUALITY_DOCS.read_text(encoding="utf-8")
    violations = _family_narrowing_violations(
        config_text, docs_text, FAMILY_NARROWING_EXCEPTIONS
    )
    if violations:
        details = "\n".join(violations)
        msg = f"clang-tidy: family self-test failed; undocumented narrowing:\n{details}"
        raise SystemExit(msg)

    # Prove the checker itself rejects a synthetic negative entry, and that an
    # exception only passes when its reason is present in the documentation.
    synthetic = config_text + '\n  - "-google-runtime-int"\n'
    rejected = _family_narrowing_violations(synthetic, docs_text, {})
    if not any("google-runtime-int" in item for item in rejected):
        msg = "clang-tidy: family self-test did not reject undocumented narrowing"
        raise SystemExit(msg)
    reason = "synthetic self-test exception reason"
    documented = _family_narrowing_violations(
        synthetic,
        docs_text + "\n" + reason + "\n",
        {("google", "google-runtime-int"): reason},
    )
    if documented:
        msg = (
            "clang-tidy: family self-test rejected a documented exception: "
            f"{documented}"
        )
        raise SystemExit(msg)
    undocumented = _family_narrowing_violations(
        synthetic, docs_text, {("google", "google-runtime-int"): reason}
    )
    if not any(reason in item for item in undocumented):
        msg = (
            "clang-tidy: family self-test did not require the exception reason "
            "in docs/operations/quality.md"
        )
        raise SystemExit(msg)

    with tempfile.TemporaryDirectory(prefix="mpmc-family-selftest-") as tmp:
        directory = Path(tmp)
        for probe in FAMILY_PROBES:
            output, returncode = _run_family_probe(tidy, probe, directory)
            if probe.check not in output or returncode == 0:
                msg = (
                    f"clang-tidy: {probe.family} self-test did not report the "
                    f"active {probe.check} check:\n{output}"
                )
                raise SystemExit(msg)
            print(f"clang-tidy: self-test: {probe.check} is active for a probe")  # noqa: T201 - CLI output


def _require_family_glob(family: str, config_text: str) -> None:
    """Require one family glob and reject individually listed family checks."""
    if not re.search(
        rf'^\s*-\s*"{re.escape(family)}-\*"\s*$', config_text, re.MULTILINE
    ):
        msg = f"clang-tidy: {family} self-test requires the family glob in .clang-tidy"
        raise SystemExit(msg)
    individual = re.findall(
        rf'^\s*-\s*"({re.escape(family)}-(?!\*)[^"]+)"\s*$',
        config_text,
        re.MULTILINE,
    )
    if individual:
        msg = (
            f"clang-tidy: {family} self-test rejects individually listed checks "
            f"in the family glob profile: {sorted(individual)}"
        )
        raise SystemExit(msg)


def run_glob_family_selftest(
    tidy: str, family: str, probes: tuple[FamilyProbe, ...]
) -> None:
    """Prove a family glob enables every installed check and each probe fires."""
    config_text = ROOT_CONFIG.read_text(encoding="utf-8")
    _require_family_glob(family, config_text)

    expected = {probe.check for probe in probes}
    if any(probe.family != family for probe in probes):
        msg = f"clang-tidy: {family} self-test has a probe from another family"
        raise SystemExit(msg)

    listed = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [tidy, "--list-checks", f"-checks=-*,{family}-*"],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    available = {
        line.strip()
        for line in (listed.stdout + listed.stderr).splitlines()
        if line.strip().startswith(f"{family}-")
    }
    if available != expected:
        missing = sorted(expected - available)
        extra = sorted(available - expected)
        msg = (
            f"clang-tidy: {family} self-test: probes do not match the installed "
            f"family; missing={missing}, extra={extra}"
        )
        raise SystemExit(msg)

    with tempfile.TemporaryDirectory(prefix=f"mpmc-{family}-selftest-") as tmp:
        directory = Path(tmp)
        for probe in probes:
            output, returncode = _run_family_probe(tidy, probe, directory)
            if probe.check not in output or returncode == 0:
                msg = (
                    f"clang-tidy: {family} self-test did not report the active "
                    f"{probe.check} check:\n{output}"
                )
                raise SystemExit(msg)
            print(f"clang-tidy: self-test: {probe.check} is active for a probe")  # noqa: T201 - CLI output


def _enabled_check_names(tidy: str, directory: Path) -> set[str]:
    """Return every check the root profile resolves as enabled."""
    source = directory / "enabled-checks.cpp"
    source.write_text("int probe_value = 0;\n", encoding="utf-8")
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            tidy,
            "--explain-config",
            f"--config-file={ROOT_CONFIG}",
            str(source),
            "--",
            "-std=c++17",
        ],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    output = result.stdout + result.stderr
    if result.returncode != 0:
        msg = f"clang-tidy: could not resolve the enabled checks:\n{output}"
        raise SystemExit(msg)
    enabled: set[str] = set()
    for line in output.splitlines():
        match = re.match(r"^'(?P<check>[a-z0-9.-]+)' is enabled\b", line)
        if match is not None:
            enabled.add(match.group("check"))
    return enabled


def run_readability_selftest(tidy: str) -> None:
    """Prove the readability glob enables the complete installed family."""
    config_text = ROOT_CONFIG.read_text(encoding="utf-8")
    docs_text = QUALITY_DOCS.read_text(encoding="utf-8")
    _require_family_glob("readability", config_text)
    if any(probe.family != "readability" for probe in READABILITY_PROBES):
        msg = "clang-tidy: readability self-test has a probe from another family"
        raise SystemExit(msg)

    expected = {probe.check for probe in READABILITY_PROBES} | set(
        READABILITY_UNCONFIGURED
    )
    listed = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [tidy, "--list-checks", "-checks=-*,readability-*"],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    available = {
        line.strip()
        for line in (listed.stdout + listed.stderr).splitlines()
        if line.strip().startswith("readability-")
    }
    if available != expected:
        missing = sorted(expected - available)
        extra = sorted(available - expected)
        msg = (
            "clang-tidy: readability self-test: probes do not match the "
            f"installed family; missing={missing}, extra={extra}"
        )
        raise SystemExit(msg)

    documented = " ".join(docs_text.replace("`", "").split())
    for check, reason in READABILITY_UNCONFIGURED.items():
        if reason not in documented:
            msg = (
                "clang-tidy: readability self-test: unconfigured-check reason "
                f"for {check} is missing from docs/operations/quality.md"
            )
            raise SystemExit(msg)

    with tempfile.TemporaryDirectory(prefix="mpmc-readability-selftest-") as tmp:
        directory = Path(tmp)
        enabled = _enabled_check_names(tidy, directory)
        silent = sorted(expected - enabled)
        if silent:
            msg = (
                "clang-tidy: readability self-test: the root profile does not "
                f"resolve the complete family as enabled; missing={silent}"
            )
            raise SystemExit(msg)
        for probe in READABILITY_PROBES:
            output, returncode = _run_family_probe(tidy, probe, directory)
            if probe.check not in output or returncode == 0:
                msg = (
                    "clang-tidy: readability self-test did not report the "
                    f"active {probe.check} check:\n{output}"
                )
                raise SystemExit(msg)
            print(f"clang-tidy: self-test: {probe.check} is active for a probe")  # noqa: T201 - CLI output
        for check in READABILITY_UNCONFIGURED:
            print(  # noqa: T201 - CLI output
                f"clang-tidy: self-test: {check} is enabled without a configured policy"
            )


def run_cppcoreguidelines_selftest(tidy: str) -> None:
    """Prove every enabled cppcoreguidelines check is active and complete."""
    config_text = ROOT_CONFIG.read_text(encoding="utf-8")
    docs_text = QUALITY_DOCS.read_text(encoding="utf-8")
    enabled = set(
        re.findall(
            r'^\s*-\s*"(cppcoreguidelines-[^"]+)"\s*$',
            config_text,
            re.MULTILINE,
        )
    )
    expected = set(CPPCOREGUIDELINES_CHECKS)
    deferred = set(CPPCOREGUIDELINES_DEFERRED)
    if re.search(r'^\s*-\s*"cppcoreguidelines-\*"\s*$', config_text, re.MULTILINE):
        msg = "clang-tidy: cppcoreguidelines self-test rejects the family glob"
        raise SystemExit(msg)
    if enabled != expected:
        missing = sorted(expected - enabled)
        extra = sorted(enabled - expected)
        msg = (
            "clang-tidy: cppcoreguidelines self-test: enabled checks do not "
            f"match the probe table; missing={missing}, extra={extra}"
        )
        raise SystemExit(msg)
    overlap = sorted(enabled & deferred)
    if overlap:
        msg = (
            "clang-tidy: cppcoreguidelines self-test: deferred checks are "
            f"still enabled: {overlap}"
        )
        raise SystemExit(msg)
    for check, reason in CPPCOREGUIDELINES_DEFERRED.items():
        if reason not in docs_text:
            msg = (
                "clang-tidy: cppcoreguidelines self-test: deferred reason for "
                f"{check} is missing from docs/operations/quality.md: {reason!r}"
            )
            raise SystemExit(msg)

    listed = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            tidy,
            "--list-checks",
            "-checks=-*,cppcoreguidelines-*",
        ],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    available = {
        line.strip()
        for line in (listed.stdout + listed.stderr).splitlines()
        if line.strip().startswith("cppcoreguidelines-")
    }
    if available != expected | deferred:
        missing = sorted((expected | deferred) - available)
        extra = sorted(available - expected - deferred)
        msg = (
            "clang-tidy: cppcoreguidelines self-test: profile checks do not "
            f"match the installed family; missing={missing}, extra={extra}"
        )
        raise SystemExit(msg)

    with tempfile.TemporaryDirectory(prefix="mpmc-cppcoreguidelines-selftest-") as tmp:
        directory = Path(tmp)
        for probe in CPPCOREGUIDELINES_PROBES:
            source = directory / f"{probe.check}-probe.cpp"
            source.write_text(probe.source, encoding="utf-8")
            result = subprocess.run(  # noqa: S603 - fixed argv, no shell
                [
                    tidy,
                    f"--config-file={ROOT_CONFIG}",
                    "--quiet",
                    str(source),
                    "--",
                    f"-std={probe.std}",
                ],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            output = result.stdout + result.stderr
            if probe.check not in output or result.returncode == 0:
                msg = (
                    "clang-tidy: cppcoreguidelines self-test did not report "
                    f"the active {probe.check} check:\n{output}"
                )
                raise SystemExit(msg)
            print(f"clang-tidy: self-test: {probe.check} is active for a probe")  # noqa: T201 - CLI output


def main() -> int:
    """Validate the profiles, analyze every translation unit, and report failures."""
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--jobs",
        type=int,
        default=max(1, min(8, os.cpu_count() or 1)),
        help="parallel clang-tidy processes",
    )
    parser.add_argument(
        "--tidy",
        default=os.environ.get("CLANG_TIDY", "clang-tidy"),
        help="clang-tidy binary",
    )
    parser.add_argument(
        "--compiler",
        default=os.environ.get("CC", "clang"),
        help="C compiler used for the preprocessor dependency scan",
    )
    parser.add_argument(
        "--include-cleaner-audit",
        choices=("auto", "always", "never"),
        default="auto",
        help=(
            "run the annotation-stripped include-cleaner audit; auto runs it "
            "on Linux and macOS against the reviewed platform/toolchain "
            "diagnostic baseline"
        ),
    )
    args = parser.parse_args()

    for config in (ROOT_CONFIG, CHILD_CONFIG):
        verify_config(args.tidy, config)
        print(f"clang-tidy: configuration {relative(config)} is valid")  # noqa: T201 - CLI output

    run_selftest(args.tidy)
    print(f"clang-tidy: self-test: {ANALYZER_CHECK} is active and suppressed")  # noqa: T201 - CLI output
    run_dependency_selftest(args.compiler)
    print("clang-tidy: self-test: preprocessor scan ignores inactive branches")  # noqa: T201 - CLI output
    run_check_specific_selftest(args.tidy)
    print("clang-tidy: self-test: check-specific NOLINT leaves other checks active")  # noqa: T201 - CLI output
    run_family_selftest(args.tidy)
    run_glob_family_selftest(args.tidy, "llvm", LLVM_PROBES)
    run_glob_family_selftest(args.tidy, "hicpp", HICPP_PROBES)
    run_readability_selftest(args.tidy)
    run_cppcoreguidelines_selftest(args.tidy)
    run_include_cleaner_selftest(args.tidy)
    print("clang-tidy: self-test: include-cleaner annotations are strippable")  # noqa: T201 - CLI output
    run_include_cleaner_allowlist_selftest()
    print("clang-tidy: self-test: include-cleaner baselines are exact and reject drift")  # noqa: T201 - CLI output

    execution_root = Path(run_bazel(["info", "execution_root"]).strip())
    units = compile_actions(execution_root)
    if not units:
        print("clang-tidy: no first-party C/C++ compile actions found", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    coverage = coverage_audit(units, args.compiler, execution_root)

    audit_mode = args.include_cleaner_audit
    if audit_mode == "always" or (
        audit_mode == "auto" and sys.platform.startswith(("linux", "darwin"))
    ):
        baseline = include_cleaner_baseline(sys.platform, clang_tidy_version(args.tidy))
        include_cleaner_audit(
            args.tidy,
            units,
            execution_root,
            args.jobs,
            baseline,
        )
    else:
        print(  # noqa: T201 - CLI output
            "clang-tidy: include-cleaner audit: skipped on this unsupported "
            "host (Linux and macOS are the audited hosts)"
        )

    line_filter = first_party_line_filter()
    failures: list[tuple[TranslationUnit, str]] = []
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = [
            pool.submit(run_tidy, args.tidy, execution_root, unit, line_filter)
            for unit in units
        ]
        for future in as_completed(pending):
            unit, returncode, output = future.result()
            if returncode != 0:
                failures.append((unit, output))

    for unit, output in failures:
        print(f"clang-tidy: {unit.source}", file=sys.stderr)  # noqa: T201 - CLI output
        print(output, file=sys.stderr)  # noqa: T201 - CLI output
    if failures:
        print(  # noqa: T201 - CLI output
            f"clang-tidy: {len(failures)} of {len(units)} translation units "
            "reported findings",
            file=sys.stderr,
        )
        return 1

    print(f"clang-tidy: {coverage}")  # noqa: T201 - CLI output
    print(f"clang-tidy: {len(units)} translation units passed")  # noqa: T201 - CLI output
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
