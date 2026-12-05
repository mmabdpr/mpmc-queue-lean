# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0

"""Macros that declare the C# example tests."""

load("@rules_dotnet//dotnet:defs.bzl", "csharp_test")

def csharp_example(name, tags = []):
    csharp_test(
        name = name,
        srcs = ["NativePath.cs", "%s.cs" % name],
        data = ["//bindings/c:mpmc_shared"],
        envs = {
            "MPMC_LIBRARY_PATH": "$(rootpath //bindings/c:mpmc_shared)",
        },
        langversion = "15.0",
        nullable = "enable",
        size = "small",
        tags = tags,
        target_frameworks = ["net11.0"],
        deps = ["//bindings/csharp:Mpmc.Lean"],
    )
