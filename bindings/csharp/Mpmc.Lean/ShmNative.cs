// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Runtime.InteropServices;
using Mpmc.Lean.Interop;

namespace Mpmc.Lean;

/// <summary>Native shared-memory ABI values and status text.</summary>
public static class ShmNative
{
    private static readonly Lock Sync = new();
    private static bool _validated;
    private static bool _dispositionValidated;

    /// <summary>Coarse native kernel/layout ABI value.</summary>
    public static uint KernelAbi
    {
        get
        {
            EnsureCompatible();
            return NativeMethods.ShmKernelAbi();
        }
    }

    /// <summary>Full native kernel/layout ABI hash.</summary>
    public static ulong KernelAbi64
    {
        get
        {
            EnsureCompatible();
            return NativeMethods.ShmKernelAbi64();
        }
    }

    /// <summary>Single-bit native atomic backend descriptor.</summary>
    public static ulong AtomicAbi
    {
        get
        {
            EnsureCompatible();
            return NativeMethods.ShmAtomicAbi();
        }
    }

    /// <summary>Returns the native text for a shared-memory status.</summary>
    public static string StatusText(ShmStatus status)
    {
        try
        {
            nint pointer = NativeMethods.ShmStrError((int)status);
            return Marshal.PtrToStringUTF8(pointer) ?? status.ToString();
        }
        catch (Exception error) when (error is DllNotFoundException
            or BadImageFormatException
            or PlatformNotSupportedException)
        {
            // Constructing an exception for an invalid name can happen before
            // the native library is loaded. Do not replace it with a loader
            // failure; the enum name is still a useful diagnostic.
            return status.ToString();
        }
    }

    internal static void EnsureCompatible()
    {
        if (Volatile.Read(ref _validated))
        {
            return;
        }

#if MPMC_CSHARP_TESTING
        TestBeforeValidationLock?.Invoke();
#endif

        lock (Sync)
        {
            if (_validated)
            {
                return;
            }

            NativeLibraryLoader.ValidateExports(NativeMethods.ShmExports);
            uint kernel = NativeMethods.ShmKernelAbi();
            if ((kernel >> 28) != 1)
            {
                throw new PlatformNotSupportedException(
                    $"native shared-memory ABI scheme is {kernel >> 28}, expected 1");
            }

            ulong atomic = NativeMethods.ShmAtomicAbi();
            if (atomic == 0 || (atomic & (atomic - 1)) != 0)
            {
                throw new PlatformNotSupportedException(
                    $"native shared-memory atomic ABI is not a single backend bit: 0x{atomic:x}");
            }

            _validated = true;
        }
    }

    /* Validate the additive 0.3.0 exports before a new operation can acquire
     * a token or touch the namespace.  Legacy operations keep working against
     * an older native library. */
    internal static void EnsureDispositionCompatible()
    {
        EnsureCompatible();
        if (Volatile.Read(ref _dispositionValidated))
        {
            return;
        }

#if MPMC_CSHARP_TESTING
        TestBeforeDispositionLock?.Invoke();
#endif

        lock (Sync)
        {
            if (_dispositionValidated)
            {
                return;
            }
            NativeLibraryLoader.ValidateExports(NativeMethods.ShmDispositionExports);
#if MPMC_CSHARP_TESTING
            TestDispositionLockEntered?.Invoke();
#endif
            _dispositionValidated = true;
        }
    }

#if MPMC_CSHARP_TESTING
    /* Deterministic seams for the double-checked-lock branches.  The
     * disposition barrier runs while Sync is held so a second caller can
     * block on the monitor and then observe the validated flag. */
    internal static Action? TestDispositionLockEntered;

    internal static Action? TestBeforeValidationLock;

    internal static Action? TestBeforeDispositionLock;

    internal static void ResetForTesting()
    {
        Volatile.Write(ref _validated, false);
        Volatile.Write(ref _dispositionValidated, false);
        TestDispositionLockEntered = null;
        TestBeforeValidationLock = null;
        TestBeforeDispositionLock = null;
    }
#endif
}
