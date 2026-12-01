# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Compiler flags shared by every production and test C/C++ target.
#
# x86-64 needs cmpxchg16b for the 16-byte cell.  GCC's 16-byte builtins may
# live in libatomic, so Linux links it unconditionally; Clang's inline path
# does not need it, and the extra library is harmless.  macOS has no libatomic.
# Linux needs -pthread for pthread_atfork and the test threads.

COPTS = ["-Wall", "-Wextra", "-Wpedantic"] + select({
    "@platforms//cpu:x86_64": ["-mcx16"],
    "//conditions:default": [],
}) + select({
    "@platforms//os:linux": ["-pthread"],
    "//conditions:default": [],
})

LINKOPTS = select({
    "@platforms//os:linux": [
        "-pthread",
        "-Wl,--as-needed",
        "-latomic",
        "-Wl,--no-as-needed",
    ],
    "//conditions:default": [],
})

# The LSE fail-closed test builds the real translation units with an
# LSE-capable target and the test seam that forces the runtime query false.
LSE_COPTS = ["-Wall", "-Wextra", "-Wpedantic"] + select({
    "@platforms//os:linux": ["-march=armv8.1-a+lse"],
    "//conditions:default": [],
})
