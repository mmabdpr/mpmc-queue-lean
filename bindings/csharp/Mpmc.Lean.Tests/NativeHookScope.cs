// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0


namespace Mpmc.Lean.Tests;

/// <summary>Clears every deterministic native-boundary fake after a test.</summary>
internal sealed class NativeHookScope : IDisposable
{
    internal NativeHookScope()
    {
        Reset();
    }

    public void Dispose()
    {
        Reset();
    }

    private static void Reset()
    {
        Interop.NativeMethods.TestHooks.Create = null;
        Interop.NativeMethods.TestHooks.ShmConnect = null;
        Interop.NativeMethods.TestHooks.ShmSend = null;
        Interop.NativeMethods.TestHooks.ShmTryReserve = null;
        Interop.NativeMethods.TestHooks.ShmPublish = null;
        Interop.NativeMethods.TestHooks.ShmCancel = null;
        Interop.NativeMethods.TestHooks.ShmTryRecv = null;
        Interop.NativeMethods.TestHooks.ShmRelease = null;
        Interop.NativeMethods.TestHooks.ShmRequeue = null;
        Interop.NativeMethods.TestHooks.ShmCapacity = null;
        Interop.NativeMethods.TestHooks.ShmSlotSize = null;
        Interop.NativeMethods.TestHooks.ShmKernelAbi = null;
        Interop.NativeMethods.TestHooks.ShmAtomicAbi = null;
        Interop.NativeMethods.TestHooks.ShmAtomicBackendClass = null;
        Interop.NativeMethods.TestHooks.ShmStrError = null;
    }
}
