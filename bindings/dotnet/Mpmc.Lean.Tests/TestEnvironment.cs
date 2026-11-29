// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Runtime.CompilerServices;
using Xunit;

[assembly: CollectionBehavior(DisableTestParallelization = true)]

namespace Mpmc.Lean.Tests;

internal static class TestEnvironment
{
    internal static string RepositoryRoot { get; private set; } = string.Empty;

    [ModuleInitializer]
    internal static void Initialize()
    {
        RepositoryRoot = FindRepositoryRoot();

        if (string.IsNullOrEmpty(Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH")))
        {
            string libraryName = OperatingSystem.IsMacOS()
                ? "libmpmc_testing.dylib"
                : "libmpmc_testing.so";
            string[] candidates =
            [
                Path.Combine(RepositoryRoot, "build-csharp", "native", libraryName),
                Path.Combine(RepositoryRoot, ".bench", "csharp-test-native", libraryName),
            ];
            string? library = candidates.FirstOrDefault(File.Exists);
            if (library is not null)
            {
                Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", library);
            }
        }

        if (string.IsNullOrEmpty(Environment.GetEnvironmentVariable("MPMC_SHM_TEST_ANCHOR_DIR")))
        {
            if (OperatingSystem.IsWindows())
            {
                throw new PlatformNotSupportedException("Mpmc.Lean tests require macOS or Linux");
            }
            string anchor = Path.Combine(RepositoryRoot, ".csharp-anchor");
            if (!Directory.Exists(anchor))
            {
                Directory.CreateDirectory(
                    anchor,
                    UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
            }
            else
            {
                File.SetUnixFileMode(
                    anchor,
                    UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
            }
            Environment.SetEnvironmentVariable("MPMC_SHM_TEST_ANCHOR_DIR", anchor);
        }
    }

    internal static string HarnessDll()
    {
        string? configured = Environment.GetEnvironmentVariable("MPMC_HARNESS_DLL");
        if (!string.IsNullOrEmpty(configured))
        {
            if (!File.Exists(configured))
            {
                throw new InvalidOperationException(
                    $"MPMC_HARNESS_DLL does not exist: {configured}");
            }
            return configured;
        }

        string[] configurations = ["Release", "Debug"];
        foreach (string configuration in configurations)
        {
            string path = Path.Combine(
                RepositoryRoot,
                "bindings",
                "dotnet",
                "Mpmc.Lean.ProcessHarness",
                "bin",
                configuration,
                "net11.0",
                "Mpmc.Lean.ProcessHarness.dll");
            if (File.Exists(path))
            {
                return path;
            }
        }
        throw new InvalidOperationException(
            "Mpmc.Lean.ProcessHarness.dll was not built; build the solution first");
    }

    internal static string NewChannelName(string prefix = "cs") =>
        $"{prefix}-{Environment.ProcessId}-{Guid.NewGuid():N}";

    internal static string FindRepositoryRoot()
    {
        DirectoryInfo? directory = new(AppContext.BaseDirectory);
        while (directory is not null)
        {
            if (File.Exists(Path.Combine(directory.FullName, "docs", "csharp-design.md")))
            {
                return directory.FullName;
            }
            directory = directory.Parent;
        }
        throw new InvalidOperationException("could not locate the mpmc-lean repository root");
    }
}
