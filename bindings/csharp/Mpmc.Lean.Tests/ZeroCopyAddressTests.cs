// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies that callback spans point into the native shared-memory mapping.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class ZeroCopyAddressTests
{
    /// <summary>Verifies callback spans point into the native mapping.</summary>
    [Test]
    public void CallbackSpansPointIntoTheNativeMapping()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(8, 32, ShmPeers.SameUid));
            nint mappingBase = (nint)NativeTestHooks.MappingBase(channel.Raw);
            ulong mappingBytes = NativeTestHooks.MappingBytes(channel.Raw);
            nint writerAddress = 0;
            nint readerAddress = 0;
            byte receivedFirst = 0;

            // Act
            ShmSendResult sent = channel.TrySendWith(
                0,
                (_, slot) =>
                {
                    writerAddress = AddressOf(slot);
                    slot[0] = 1;
                    return ShmWriteDecision.Publish(1);
                });
            ShmReceiveResult received = channel.TryReceive(
                0,
                (_, payload) =>
                {
                    readerAddress = AddressOf(payload);
                    receivedFirst = payload[0];
                });

            // Assert
            Assert.AreNotEqual(0, mappingBase);
            Assert.True(mappingBytes > 65536);
            Assert.True(sent.IsPublished);
            AssertInDataRegion(writerAddress, mappingBase, mappingBytes);
            Assert.True(received.IsDelivered);
            Assert.AreEqual(1, receivedFirst);
            AssertInDataRegion(readerAddress, mappingBase, mappingBytes);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    private static void AssertInDataRegion(nint address, nint mappingBase, ulong mappingBytes)
    {
        Assert.True(address >= mappingBase + 65536);
        Assert.True(address < mappingBase + (nint)mappingBytes);
    }

    private static unsafe nint AddressOf(ReadOnlySpan<byte> span)
    {
        return (nint)Unsafe.AsPointer(ref MemoryMarshal.GetReference(span));
    }

    private static unsafe nint AddressOf(Span<byte> span)
    {
        return (nint)Unsafe.AsPointer(ref MemoryMarshal.GetReference(span));
    }
}

internal static class NativeTestHooks
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate ulong HandleToU64(nint handle);

    private static readonly nint Library = NativeLibrary.Load(
        Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH") ??
        throw new InvalidOperationException("MPMC_LIBRARY_PATH is not set"));

    private static readonly HandleToU64 Base =
        Marshal.GetDelegateForFunctionPointer<HandleToU64>(
            NativeLibrary.GetExport(Library, "mpmc_shm_test_mapping_base"));

    private static readonly HandleToU64 Bytes =
        Marshal.GetDelegateForFunctionPointer<HandleToU64>(
            NativeLibrary.GetExport(Library, "mpmc_shm_test_mapping_bytes"));

    internal static ulong MappingBase(nint handle)
    {
        return Base(handle);
    }

    internal static ulong MappingBytes(nint handle)
    {
        return Bytes(handle);
    }
}
