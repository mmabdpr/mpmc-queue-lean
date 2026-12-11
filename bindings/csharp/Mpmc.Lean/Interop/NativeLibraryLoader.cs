// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Mpmc.Lean.Interop;

internal static class NativeLibraryLoader
{
    private static readonly Lock Sync = new();
    private static string[]? _searched;

    // Volatile.Read/Write require a field reference, so this cannot be an
    // auto property.  IDE0032 only sees the property accessors in production.
    [System.Diagnostics.CodeAnalysis.SuppressMessage(
        "Style",
        "IDE0032:Use auto property",
        Justification = "Volatile.Read and Volatile.Write require a field reference.")]
    private static nint _handle;

    [ModuleInitializer]
    [System.Diagnostics.CodeAnalysis.SuppressMessage("Design", "CA2255:ModuleInitializer is not intended for libraries", Justification = "The resolver must be installed before any P/Invoke is generated.")]
    internal static void Initialize()
    {
        NativeLibrary.SetDllImportResolver(typeof(NativeLibraryLoader).Assembly, Resolve);
    }

    internal static nint Handle
    {
        get
        {
            nint handle = Volatile.Read(ref _handle);
            if (handle != 0)
            {
                return handle;
            }

            lock (Sync)
            {
                handle = Volatile.Read(ref _handle);
                if (handle == 0)
                {
                    handle = Load();
                    Volatile.Write(ref _handle, handle);
                }
                return handle;
            }
        }
    }

    internal static void ValidateExports(ReadOnlySpan<string> exports)
    {
        nint handle = Handle;
        foreach (string name in exports)
        {
            if (!NativeLibrary.TryGetExport(handle, name, out _))
            {
                throw new DllNotFoundException(
                    $"native library '{SearchedString()}' does not export '{name}'");
            }
        }
    }

    internal static nint Resolve(
        string libraryName,
        Assembly assembly,
        DllImportSearchPath? searchPath)
    {
        return libraryName == NativeMethods.LibraryName ? Handle : 0;
    }

    [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage(
        "SingleFile",
        "IL3000",
        Justification = "The location is a best-effort fallback; an empty value is treated as absent and the explicit search paths are used.")]
    private static nint Load()
    {
        (bool isMacOS, bool isLinux, Architecture architecture, string runtimeIdentifier) =
            HostFacts();
        EnsureSupportedHost(isMacOS, isLinux, architecture, runtimeIdentifier);
        string? explicitPath = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        if (!string.IsNullOrEmpty(explicitPath))
        {
            if (!Path.IsPathFullyQualified(explicitPath))
            {
                throw new DllNotFoundException(
                    "MPMC_LIBRARY_PATH must be an absolute path");
            }
            if (!File.Exists(explicitPath))
            {
                throw new DllNotFoundException(
                    $"MPMC_LIBRARY_PATH does not exist: {explicitPath}");
            }
            _searched = [explicitPath];
            return LoadPath(explicitPath);
        }

        string rid = Rid(isMacOS, architecture);
        string fileName = isMacOS ? "libmpmc.dylib" : "libmpmc.so";
        string baseDir = AppContext.BaseDirectory;
        string? assemblyDir = Path.GetDirectoryName(typeof(NativeLibraryLoader).Assembly.Location);
        List<string> candidates = BuildCandidates(baseDir, assemblyDir, rid, fileName);
        return LoadFirst(candidates, fileName, rid);
    }

    internal static List<string> BuildCandidates(
        string baseDir,
        string? assemblyDir,
        string rid,
        string fileName)
    {
        List<string> candidates =
        [
            Path.Combine(baseDir, "runtimes", rid, "native", fileName),
            Path.Combine(baseDir, fileName),
        ];
        if (!string.IsNullOrEmpty(assemblyDir))
        {
            candidates.Add(Path.Combine(assemblyDir, "runtimes", rid, "native", fileName));
            candidates.Add(Path.Combine(assemblyDir, fileName));
        }
        return candidates;
    }

    internal static nint LoadFirst(List<string> candidates, string fileName, string rid)
    {
        _searched = [.. candidates];
        foreach (string candidate in candidates)
        {
            if (File.Exists(candidate))
            {
                return LoadPath(candidate);
            }
        }

        throw new DllNotFoundException(
            $"native library '{fileName}' was not found for RID '{rid}'. " +
            $"Searched: {SearchedString()}");
    }

    private static nint LoadPath(string path)
    {
        try
        {
            return NativeLibrary.Load(path);
        }
        catch (Exception error) when (error is DllNotFoundException or BadImageFormatException)
        {
            throw new DllNotFoundException(
                $"could not load native library '{path}': {error.Message}", error);
        }
    }

    private static string SearchedString()
    {
        return _searched is null ? "(no search performed)" : string.Join(", ", _searched);
    }

    internal static void EnsureSupportedHost(
        bool isMacOS,
        bool isLinux,
        Architecture architecture,
        string runtimeIdentifier)
    {
        if (!isMacOS && !isLinux)
        {
            throw new PlatformNotSupportedException("Mpmc.Lean supports macOS and Linux only");
        }
        if (runtimeIdentifier.Contains("musl", StringComparison.OrdinalIgnoreCase))
        {
            throw new PlatformNotSupportedException("Mpmc.Lean does not support musl libc");
        }
        if (isMacOS && architecture != Architecture.Arm64)
        {
            throw new PlatformNotSupportedException("Mpmc.Lean supports macOS arm64 only");
        }
        if (isLinux && architecture is not (Architecture.X64 or Architecture.Arm64))
        {
            throw new PlatformNotSupportedException(
                $"Mpmc.Lean does not support Linux {architecture}");
        }
    }

    internal static string Rid(bool isMacOS, Architecture architecture)
    {
        string os = isMacOS ? "osx" : "linux";
        string arch = architecture switch
        {
            Architecture.Arm64 => "arm64",
            Architecture.X64 => "x64",
            Architecture.X86
                or Architecture.Arm
                or Architecture.Armv6
                or Architecture.Wasm
                or Architecture.S390x
                or Architecture.LoongArch64
                or Architecture.Ppc64le
                or Architecture.RiscV64 => throw new PlatformNotSupportedException(
                    $"Mpmc.Lean does not support {architecture}"),
            _ => throw new PlatformNotSupportedException(
                $"Mpmc.Lean does not support {architecture}"),
        };
        return $"{os}-{arch}";
    }

    private static (bool IsMacOS, bool IsLinux, Architecture Architecture, string RuntimeIdentifier) HostFacts()
    {
#if MPMC_CSHARP_TESTING
        if (TestHostFacts is { } facts)
        {
            return facts;
        }
#endif
        return (
            OperatingSystem.IsMacOS(),
            OperatingSystem.IsLinux(),
            RuntimeInformation.ProcessArchitecture,
            RuntimeInformation.RuntimeIdentifier);
    }

#if MPMC_CSHARP_TESTING
    internal static (bool IsMacOS, bool IsLinux, Architecture Architecture, string RuntimeIdentifier)? TestHostFacts;

    internal static void ResetForTesting()
    {
        Volatile.Write(ref _handle, 0);
        _searched = null;
        TestHostFacts = null;
    }

    internal static void ClearSearchedForTesting()
    {
        _searched = null;
    }
#endif
}
