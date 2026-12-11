# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0

"""Compiler flags shared by every production and test C/C++ target."""

# x86-64 needs cmpxchg16b for the 16-byte cell.  GCC's 16-byte builtins may
# live in libatomic, so Linux links it unconditionally; Clang's inline path
# does not need it, and the extra library is harmless.  macOS has no libatomic.
# Linux needs -pthread for pthread_atfork and the test threads.

# Strict diagnostics are enabled only for repository-owned CI builds.  A
# downstream Bazel consumer must not inherit -Werror from this library.
STRICT_COPTS = [
    "-Werror",
    "-Wshadow",
    "-Wundef",
    "-Wcast-qual",
    "-Wformat=2",
    "-Wimplicit-fallthrough",
    "-Wdouble-promotion",
]

COPTS = ["-Wall", "-Wextra", "-Wpedantic"] + select({
    "//bindings/c:strict_warnings": STRICT_COPTS,
    "//conditions:default": [],
}) + select({
    "@platforms//cpu:x86_64": ["-mcx16"],
    "//conditions:default": [],
}) + select({
    "@platforms//os:linux": ["-pthread"],
    "//conditions:default": [],
})

# Rust 1.74 places native libraries before the Rust rlibs that reference
# them, so the trailing -lmpmc reloads the C archive after the standard
# libraries.  glibc 2.34+ merged libpthread into libc; re-link libc after the
# archive so pthread_atfork and other libc symbols resolve for Rust binaries.
# C/C++ links already end with libc, so this is a no-op there.
LINKOPTS = select({
    "@platforms//os:linux": [
        "-pthread",
        "-Wl,--as-needed",
        "-latomic",
        "-Wl,--no-as-needed",
        "-lc",
    ],
    "//conditions:default": [],
})

# The LSE fail-closed test builds the real translation units with an
# LSE-capable target and the test seam that forces the runtime query false.
# It is a C-only target, so it shares the C/C++ warning set above.
LSE_COPTS = ["-Wall", "-Wextra", "-Wpedantic"] + select({
    "//bindings/c:strict_warnings": STRICT_COPTS,
    "//conditions:default": [],
}) + select({
    "@platforms//os:linux": ["-march=armv8.1-a+lse"],
    "//conditions:default": [],
})
