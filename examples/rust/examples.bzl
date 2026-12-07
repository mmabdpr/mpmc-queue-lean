# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0

"""Macros that declare the Rust example binaries and their shell tests."""

load("@rules_rust//rust:defs.bzl", "rust_binary")
load("@rules_shell//shell:sh_test.bzl", "sh_test")

def rust_example(name, size, tags = []):
    rust_binary(
        name = name,
        srcs = ["%s.rs" % name],
        edition = "2021",
        deps = ["//bindings/rust:mpmc_lean"],
        link_deps = ["//bindings/c:mpmc"],
    )
    sh_test(
        name = "%s_test" % name,
        srcs = ["run.sh"],
        data = [":%s" % name],
        args = ["$(rootpath :%s)" % name],
        size = size,
        tags = tags,
    )
