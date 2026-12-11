// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Runtime.CompilerServices;
using NUnit.Framework;

[assembly: NonParallelizable]

namespace Mpmc.Lean.Tests;

internal static class TestEnvironment
{
    internal static string RepositoryRoot { get; private set; } = string.Empty;

    [ModuleInitializer]
    internal static void Initialize()
    {
        RepositoryRoot = FindRepositoryRoot();
        string? configuredLibrary = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        if (!string.IsNullOrEmpty(configuredLibrary))
        {
            if (!Path.IsPathFullyQualified(configuredLibrary))
            {
                configuredLibrary = Path.GetFullPath(configuredLibrary);
                Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", configuredLibrary);
            }
        }
        else
        {
            string libraryName = OperatingSystem.IsMacOS()
                ? "libmpmc_testing.dylib"
                : "libmpmc_testing.so";
            string[] candidates = RepositoryRoot.Length == 0
                ? []
                :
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


    }

    internal static string HarnessDll()
    {
        string? configured = Environment.GetEnvironmentVariable("MPMC_HARNESS_DLL");
        if (!string.IsNullOrEmpty(configured))
        {
            return !File.Exists(configured)
                ? throw new InvalidOperationException(
                    $"MPMC_HARNESS_DLL does not exist: {configured}")
                : configured;
        }

        string[] configurations = ["Release", "Debug"];
        foreach (string configuration in configurations)
        {
            string path = Path.Combine(
                RepositoryRoot,
                "bindings",
                "csharp",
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

    internal static string NewChannelName(string prefix = "cs")
    {
        return $"{prefix}-{Environment.ProcessId}-{Guid.NewGuid():N}";
    }

    /// <summary>Runs an operation and returns the exception it throws, if any.</summary>
    /// <param name="operation">The operation whose failure is being recorded.</param>
    /// <returns>The thrown exception, or <see langword="null"/> when none was thrown.</returns>
    [SuppressMessage(
        "Design",
        "CA1031:Do not catch general exception types",
        Justification = "A test records the full failure for assertion instead of branching on its type.")]
    internal static Exception? CaptureException(Action operation)
    {
        try
        {
            operation();
            return null;
        }
        catch (Exception exception)
        {
            return exception;
        }
    }

    internal static ChannelScope NewChannelScope(out string name, string prefix = "cs")
    {
        name = NewChannelName(prefix);
        return new ChannelScope(name);
    }

    internal static string FindRepositoryRoot()
    {
        DirectoryInfo? directory = new(AppContext.BaseDirectory);
        while (directory is not null)
        {
            if (File.Exists(Path.Combine(directory.FullName, "docs", "design", "csharp-design.md")))
            {
                return directory.FullName;
            }
            directory = directory.Parent;
        }
        return string.Empty;
    }

    internal sealed class ChannelScope(string name) : IDisposable
    {
        public void Dispose()
        {
            _ = ShmChannel.Remove(name);
        }
    }
}
