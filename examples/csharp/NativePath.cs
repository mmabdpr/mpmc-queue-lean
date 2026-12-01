// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System;
using System.IO;
using System.Runtime.CompilerServices;

// Bazel passes MPMC_LIBRARY_PATH as a runfiles-relative path. The production
// loader requires an absolute path, so resolve it before the first P/Invoke.
internal static class NativePath
{
    [ModuleInitializer]
    internal static void Initialize()
    {
        string? path = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        if (!string.IsNullOrEmpty(path) && !Path.IsPathFullyQualified(path))
        {
            Environment.SetEnvironmentVariable(
                "MPMC_LIBRARY_PATH", Path.GetFullPath(path));
        }
    }
}
