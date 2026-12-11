// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Runtime.InteropServices;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Exercises the managed native boundary, loader, and status fallbacks.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class NativeBoundaryTests
{
    /// <summary>Verifies a missing export is reported with the current search history.</summary>
    [Test]
    public void ValidateExportsReportsMissingExport()
    {
        _ = Interop.NativeLibraryLoader.Handle;
        DllNotFoundException withHistory = Assert.Throws<DllNotFoundException>(
            () => Interop.NativeLibraryLoader.ValidateExports(["mpmc_missing_export"]))!;
        StringAssert.Contains("does not export", withHistory.Message);

        Interop.NativeLibraryLoader.ClearSearchedForTesting();
        DllNotFoundException withoutHistory = Assert.Throws<DllNotFoundException>(
            () => Interop.NativeLibraryLoader.ValidateExports(["mpmc_missing_export"]))!;
        StringAssert.Contains("(no search performed)", withoutHistory.Message);
    }

    /// <summary>Verifies the resolver only claims the mpmc library name.</summary>
    [Test]
    public void ResolverClaimsOnlyTheMpmcLibraryName()
    {
        Assert.AreNotEqual(
            (nint)0,
            Interop.NativeLibraryLoader.Resolve(Interop.NativeMethods.LibraryName, typeof(Interop.NativeLibraryLoader).Assembly, null));
        Assert.AreEqual(
            (nint)0,
            Interop.NativeLibraryLoader.Resolve("other", typeof(Interop.NativeLibraryLoader).Assembly, null));
    }

    /// <summary>Verifies the loader rejects a relative explicit path.</summary>
    [Test]
    public void RelativeLibraryPathIsRejected()
    {
        WithLibraryPath(
            "relative/libmpmc.dylib",
            () => StringAssert.Contains(
                "absolute",
                Assert.Throws<DllNotFoundException>(
                    () => _ = Interop.NativeLibraryLoader.Handle)!.Message));
    }

    /// <summary>Verifies the loader rejects a missing explicit path.</summary>
    [Test]
    public void MissingLibraryPathIsRejected()
    {
        string missing = Path.Combine(
            Path.GetTempPath(),
            $"mpmc-missing-{Guid.NewGuid():N}.dylib");
        WithLibraryPath(
            missing,
            () => StringAssert.Contains(
                "does not exist",
                Assert.Throws<DllNotFoundException>(
                    () => _ = Interop.NativeLibraryLoader.Handle)!.Message));
    }

    /// <summary>Verifies a loadable path with the wrong file format is wrapped.</summary>
    [Test]
    public void InvalidLibraryFileIsRejected()
    {
        string file = Path.GetTempFileName();
        try
        {
            File.WriteAllText(file, "not a shared library");
            WithLibraryPath(
                file,
                () => StringAssert.Contains(
                    "could not load",
                    Assert.Throws<DllNotFoundException>(
                        () => _ = Interop.NativeLibraryLoader.Handle)!.Message));
        }
        finally
        {
            File.Delete(file);
        }
    }

    /// <summary>Verifies the fallback search reports the requested RID when nothing matches.</summary>
    [Test]
    public void FallbackSearchReportsTheRequestedRid()
    {
        WithLibraryPath(
            null,
            () =>
            {
                DllNotFoundException error = Assert.Throws<DllNotFoundException>(
                    () => _ = Interop.NativeLibraryLoader.Handle)!;
                StringAssert.Contains("was not found for RID", error.Message);
                StringAssert.Contains("libmpmc.", error.Message);
            });
    }

    /// <summary>Verifies Linux host facts select the shared-object file name.</summary>
    [Test]
    public void LinuxHostFactsSelectTheSharedObjectName()
    {
        string? original = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        try
        {
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", null);
            Interop.NativeLibraryLoader.ResetForTesting();
            Interop.NativeLibraryLoader.TestHostFacts = (false, true, Architecture.X64, "linux-x64");
            DllNotFoundException error = Assert.Throws<DllNotFoundException>(
                () => _ = Interop.NativeLibraryLoader.Handle)!;
            StringAssert.Contains("libmpmc.so", error.Message);
        }
        finally
        {
            Interop.NativeLibraryLoader.TestHostFacts = null;
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", original);
            ReloadRealLibrary();
        }
    }

    /// <summary>Verifies candidate construction includes the assembly directory only when present.</summary>
    [Test]
    public void CandidateConstructionHandlesAnAbsentAssemblyDirectory()
    {
        List<string> withAssembly = Interop.NativeLibraryLoader.BuildCandidates(
            "/base",
            "/assembly",
            "osx-arm64",
            "libmpmc.dylib");
        Assert.AreEqual(4, withAssembly.Count);
        Assert.AreEqual(Path.Combine("/assembly", "runtimes", "osx-arm64", "native", "libmpmc.dylib"), withAssembly[2]);
        Assert.AreEqual(Path.Combine("/base", "libmpmc.dylib"), withAssembly[1]);

        Assert.AreEqual(
            2,
            Interop.NativeLibraryLoader.BuildCandidates("/base", null, "linux-x64", "libmpmc.so").Count);
        Assert.AreEqual(
            2,
            Interop.NativeLibraryLoader.BuildCandidates("/base", string.Empty, "linux-x64", "libmpmc.so").Count);
    }

    /// <summary>Verifies the first existing candidate is loaded and a missing set fails.</summary>
    [Test]
    public void LoadFirstSelectsAnExistingCandidate()
    {
        string library = LibraryPath();
        string missing = Path.Combine(
            Path.GetTempPath(),
            $"mpmc-missing-{Guid.NewGuid():N}.dylib");
        Assert.AreNotEqual(
            0,
            Interop.NativeLibraryLoader.LoadFirst(
                [missing, library],
                OperatingSystem.IsMacOS() ? "libmpmc.dylib" : "libmpmc.so",
                OperatingSystem.IsMacOS() ? "osx-arm64" : "linux-x64"));

        DllNotFoundException error = Assert.Throws<DllNotFoundException>(
            () => Interop.NativeLibraryLoader.LoadFirst(
                [missing],
                OperatingSystem.IsMacOS() ? "libmpmc.dylib" : "libmpmc.so",
                OperatingSystem.IsMacOS() ? "osx-arm64" : "linux-x64"))!;
        StringAssert.Contains("Searched:", error.Message);
    }

    /// <summary>Verifies the supported-host matrix accepts only the documented hosts.</summary>
    [Test]
    public void SupportedHostMatrixIsClosed()
    {
        Interop.NativeLibraryLoader.EnsureSupportedHost(true, false, Architecture.Arm64, "osx-arm64");
        Interop.NativeLibraryLoader.EnsureSupportedHost(false, true, Architecture.X64, "linux-x64");
        Interop.NativeLibraryLoader.EnsureSupportedHost(false, true, Architecture.Arm64, "linux-arm64");

        _ = Assert.Throws<PlatformNotSupportedException>(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(
                false,
                false,
                Architecture.X64,
                "win-x64"));
        _ = Assert.Throws<PlatformNotSupportedException>(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(
                false,
                true,
                Architecture.X64,
                "linux-musl-x64"));
        _ = Assert.Throws<PlatformNotSupportedException>(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(
                true,
                false,
                Architecture.X64,
                "osx-x64"));
        _ = Assert.Throws<PlatformNotSupportedException>(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(
                false,
                true,
                Architecture.X86,
                "linux-x86"));
    }

    /// <summary>Verifies every RID architecture arm and the unsupported default.</summary>
    [Test]
    public void RidMatrixIsClosed()
    {
        Assert.AreEqual("osx-arm64", Interop.NativeLibraryLoader.Rid(true, Architecture.Arm64));
        Assert.AreEqual("linux-x64", Interop.NativeLibraryLoader.Rid(false, Architecture.X64));
        Assert.AreEqual("linux-arm64", Interop.NativeLibraryLoader.Rid(false, Architecture.Arm64));

        Architecture[] unsupported =
        [
            Architecture.X86,
            Architecture.Arm,
            Architecture.Armv6,
            Architecture.Wasm,
            Architecture.S390x,
            Architecture.LoongArch64,
            Architecture.Ppc64le,
            Architecture.RiscV64,
            (Architecture)99,
        ];
        foreach (Architecture architecture in unsupported)
        {
            _ = Assert.Throws<PlatformNotSupportedException>(
                () => Interop.NativeLibraryLoader.Rid(false, architecture));
        }
    }

    /// <summary>Verifies an injected unsupported host fact blocks the loader.</summary>
    [Test]
    public void InjectedHostFactsRejectUnsupportedHosts()
    {
        string? original = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        try
        {
            Interop.NativeLibraryLoader.ResetForTesting();
            Interop.NativeLibraryLoader.TestHostFacts = (false, false, Architecture.X64, "win-x64");
            _ = Assert.Throws<PlatformNotSupportedException>(
                () => _ = Interop.NativeLibraryLoader.Handle);
        }
        finally
        {
            Interop.NativeLibraryLoader.TestHostFacts = null;
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", original);
            ReloadRealLibrary();
        }
    }

    /// <summary>Verifies a disposed queue handle rejects a new lease.</summary>
    [Test]
    public void DisposedQueueHandleRejectsAddRef()
    {
        Interop.QueueHandle handle = new(0);
        handle.Dispose();
        _ = Assert.Throws<ObjectDisposedException>(handle.AddRef);
    }

    /// <summary>Verifies a disposed channel handle rejects a new lease.</summary>
    [Test]
    public void DisposedChannelHandleRejectsAddRef()
    {
        Interop.ShmHandle handle = new(0);
        handle.Dispose();
        _ = Assert.Throws<ObjectDisposedException>(handle.AddRef);
    }

    /// <summary>Verifies a failed native queue allocation is surfaced.</summary>
    [Test]
    public void QueueCreationFailureIsSurfaced()
    {
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.Create = static _ => 0;
        InvalidOperationException error = Assert.Throws<InvalidOperationException>(
            () => new MpmcQueue(2))!;
        StringAssert.Contains("native queue creation failed", error.Message);
    }

    /// <summary>Verifies a null-status string falls back to the enum name.</summary>
    [Test]
    public void StatusTextFallsBackToTheEnumNameForNullText()
    {
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmStrError = static _ => 0;
        Assert.AreEqual("Busy", ShmNative.StatusText(ShmStatus.Busy));
    }

    /// <summary>Verifies loader failures fall back to the enum name.</summary>
    [TestCase(typeof(DllNotFoundException))]
    [TestCase(typeof(BadImageFormatException))]
    [TestCase(typeof(PlatformNotSupportedException))]
    public void StatusTextFallsBackWhenTheNativeCallFails(Type exceptionType)
    {
        using NativeHookScope hooks = new();
        Exception failure = (Exception)Activator.CreateInstance(exceptionType)!;
        Interop.NativeMethods.TestHooks.ShmStrError = _ => throw failure;
        Assert.AreEqual("Busy", ShmNative.StatusText(ShmStatus.Busy));
    }

    /// <summary>Verifies unrelated status-text failures are not swallowed.</summary>
    [Test]
    public void StatusTextPropagatesUnrelatedFailures()
    {
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmStrError = static _ => throw new InvalidOperationException("boom");
        InvalidOperationException error = Assert.Throws<InvalidOperationException>(
            () => ShmNative.StatusText(ShmStatus.Busy))!;
        Assert.AreEqual("boom", error.Message);
    }

    /// <summary>Verifies an unknown ABI scheme is rejected.</summary>
    [Test]
    public void UnknownKernelAbiSchemeIsRejected()
    {
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmKernelAbi = static () => 2u << 28;
        try
        {
            ShmNative.ResetForTesting();
            PlatformNotSupportedException error = Assert.Throws<PlatformNotSupportedException>(
                () => _ = ShmNative.KernelAbi)!;
            StringAssert.Contains("ABI scheme is 2", error.Message);
        }
        finally
        {
            hooks.Dispose();
            RestoreNativeValidation();
        }
    }

    /// <summary>Verifies a zero or multi-bit atomic ABI is rejected.</summary>
    [Test]
    public void InvalidAtomicAbiIsRejected()
    {
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmKernelAbi = static () => 1u << 28;
        try
        {
            ShmNative.ResetForTesting();
            Interop.NativeMethods.TestHooks.ShmAtomicAbi = static () => 0;
            StringAssert.Contains(
                "not a single backend bit",
                Assert.Throws<PlatformNotSupportedException>(
                    () => _ = ShmNative.AtomicAbi)!.Message);

            ShmNative.ResetForTesting();
            Interop.NativeMethods.TestHooks.ShmAtomicAbi = static () => 3;
            StringAssert.Contains(
                "not a single backend bit",
                Assert.Throws<PlatformNotSupportedException>(
                    () => _ = ShmNative.AtomicAbi)!.Message);
        }
        finally
        {
            hooks.Dispose();
            RestoreNativeValidation();
        }
    }

    /// <summary>Verifies the compatible double-checked lock returns through the inner check.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test workers capture the exception so the test can assert the exact failure mode.")]
    public void CompatibleValidationDoubleCheckedLockIsExercised()
    {
        using NativeHookScope hooks = new();
        using ManualResetEventSlim validating = new();
        using ManualResetEventSlim secondReady = new();
        using ManualResetEventSlim release = new();
        using ManualResetEventSlim secondGate = new();
        int beforeCalls = 0;
        Interop.NativeMethods.TestHooks.ShmKernelAbi = () =>
        {
            validating.Set();
            _ = release.Wait(TimeSpan.FromSeconds(20));
            return 1u << 28;
        };
        Interop.NativeMethods.TestHooks.ShmAtomicAbi = static () => 1;

        try
        {
            ShmNative.ResetForTesting();
            ShmNative.TestBeforeValidationLock = () =>
            {
                if (Interlocked.Increment(ref beforeCalls) == 1)
                {
                    return;
                }
                secondReady.Set();
                _ = secondGate.Wait(TimeSpan.FromSeconds(20));
            };
            Exception? failure = null;
            Thread first = new(() =>
            {
                try
                {
                    _ = ShmNative.KernelAbi;
                }
                catch (Exception error)
                {
                    failure = error;
                }
            });
            Thread second = new(() =>
            {
                try
                {
                    _ = ShmNative.KernelAbi;
                }
                catch (Exception error)
                {
                    failure = error;
                }
            });
            first.Start();
            Assert.True(validating.Wait(TimeSpan.FromSeconds(20)));
            second.Start();
            Assert.True(secondReady.Wait(TimeSpan.FromSeconds(20)));
            release.Set();
            Assert.True(first.Join(TimeSpan.FromSeconds(20)));
            secondGate.Set();
            Assert.True(second.Join(TimeSpan.FromSeconds(20)));
            Assert.IsNull(failure);
            Assert.AreEqual(1u << 28, ShmNative.KernelAbi);
        }
        finally
        {
            release.Set();
            secondGate.Set();
            RestoreNativeValidation();
        }
    }

    /// <summary>Verifies the disposition double-checked lock returns through the inner check.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test workers capture the exception so the test can assert the exact failure mode.")]
    public void DispositionValidationDoubleCheckedLockIsExercised()
    {
        using NativeHookScope hooks = new();
        using ManualResetEventSlim validating = new();
        using ManualResetEventSlim secondReady = new();
        using ManualResetEventSlim release = new();
        using ManualResetEventSlim secondGate = new();
        int beforeCalls = 0;
        try
        {
            ShmNative.ResetForTesting();
            ShmNative.TestDispositionLockEntered = () =>
            {
                validating.Set();
                _ = release.Wait(TimeSpan.FromSeconds(20));
            };
            ShmNative.TestBeforeDispositionLock = () =>
            {
                if (Interlocked.Increment(ref beforeCalls) == 1)
                {
                    return;
                }
                secondReady.Set();
                _ = secondGate.Wait(TimeSpan.FromSeconds(20));
            };
            Exception? failure = null;
            Thread first = new(() =>
            {
                try
                {
                    ShmNative.EnsureDispositionCompatible();
                }
                catch (Exception error)
                {
                    failure = error;
                }
            });
            Thread second = new(() =>
            {
                try
                {
                    ShmNative.EnsureDispositionCompatible();
                }
                catch (Exception error)
                {
                    failure = error;
                }
            });
            first.Start();
            Assert.True(validating.Wait(TimeSpan.FromSeconds(20)));
            second.Start();
            Assert.True(secondReady.Wait(TimeSpan.FromSeconds(20)));
            release.Set();
            Assert.True(first.Join(TimeSpan.FromSeconds(20)));
            secondGate.Set();
            Assert.True(second.Join(TimeSpan.FromSeconds(20)));
            Assert.IsNull(failure);
        }
        finally
        {
            release.Set();
            secondGate.Set();
            RestoreNativeValidation();
        }
    }

    private static void RestoreNativeValidation()
    {
        ShmNative.ResetForTesting();
        _ = ShmNative.KernelAbi;
    }

    private static void WithLibraryPath(string? path, Action action)
    {
        string? original = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        try
        {
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", path);
            Interop.NativeLibraryLoader.ResetForTesting();
            action();
        }
        finally
        {
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", original);
            ReloadRealLibrary();
        }
    }

    private static void ReloadRealLibrary()
    {
        Interop.NativeLibraryLoader.ResetForTesting();
        _ = Interop.NativeLibraryLoader.Handle;
    }

    private static string LibraryPath()
    {
        return Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH")
            ?? throw new InvalidOperationException("MPMC_LIBRARY_PATH is not set");
    }
}
