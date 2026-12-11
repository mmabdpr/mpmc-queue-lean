// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Runtime.InteropServices;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Exercises the managed native boundary, loader, and status fallbacks.</summary>
/// <remarks>
/// The double-checked-lock tests are concurrency tests: they arrange two
/// workers and their handshake gates, run the handshake and joins in the Act
/// phase, and assert the handshake results and final state afterwards.
/// </remarks>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class NativeBoundaryTests
{
    /// <summary>Verifies a missing export is reported with the current search history.</summary>
    [Test]
    public void ValidateExportsReportsMissingExport()
    {
        // Arrange
        _ = Interop.NativeLibraryLoader.Handle;

        // Act
        Exception? firstFailure = TestEnvironment.CaptureException(
            () => Interop.NativeLibraryLoader.ValidateExports(["mpmc_missing_export"]));
        Interop.NativeLibraryLoader.ClearSearchedForTesting();
        Exception? secondFailure = TestEnvironment.CaptureException(
            () => Interop.NativeLibraryLoader.ValidateExports(["mpmc_missing_export"]));

        // Assert
        Assert.That(firstFailure, Is.TypeOf<DllNotFoundException>());
        StringAssert.Contains("does not export", ((DllNotFoundException)firstFailure!).Message);
        Assert.That(secondFailure, Is.TypeOf<DllNotFoundException>());
        StringAssert.Contains("(no search performed)", ((DllNotFoundException)secondFailure!).Message);
    }

    /// <summary>Verifies the resolver only claims the mpmc library name.</summary>
    [Test]
    public void ResolverClaimsOnlyTheMpmcLibraryName()
    {
        // Act
        nint claimed = Interop.NativeLibraryLoader.Resolve(
            Interop.NativeMethods.LibraryName,
            typeof(Interop.NativeLibraryLoader).Assembly,
            null);
        nint unclaimed = Interop.NativeLibraryLoader.Resolve(
            "other",
            typeof(Interop.NativeLibraryLoader).Assembly,
            null);

        // Assert
        Assert.AreNotEqual((nint)0, claimed);
        Assert.AreEqual((nint)0, unclaimed);
    }

    /// <summary>Verifies the loader rejects a relative explicit path.</summary>
    [Test]
    public void RelativeLibraryPathIsRejected()
    {
        // Act
        Exception? failure = CaptureHandleFailure("relative/libmpmc.dylib");

        // Assert
        Assert.That(failure, Is.TypeOf<DllNotFoundException>());
        StringAssert.Contains("absolute", ((DllNotFoundException)failure!).Message);
    }

    /// <summary>Verifies the loader rejects a missing explicit path.</summary>
    [Test]
    public void MissingLibraryPathIsRejected()
    {
        // Arrange
        string missing = Path.Combine(
            Path.GetTempPath(),
            $"mpmc-missing-{Guid.NewGuid():N}.dylib");

        // Act
        Exception? failure = CaptureHandleFailure(missing);

        // Assert
        Assert.That(failure, Is.TypeOf<DllNotFoundException>());
        StringAssert.Contains("does not exist", ((DllNotFoundException)failure!).Message);
    }

    /// <summary>Verifies a loadable path with the wrong file format is wrapped.</summary>
    [Test]
    public void InvalidLibraryFileIsRejected()
    {
        // Arrange
        string file = Path.GetTempFileName();
        try
        {
            File.WriteAllText(file, "not a shared library");

            // Act
            Exception? failure = CaptureHandleFailure(file);

            // Assert
            Assert.That(failure, Is.TypeOf<DllNotFoundException>());
            StringAssert.Contains("could not load", ((DllNotFoundException)failure!).Message);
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
        // Act
        Exception? failure = CaptureHandleFailure(null);

        // Assert
        string message = ((DllNotFoundException)failure!).Message;
        Assert.That(failure, Is.TypeOf<DllNotFoundException>());
        StringAssert.Contains("was not found for RID", message);
        StringAssert.Contains("libmpmc.", message);
    }

    /// <summary>Verifies Linux host facts select the shared-object file name.</summary>
    [Test]
    public void LinuxHostFactsSelectTheSharedObjectName()
    {
        // Arrange
        string? original = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        try
        {
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", null);
            Interop.NativeLibraryLoader.ResetForTesting();
            Interop.NativeLibraryLoader.TestHostFacts = (false, true, Architecture.X64, "linux-x64");

            // Act
            Exception? failure = TestEnvironment.CaptureException(
                () => _ = Interop.NativeLibraryLoader.Handle);

            // Assert
            Assert.That(failure, Is.TypeOf<DllNotFoundException>());
            StringAssert.Contains("libmpmc.so", ((DllNotFoundException)failure!).Message);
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
        // Act
        List<string> withAssembly = Interop.NativeLibraryLoader.BuildCandidates(
            "/base",
            "/assembly",
            "osx-arm64",
            "libmpmc.dylib");
        int withoutAssembly = Interop.NativeLibraryLoader.BuildCandidates(
            "/base",
            null,
            "linux-x64",
            "libmpmc.so").Count;
        int withEmptyAssembly = Interop.NativeLibraryLoader.BuildCandidates(
            "/base",
            string.Empty,
            "linux-x64",
            "libmpmc.so").Count;

        // Assert
        Assert.AreEqual(4, withAssembly.Count);
        Assert.AreEqual(Path.Combine("/assembly", "runtimes", "osx-arm64", "native", "libmpmc.dylib"), withAssembly[2]);
        Assert.AreEqual(Path.Combine("/base", "libmpmc.dylib"), withAssembly[1]);
        Assert.AreEqual(2, withoutAssembly);
        Assert.AreEqual(2, withEmptyAssembly);
    }

    /// <summary>Verifies the first existing candidate is loaded and a missing set fails.</summary>
    [Test]
    public void LoadFirstSelectsAnExistingCandidate()
    {
        // Arrange
        string library = LibraryPath();
        string missing = Path.Combine(
            Path.GetTempPath(),
            $"mpmc-missing-{Guid.NewGuid():N}.dylib");
        string libraryName = OperatingSystem.IsMacOS() ? "libmpmc.dylib" : "libmpmc.so";
        string rid = OperatingSystem.IsMacOS() ? "osx-arm64" : "linux-x64";

        // Act
        nint loaded = Interop.NativeLibraryLoader.LoadFirst([missing, library], libraryName, rid);
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = Interop.NativeLibraryLoader.LoadFirst([missing], libraryName, rid));

        // Assert
        Assert.AreNotEqual(0, loaded);
        Assert.That(failure, Is.TypeOf<DllNotFoundException>());
        StringAssert.Contains("Searched:", ((DllNotFoundException)failure!).Message);
    }

    /// <summary>Verifies the supported-host matrix accepts only the documented hosts.</summary>
    [Test]
    public void SupportedHostMatrixIsClosed()
    {
        // Act
        Exception? windows = TestEnvironment.CaptureException(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(false, false, Architecture.X64, "win-x64"));
        Exception? musl = TestEnvironment.CaptureException(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(false, true, Architecture.X64, "linux-musl-x64"));
        Exception? intelMac = TestEnvironment.CaptureException(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(true, false, Architecture.X64, "osx-x64"));
        Exception? x86 = TestEnvironment.CaptureException(
            () => Interop.NativeLibraryLoader.EnsureSupportedHost(false, true, Architecture.X86, "linux-x86"));

        // Assert
        Assert.That(windows, Is.TypeOf<PlatformNotSupportedException>());
        Assert.That(musl, Is.TypeOf<PlatformNotSupportedException>());
        Assert.That(intelMac, Is.TypeOf<PlatformNotSupportedException>());
        Assert.That(x86, Is.TypeOf<PlatformNotSupportedException>());
    }

    /// <summary>Verifies every RID architecture arm and the unsupported default.</summary>
    [Test]
    public void RidMatrixIsClosed()
    {
        // Arrange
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

        // Act
        string macArm = Interop.NativeLibraryLoader.Rid(true, Architecture.Arm64);
        string linuxX64 = Interop.NativeLibraryLoader.Rid(false, Architecture.X64);
        string linuxArm = Interop.NativeLibraryLoader.Rid(false, Architecture.Arm64);
        List<Exception?> failures = [];
        foreach (Architecture architecture in unsupported)
        {
            failures.Add(TestEnvironment.CaptureException(
                () => Interop.NativeLibraryLoader.Rid(false, architecture)));
        }

        // Assert
        Assert.AreEqual("osx-arm64", macArm);
        Assert.AreEqual("linux-x64", linuxX64);
        Assert.AreEqual("linux-arm64", linuxArm);
        foreach (Exception? failure in failures)
        {
            Assert.That(failure, Is.TypeOf<PlatformNotSupportedException>());
        }
    }

    /// <summary>Verifies an injected unsupported host fact blocks the loader.</summary>
    [Test]
    public void InjectedHostFactsRejectUnsupportedHosts()
    {
        // Arrange
        string? original = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        try
        {
            Interop.NativeLibraryLoader.ResetForTesting();
            Interop.NativeLibraryLoader.TestHostFacts = (false, false, Architecture.X64, "win-x64");

            // Act
            Exception? failure = TestEnvironment.CaptureException(
                () => _ = Interop.NativeLibraryLoader.Handle);

            // Assert
            Assert.That(failure, Is.TypeOf<PlatformNotSupportedException>());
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
        // Arrange
        Interop.QueueHandle handle = new(0);
        handle.Dispose();

        // Act
        Exception? failure = TestEnvironment.CaptureException(handle.AddRef);

        // Assert
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies a disposed channel handle rejects a new lease.</summary>
    [Test]
    public void DisposedChannelHandleRejectsAddRef()
    {
        // Arrange
        Interop.ShmHandle handle = new(0);
        handle.Dispose();

        // Act
        Exception? failure = TestEnvironment.CaptureException(handle.AddRef);

        // Assert
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies a failed native queue allocation is surfaced.</summary>
    [Test]
    public void QueueCreationFailureIsSurfaced()
    {
        // Arrange
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.Create = static _ => 0;

        // Act
        Exception? failure = TestEnvironment.CaptureException(() => _ = new MpmcQueue(2));

        // Assert
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        StringAssert.Contains("native queue creation failed", failure!.Message);
    }

    /// <summary>Verifies a null-status string falls back to the enum name.</summary>
    [Test]
    public void StatusTextFallsBackToTheEnumNameForNullText()
    {
        // Arrange
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmStrError = static _ => 0;

        // Act
        string text = ShmNative.StatusText(ShmStatus.Busy);

        // Assert
        Assert.AreEqual("Busy", text);
    }

    /// <summary>Verifies loader failures fall back to the enum name.</summary>
    [TestCase(typeof(DllNotFoundException))]
    [TestCase(typeof(BadImageFormatException))]
    [TestCase(typeof(PlatformNotSupportedException))]
    public void StatusTextFallsBackWhenTheNativeCallFails(Type exceptionType)
    {
        // Arrange
        using NativeHookScope hooks = new();
        Exception failure = (Exception)Activator.CreateInstance(exceptionType)!;
        Interop.NativeMethods.TestHooks.ShmStrError = _ => throw failure;

        // Act
        string text = ShmNative.StatusText(ShmStatus.Busy);

        // Assert
        Assert.AreEqual("Busy", text);
    }

    /// <summary>Verifies unrelated status-text failures are not swallowed.</summary>
    [Test]
    public void StatusTextPropagatesUnrelatedFailures()
    {
        // Arrange
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmStrError = static _ => throw new InvalidOperationException("boom");

        // Act
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = ShmNative.StatusText(ShmStatus.Busy));

        // Assert
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        Assert.AreEqual("boom", failure!.Message);
    }

    /// <summary>Verifies an unknown ABI scheme is rejected.</summary>
    [Test]
    public void UnknownKernelAbiSchemeIsRejected()
    {
        // Arrange
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmKernelAbi = static () => 2u << 28;
        try
        {
            ShmNative.ResetForTesting();

            // Act
            Exception? failure = TestEnvironment.CaptureException(() => _ = ShmNative.KernelAbi);

            // Assert
            Assert.That(failure, Is.TypeOf<PlatformNotSupportedException>());
            StringAssert.Contains("ABI scheme is 2", failure!.Message);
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
        // Arrange
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmKernelAbi = static () => 1u << 28;
        try
        {
            // Act
            ShmNative.ResetForTesting();
            Interop.NativeMethods.TestHooks.ShmAtomicAbi = static () => 0;
            Exception? zero = TestEnvironment.CaptureException(() => _ = ShmNative.AtomicAbi);
            ShmNative.ResetForTesting();
            Interop.NativeMethods.TestHooks.ShmAtomicAbi = static () => 3;
            Exception? multiple = TestEnvironment.CaptureException(() => _ = ShmNative.AtomicAbi);

            // Assert
            Assert.That(zero, Is.TypeOf<PlatformNotSupportedException>());
            StringAssert.Contains("not a single backend bit", zero!.Message);
            Assert.That(multiple, Is.TypeOf<PlatformNotSupportedException>());
            StringAssert.Contains("not a single backend bit", multiple!.Message);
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
        // Arrange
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

            // Act
            first.Start();
            bool firstValidating = validating.Wait(TimeSpan.FromSeconds(20));
            second.Start();
            bool secondReached = secondReady.Wait(TimeSpan.FromSeconds(20));
            release.Set();
            bool firstJoined = first.Join(TimeSpan.FromSeconds(20));
            secondGate.Set();
            bool secondJoined = second.Join(TimeSpan.FromSeconds(20));
            uint kernelAbi = ShmNative.KernelAbi;

            // Assert
            Assert.True(firstValidating);
            Assert.True(secondReached);
            Assert.True(firstJoined);
            Assert.True(secondJoined);
            Assert.IsNull(failure);
            Assert.AreEqual(1u << 28, kernelAbi);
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
        // Arrange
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

            // Act
            first.Start();
            bool firstValidating = validating.Wait(TimeSpan.FromSeconds(20));
            second.Start();
            bool secondReached = secondReady.Wait(TimeSpan.FromSeconds(20));
            release.Set();
            bool firstJoined = first.Join(TimeSpan.FromSeconds(20));
            secondGate.Set();
            bool secondJoined = second.Join(TimeSpan.FromSeconds(20));

            // Assert
            Assert.True(firstValidating);
            Assert.True(secondReached);
            Assert.True(firstJoined);
            Assert.True(secondJoined);
            Assert.IsNull(failure);
        }
        finally
        {
            release.Set();
            secondGate.Set();
            RestoreNativeValidation();
        }
    }

    private static Exception? CaptureHandleFailure(string? path)
    {
        string? original = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        try
        {
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", path);
            Interop.NativeLibraryLoader.ResetForTesting();
            return TestEnvironment.CaptureException(() => _ = Interop.NativeLibraryLoader.Handle);
        }
        finally
        {
            Environment.SetEnvironmentVariable("MPMC_LIBRARY_PATH", original);
            ReloadRealLibrary();
        }
    }

    private static void RestoreNativeValidation()
    {
        ShmNative.ResetForTesting();
        _ = ShmNative.KernelAbi;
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
