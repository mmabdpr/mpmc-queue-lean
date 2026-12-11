// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Runtime.InteropServices;

namespace Mpmc.Lean.Interop;

[StructLayout(LayoutKind.Sequential)]
internal struct ShmConfig
{
    public uint Size;
    public uint Peers;
    public ulong Slots;
    public ulong SlotSize;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ShmTicket
{
    public nint Owner;
    public ulong Slot;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ShmMessage
{
    public nint Owner;
    public ulong Slot;
    public ulong Len;
    public nint Data;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ShmNonce
{
    public ulong Lo;
    public ulong Hi;
}

internal static partial class NativeMethods
{
    internal const string LibraryName = "mpmc";

    [LibraryImport(LibraryName, EntryPoint = "mpmc_create")]
    private static partial nint CreateImport(ulong capacity);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_destroy")]
    internal static partial void Destroy(nint queue);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_push")]
    internal static partial byte Push(nint queue, ulong value);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_pop")]
    internal static partial byte Pop(nint queue, out ulong value);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_connect")]
    private static unsafe partial nint ShmConnectImport(
        byte* name,
        ref ShmConfig config,
        out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_close")]
    internal static partial void ShmClose(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_remove")]
    internal static unsafe partial int ShmRemove(byte* name, out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_remove_if_generation")]
    internal static unsafe partial int ShmRemoveIfGeneration(
        byte* name,
        ShmNonce expected,
        out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_recover")]
    internal static unsafe partial int ShmRecover(byte* name, out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_send")]
    private static partial int ShmSendImport(nint channel, nint data, ulong length);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_try_reserve")]
    private static partial int ShmTryReserveImport(
        nint channel,
        out nint buffer,
        out ulong capacity,
        out ShmTicket ticket);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_publish")]
    private static partial int ShmPublishImport(
        nint channel,
        ref ShmTicket ticket,
        ulong length);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_cancel")]
    private static partial int ShmCancelImport(nint channel, ref ShmTicket ticket);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_try_recv")]
    private static partial int ShmTryRecvImport(nint channel, out ShmMessage message);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_release")]
    private static partial int ShmReleaseImport(nint channel, ref ShmMessage message);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_requeue")]
    private static partial int ShmRequeueImport(nint channel, ref ShmMessage message);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_capacity")]
    private static partial ulong ShmCapacityImport(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_slot_size")]
    private static partial ulong ShmSlotSizeImport(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_generation")]
    internal static partial ShmNonce ShmGeneration(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_kernel_abi")]
    private static partial uint ShmKernelAbiImport();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_kernel_abi64")]
    internal static partial ulong ShmKernelAbi64();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_atomic_abi")]
    private static partial ulong ShmAtomicAbiImport();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_atomic_backend_class")]
    private static partial int ShmAtomicBackendClassImport();

#if MPMC_CSHARP_TESTING
    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_exhaust_data_queue")]
    internal static partial void ShmTestExhaustDataQueue(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_restore_limits")]
    internal static partial void ShmTestRestoreLimits(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_release_attempts")]
    internal static partial ulong ShmTestReleaseAttempts();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_reset_release_attempts")]
    internal static partial void ShmTestResetReleaseAttempts();
#endif

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_strerror")]
    private static partial nint ShmStrErrorImport(int status);

    internal static nint Create(ulong capacity)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.Create is { } hook)
        {
            return hook(capacity);
        }
#endif
        return CreateImport(capacity);
    }

    internal static unsafe nint ShmConnect(
        byte* name,
        ref ShmConfig config,
        out int error)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmConnect is { } hook)
        {
            return hook(name, ref config, out error);
        }
#endif
        return ShmConnectImport(name, ref config, out error);
    }

    internal static int ShmSend(nint channel, nint data, ulong length)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmSend is { } hook)
        {
            return hook(channel, data, length);
        }
#endif
        return ShmSendImport(channel, data, length);
    }

    internal static int ShmTryReserve(
        nint channel,
        out nint buffer,
        out ulong capacity,
        out ShmTicket ticket)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmTryReserve is { } hook)
        {
            return hook(channel, out buffer, out capacity, out ticket);
        }
#endif
        return ShmTryReserveImport(channel, out buffer, out capacity, out ticket);
    }

    internal static int ShmPublish(nint channel, ref ShmTicket ticket, ulong length)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmPublish is { } hook)
        {
            return hook(channel, ref ticket, length);
        }
#endif
        return ShmPublishImport(channel, ref ticket, length);
    }

    internal static int ShmCancel(nint channel, ref ShmTicket ticket)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmCancel is { } hook)
        {
            return hook(channel, ref ticket);
        }
#endif
        return ShmCancelImport(channel, ref ticket);
    }

    internal static int ShmTryRecv(nint channel, out ShmMessage message)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmTryRecv is { } hook)
        {
            return hook(channel, out message);
        }
#endif
        return ShmTryRecvImport(channel, out message);
    }

    internal static int ShmRelease(nint channel, ref ShmMessage message)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmRelease is { } hook)
        {
            return hook(channel, ref message);
        }
#endif
        return ShmReleaseImport(channel, ref message);
    }

    internal static int ShmRequeue(nint channel, ref ShmMessage message)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmRequeue is { } hook)
        {
            return hook(channel, ref message);
        }
#endif
        return ShmRequeueImport(channel, ref message);
    }

    internal static ulong ShmCapacity(nint channel)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmCapacity is { } hook)
        {
            return hook(channel);
        }
#endif
        return ShmCapacityImport(channel);
    }

    internal static ulong ShmSlotSize(nint channel)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmSlotSize is { } hook)
        {
            return hook(channel);
        }
#endif
        return ShmSlotSizeImport(channel);
    }

    internal static uint ShmKernelAbi()
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmKernelAbi is { } hook)
        {
            return hook();
        }
#endif
        return ShmKernelAbiImport();
    }

    internal static ulong ShmAtomicAbi()
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmAtomicAbi is { } hook)
        {
            return hook();
        }
#endif
        return ShmAtomicAbiImport();
    }

    internal static int ShmAtomicBackendClass()
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmAtomicBackendClass is { } hook)
        {
            return hook();
        }
#endif
        return ShmAtomicBackendClassImport();
    }

    internal static nint ShmStrError(int status)
    {
#if MPMC_CSHARP_TESTING
        if (TestHooks.ShmStrError is { } hook)
        {
            return hook(status);
        }
#endif
        return ShmStrErrorImport(status);
    }

    internal static readonly string[] QueueExports =
    [
        "mpmc_create",
        "mpmc_destroy",
        "mpmc_push",
        "mpmc_pop",
    ];

    internal static readonly string[] ShmExports =
    [
        "mpmc_shm_connect",
        "mpmc_shm_close",
        "mpmc_shm_remove",
        "mpmc_shm_recover",
        "mpmc_shm_send",
        "mpmc_shm_try_reserve",
        "mpmc_shm_publish",
        "mpmc_shm_cancel",
        "mpmc_shm_try_recv",
        "mpmc_shm_release",
        "mpmc_shm_capacity",
        "mpmc_shm_slot_size",
        "mpmc_shm_generation",
        "mpmc_shm_kernel_abi",
        "mpmc_shm_kernel_abi64",
        "mpmc_shm_atomic_abi",
        "mpmc_shm_strerror",
    ];

    /* Added in 0.3.0.  Kept separate so an older native library can still
     * serve the legacy operations; a new operation validates these exports
     * before it can pop a message or mutate the namespace. */
    internal static readonly string[] ShmDispositionExports =
    [
        "mpmc_shm_requeue",
        "mpmc_shm_remove_if_generation",
        "mpmc_shm_atomic_backend_class",
    ];

#if MPMC_CSHARP_TESTING
    /* Deterministic native-boundary fakes for unit tests.  Production builds
     * never compile these fields; the public wrapper methods above fall
     * straight through to the LibraryImport stubs. */
    internal static class TestHooks
    {
        internal static Func<ulong, nint>? Create;

        internal static ShmConnectHook? ShmConnect;

        internal static Func<nint, nint, ulong, int>? ShmSend;

        internal static ShmTryReserveHook? ShmTryReserve;

        internal static ShmTicketLengthHook? ShmPublish;

        internal static ShmTicketHook? ShmCancel;

        internal static ShmTryRecvHook? ShmTryRecv;

        internal static ShmMessageHook? ShmRelease;

        internal static ShmMessageHook? ShmRequeue;

        internal static Func<nint, ulong>? ShmCapacity;

        internal static Func<nint, ulong>? ShmSlotSize;

        internal static Func<uint>? ShmKernelAbi;

        internal static Func<ulong>? ShmAtomicAbi;

        internal static Func<int>? ShmAtomicBackendClass;

        internal static Func<int, nint>? ShmStrError;
    }

    internal unsafe delegate nint ShmConnectHook(
        byte* name,
        ref ShmConfig config,
        out int error);

    internal delegate int ShmTryReserveHook(
        nint channel,
        out nint buffer,
        out ulong capacity,
        out ShmTicket ticket);

    internal delegate int ShmTicketHook(nint channel, ref ShmTicket ticket);

    internal delegate int ShmTicketLengthHook(
        nint channel,
        ref ShmTicket ticket,
        ulong length);

    internal delegate int ShmTryRecvHook(nint channel, out ShmMessage message);

    internal delegate int ShmMessageHook(nint channel, ref ShmMessage message);
#endif
}
