// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

// IDE0350 suggests removing explicit lambda parameter types, but a lambda
// containing ref or out parameters must use explicit types for every
// parameter (CS0748). The diagnostic is a false positive for these hooks.
#pragma warning disable IDE0350

using System.Diagnostics.CodeAnalysis;
using System.Runtime.InteropServices;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Exercises channel status mapping, cleanup, and native boundary failures.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class ChannelCoverageTests
{
    private static ShmOptions Options(int slots = 16, int slotSize = 64)
    {
        return new(slots, slotSize, ShmPeers.SameUid);
    }

    /// <summary>Verifies the public name and recycle counter are observable.</summary>
    [Test]
    public void NameAndRecycleCounterAreObservable()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.That(channel.Name, Is.EqualTo(name));
        Assert.That(channel.Capacity, Is.EqualTo(16));
        Assert.That(channel.SlotSize, Is.EqualTo(64));

        Assert.That(channel.RecycleFailures, Is.Zero);
        channel.NoteRecycleFailure();
        channel.NoteRecycleFailure();
        Assert.That(channel.RecycleFailures, Is.EqualTo(2));
    }

    /// <summary>Verifies every native atomic backend class is mapped or rejected.</summary>
    [Test]
    public void AtomicBackendMapsEveryNativeClass()
    {
        using NativeHookScope hooks = new();
        foreach (ShmAtomicBackend expected in Enum.GetValues<ShmAtomicBackend>())
        {
            Interop.NativeMethods.TestHooks.ShmAtomicBackendClass = () => (int)expected;
            Assert.That(ShmChannel.AtomicBackend, Is.EqualTo(expected));
        }

        Interop.NativeMethods.TestHooks.ShmAtomicBackendClass = static () => 42;
        _ = Assert.Throws<PlatformNotSupportedException>(() => _ = ShmChannel.AtomicBackend);
    }

    /// <summary>Verifies a lease acquired concurrently with disposal is rejected.</summary>
    [Test]
    public void LeaseAcquiredAfterDisposeIsRejected()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        channel.TestAfterAddRef = channel.Dispose;
        try
        {
            _ = Assert.Throws<ObjectDisposedException>(() => channel.TrySend([]));
        }
        finally
        {
            channel.TestAfterAddRef = null;
        }
    }

    /// <summary>Verifies native connect failures and a zero native error are reported.</summary>
    [Test]
    public unsafe void ConnectReportsNativeFailure()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using NativeHookScope hooks = new();

        Interop.NativeMethods.TestHooks.ShmConnect = ConnectNotFound;
        ShmChannel? channel = null;
        try
        {
            Assert.That(
                ShmChannel.TryConnect(name, Options(), out channel, out ShmStatus status),
                Is.False);
            Assert.That(channel, Is.Null);
            Assert.That(status, Is.EqualTo(ShmStatus.NotFound));

            Interop.NativeMethods.TestHooks.ShmConnect = ConnectWithoutError;
            Assert.That(
                ShmChannel.TryConnect(name, Options(), out channel, out status),
                Is.False);
            Assert.That(channel, Is.Null);
            Assert.That(status, Is.EqualTo(ShmStatus.Invalid));
        }
        finally
        {
            channel?.Dispose();
        }
    }

    /// <summary>Verifies the throwing connect path reports the native status.</summary>
    [Test]
    public void ConnectThrowsShmExceptionForInvalidNames()
    {
        ShmException failure = Assert.Throws<ShmException>(
            () => ShmChannel.Connect(string.Empty, Options()))!;
        Assert.That(failure.Status, Is.EqualTo(ShmStatus.InvalidName));
    }

    /// <summary>Verifies corrupt native geometry closes the handle and reports corruption.</summary>
    [Test]
    public void ConnectRejectsCorruptNativeGeometry()
    {
        using NativeHookScope hooks = new();

        AssertCorruptGeometry((ulong)int.MaxValue + 1, 64);
        AssertCorruptGeometry(16, 0);
        AssertCorruptGeometry(16, (ulong)int.MaxValue + 1);
    }

    /// <summary>Verifies invalid names are rejected by remove, recover, and generation removal.</summary>
    [Test]
    public void RemoveRoutesRejectInvalidNames()
    {
        string[] invalid = ["", ".", "..", "a/b", "a\0b", "\uD800", new string('n', 300)];
        foreach (string name in invalid)
        {
            Assert.That(ShmChannel.Remove(name), Is.EqualTo(ShmStatus.InvalidName), name);
            Assert.That(ShmChannel.Recover(name), Is.EqualTo(ShmStatus.InvalidName), name);
            Assert.That(
                ShmChannel.RemoveIfGeneration(name, default),
                Is.EqualTo(ShmStatus.InvalidName),
                name);
        }

        Assert.That(ShmChannel.TryEncodeName("ab", new byte[1], out _), Is.False);
        Assert.That(ShmChannel.TryEncodeName("\uD800", new byte[4], out _), Is.False);
    }

    /// <summary>Verifies copy-send results expose cleanup and mapped statuses.</summary>
    [Test]
    public void TrySendMapsStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        AssertSendStatus(channel, ShmStatus.Ok, ShmSendStatus.Ok, ShmCleanupOutcome.NotAttempted);
        AssertSendStatus(channel, ShmStatus.NoBuffer, ShmSendStatus.NoBuffer, ShmCleanupOutcome.NotAttempted);
        AssertSendStatus(channel, ShmStatus.TooLarge, ShmSendStatus.TooLarge, ShmCleanupOutcome.NotAttempted);
        AssertSendStatus(channel, ShmStatus.Removed, ShmSendStatus.Removed, ShmCleanupOutcome.NotAttempted);
        AssertSendStatus(channel, ShmStatus.Exhausted, ShmSendStatus.Exhausted, ShmCleanupOutcome.Unknown);
        AssertSendStatus(channel, ShmStatus.Corrupt, ShmSendStatus.Corrupt, ShmCleanupOutcome.Unknown);

        Interop.NativeMethods.TestHooks.ShmSend = static (_, _, _) => (int)ShmStatus.Invalid;
        _ = Assert.Throws<InvalidOperationException>(() => channel.TrySend([]));
        Interop.NativeMethods.TestHooks.ShmSend = static (_, _, _) => (int)ShmStatus.Forked;
        _ = Assert.Throws<InvalidOperationException>(() => channel.TrySend([]));
    }

    /// <summary>Verifies a failed reservation is mapped without cleanup.</summary>
    [Test]
    public void TrySendWithMapsReserveFailure()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        Interop.NativeMethods.TestHooks.ShmTryReserve = static (nint _, out nint buffer, out ulong capacity, out Interop.ShmTicket ticket) =>
        {
            buffer = 0;
            capacity = 0;
            ticket = default;
            return (int)ShmStatus.NoBuffer;
        };
        ShmSendResult result = channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(0));
        Assert.That(result.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
        Assert.That(result.Status, Is.EqualTo(ShmSendStatus.NoBuffer));
        Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
    }

    /// <summary>Verifies invalid reservation buffers are cancelled and reported.</summary>
    [Test]
    public void TrySendWithRejectsInvalidReservationBuffer()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        Interop.NativeMethods.TestHooks.ShmTryReserve = static (nint _, out nint buffer, out ulong capacity, out Interop.ShmTicket ticket) =>
        {
            buffer = 0;
            capacity = 16;
            ticket = default;
            return (int)ShmStatus.Ok;
        };
        Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;

        long baseline = channel.RecycleFailures;
        _ = Assert.Throws<InvalidOperationException>(
            () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
        Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

        Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
        _ = Assert.Throws<InvalidOperationException>(
            () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
        Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));

        nint buffer = Marshal.AllocHGlobal(16);
        try
        {
            Interop.NativeMethods.TestHooks.ShmTryReserve = (nint _, out nint reserved, out ulong capacity, out Interop.ShmTicket ticket) =>
            {
                reserved = buffer;
                capacity = (ulong)int.MaxValue + 1;
                ticket = default;
                return (int)ShmStatus.Ok;
            };
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies a throwing writer recycles the reservation and rethrows.</summary>
    [Test]
    public void TrySendWithWriterExceptionCancelsReservation()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        ReserveBytes(out nint buffer, 16);
        try
        {
            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(
                    0,
                    static (_, _) => throw new InvalidOperationException("writer")));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(
                    0,
                    static (_, _) => throw new InvalidOperationException("writer")));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies explicit cancellation maps cleanup and rejects invalid native statuses.</summary>
    [Test]
    public void TrySendWithCancelDecisionMapsStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        ReserveBytes(out nint buffer, 16);
        try
        {
            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            ShmSendResult canceled = channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel);
            Assert.That(canceled.Disposition, Is.EqualTo(ShmSendDisposition.Canceled));
            Assert.That(canceled.Status, Is.EqualTo(ShmSendStatus.Ok));
            Assert.That(canceled.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
            ShmSendResult failed = channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel);
            Assert.That(failed.Disposition, Is.EqualTo(ShmSendDisposition.Canceled));
            Assert.That(failed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(failed.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));

            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Invalid;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Forked;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 3));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies an oversized decision cancels and maps cleanup.</summary>
    [Test]
    public void TrySendWithOversizedDecisionCancels()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        ReserveBytes(out nint buffer, 4);
        try
        {
            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            ShmSendResult tooLarge = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(5));
            Assert.That(tooLarge.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
            Assert.That(tooLarge.Status, Is.EqualTo(ShmSendStatus.TooLarge));
            Assert.That(tooLarge.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));

            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
            ShmSendResult cleanupFailed = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(5));
            Assert.That(cleanupFailed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(cleanupFailed.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));

            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Invalid;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(5)));
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Forked;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(5)));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 3));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies publish statuses are mapped and fatal statuses throw.</summary>
    [Test]
    public void TrySendWithMapsPublishStatus()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        ReserveBytes(out nint buffer, 4);
        try
        {
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Ok;
            ShmSendResult published = channel.TrySendWith(
                0,
                static (_, slot) =>
                {
                    slot[0] = 1;
                    return ShmWriteDecision.Publish(1);
                });
            Assert.That(published.Disposition, Is.EqualTo(ShmSendDisposition.Published));
            Assert.That(published.Status, Is.EqualTo(ShmSendStatus.Ok));
            Assert.That(published.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));

            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.NoBuffer;
            ShmSendResult noBuffer = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(1));
            Assert.That(noBuffer.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
            Assert.That(noBuffer.Status, Is.EqualTo(ShmSendStatus.NoBuffer));
            Assert.That(noBuffer.Cleanup, Is.EqualTo(ShmCleanupOutcome.Unknown));

            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Corrupt;
            ShmSendResult corrupt = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(1));
            Assert.That(corrupt.Status, Is.EqualTo(ShmSendStatus.Corrupt));

            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Invalid;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(1)));
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Forked;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(1)));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies unavailable receive statuses are mapped and Invalid throws.</summary>
    [Test]
    public void TryReceiveMapsUnavailableStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        AssertReceiveStatus(channel, ShmStatus.Empty, ShmReceiveStatus.Empty);
        AssertReceiveStatus(channel, ShmStatus.Exhausted, ShmReceiveStatus.Exhausted);
        AssertReceiveStatus(channel, ShmStatus.Removed, ShmReceiveStatus.Removed);
        AssertReceiveStatus(channel, ShmStatus.Corrupt, ShmReceiveStatus.Corrupt);
        AssertReceiveStatus(channel, ShmStatus.Forked, ShmReceiveStatus.Forked);

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Invalid;
        };
        _ = Assert.Throws<InvalidOperationException>(
            () => channel.TryReceive(0, static (_, _) => { }));
    }

    /// <summary>Verifies invalid native messages are released with cleanup reported.</summary>
    [Test]
    public void TryReceiveRejectsInvalidMessages()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        nint buffer = Marshal.AllocHGlobal(8);
        try
        {
            (nint Data, ulong Length)[] invalidMessages =
            [
                (0, 1UL),
                (buffer, 65UL),
                (buffer, int.MaxValue + 1UL),
            ];
            foreach ((nint data, ulong length) in invalidMessages)
            {
                foreach (ShmStatus release in new[] { ShmStatus.Ok, ShmStatus.Corrupt })
                {
                    ReceiveMessage(out Interop.ShmMessage message, data, length);
                    Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
                    {
                        received = message;
                        return (int)ShmStatus.Ok;
                    };
                    Interop.NativeMethods.TestHooks.ShmRelease = (nint _, ref Interop.ShmMessage _) => (int)release;

                    long baseline = channel.RecycleFailures;
                    ShmReceiveResult result = channel.TryReceive(
                        0,
                        static (_, _) => Assert.Fail("reader must not run"));
                    Assert.That(result.Status, Is.EqualTo(ShmReceiveStatus.Corrupt));
                    Assert.That(
                        result.Cleanup,
                        Is.EqualTo(release == ShmStatus.Ok
                            ? ShmCleanupOutcome.Succeeded
                            : ShmCleanupOutcome.Failed));
                    Assert.That(
                        channel.RecycleFailures,
                        Is.EqualTo(release == ShmStatus.Ok ? baseline : baseline + 1));
                }
            }
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies reader exceptions release the token and propagate.</summary>
    [Test]
    public void TryReceiveReaderFailureReleasesToken()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        nint buffer = Marshal.AllocHGlobal(4);
        try
        {
            ReceiveMessage(out Interop.ShmMessage message, buffer, 4);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = message;
                return (int)ShmStatus.Ok;
            };

            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TryReceive(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TryReceive(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies successful delivery reports release cleanup.</summary>
    [Test]
    public void TryReceiveReportsReleaseCleanup()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        byte[] payload = [1, 2, 3, 4];
        nint buffer = Marshal.AllocHGlobal(payload.Length);
        try
        {
            Marshal.Copy(payload, 0, buffer, payload.Length);
            ReceiveMessage(out Interop.ShmMessage message, buffer, (ulong)payload.Length);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = message;
                return (int)ShmStatus.Ok;
            };

            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            byte[]? captured = null;
            ShmReceiveResult delivered = channel.TryReceive(
                0,
                (_, payloadBytes) => captured = payloadBytes.ToArray());
            Assert.That(delivered.Status, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(delivered.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(captured, Is.EqualTo(payload));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            ShmReceiveResult cleanupFailed = channel.TryReceive(
                delivered,
                static (_, _) => { });
            Assert.That(cleanupFailed.Status, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(cleanupFailed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies the destination-copy path maps statuses and cleanup.</summary>
    [Test]
    public void TryReceiveCopyMapsStatusesAndCleanup()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        byte[] destination = new byte[channel.SlotSize];
        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Empty;
        };
        Assert.That(
            channel.TryReceive(destination, out int length).Status,
            Is.EqualTo(ShmReceiveStatus.Empty));
        Assert.That(length, Is.Zero);

        nint buffer = Marshal.AllocHGlobal(4);
        try
        {
            Marshal.Copy(new byte[] { 9, 8, 7, 6 }, 0, buffer, 4);
            ReceiveMessage(out Interop.ShmMessage message, buffer, 4);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = message;
                return (int)ShmStatus.Ok;
            };

            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            ShmReceiveResult ok = channel.TryReceive(destination, out length);
            Assert.That(ok.Status, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(ok.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(length, Is.EqualTo(4));
            Assert.That(destination[..4], Is.EqualTo(new byte[] { 9, 8, 7, 6 }));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = channel.TryReceive(destination, out length);
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));

            ReceiveMessage(out Interop.ShmMessage invalid, 0, 1);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = invalid;
                return (int)ShmStatus.Ok;
            };
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            ShmReceiveResult corrupt = channel.TryReceive(destination, out length);
            Assert.That(corrupt.Status, Is.EqualTo(ShmReceiveStatus.Corrupt));
            Assert.That(corrupt.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 2));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies disposition status mapping and non-ok receive results.</summary>
    [Test]
    public void DispositionMapsUnavailableStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        foreach ((ShmStatus native, ShmReceiveStatus expected) in new[]
        {
            (ShmStatus.Empty, ShmReceiveStatus.Empty),
            (ShmStatus.Exhausted, ShmReceiveStatus.Exhausted),
            (ShmStatus.Removed, ShmReceiveStatus.Removed),
            (ShmStatus.Corrupt, ShmReceiveStatus.Corrupt),
            (ShmStatus.Forked, ShmReceiveStatus.Forked),
        })
        {
            int status = (int)native;
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
            {
                message = default;
                return status;
            };
            ShmDispositionResult result = channel.TryReceiveDisposition(
                0,
                static (_, _) => ShmDisposition.Ack);
            Assert.That(result.Status, Is.EqualTo(expected));
            Assert.That(result.Disposition, Is.EqualTo(ShmDisposition.Ack));
            Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
        }

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Invalid;
        };
        _ = Assert.Throws<InvalidOperationException>(
            () => channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Ack));
    }

    /// <summary>Verifies invalid disposition messages are released.</summary>
    [Test]
    public void DispositionRejectsInvalidMessage()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        ReceiveMessage(out Interop.ShmMessage message, 0, 1);
        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
        {
            received = message;
            return (int)ShmStatus.Ok;
        };

        long baseline = channel.RecycleFailures;
        Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
        ShmDispositionResult ok = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Requeue);
        Assert.That(ok.Status, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(ok.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
        Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

        Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
        ShmDispositionResult failed = channel.TryReceiveDisposition(
            0,
            static (_, _) => ShmDisposition.Requeue);
        Assert.That(failed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
        Assert.That(failed.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
        Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));
    }

    /// <summary>Verifies disposition reader failures release the token.</summary>
    [Test]
    public void DispositionReaderFailureReleasesToken()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        nint buffer = Marshal.AllocHGlobal(1);
        try
        {
            ReceiveMessage(out Interop.ShmMessage message, buffer, 1);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = message;
                return (int)ShmStatus.Ok;
            };

            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TryReceiveDisposition(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline));

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TryReceiveDisposition(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 1));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies ack, ack-and-stop, requeue, and invalid dispositions.</summary>
    [Test]
    public void DispositionAppliesEveryOutcome()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        nint buffer = Marshal.AllocHGlobal(2);
        try
        {
            ReceiveMessage(out Interop.ShmMessage message, buffer, 2);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = message;
                return (int)ShmStatus.Ok;
            };

            long baseline = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            Interop.NativeMethods.TestHooks.ShmRequeue = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;

            foreach (ShmDisposition disposition in new[]
            {
                ShmDisposition.Ack,
                ShmDisposition.AckAndStop,
                ShmDisposition.Requeue,
            })
            {
                ShmDispositionResult result = channel.TryReceiveDisposition(
                    0,
                    (_, _) => disposition);
                Assert.That(result.Status, Is.EqualTo(ShmReceiveStatus.Ok));
                Assert.That(result.Disposition, Is.EqualTo(disposition));
                Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            }

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            Interop.NativeMethods.TestHooks.ShmRequeue = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Ack);
            _ = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.AckAndStop);
            _ = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Requeue);
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 3));

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TryReceiveDisposition(0, static (_, _) => (ShmDisposition)99));
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = Assert.Throws<InvalidOperationException>(
                () => channel.TryReceiveDisposition(0, static (_, _) => (ShmDisposition)99));
            Assert.That(channel.RecycleFailures, Is.EqualTo(baseline + 4));
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies the status mapping helpers are closed over known native values.</summary>
    [Test]
    public void MappingHelpersCoverEveryStatus()
    {
        Assert.That(ShmChannel.CleanupOutcome((int)ShmStatus.Ok), Is.EqualTo(ShmCleanupOutcome.Succeeded));
        Assert.That(ShmChannel.CleanupOutcome((int)ShmStatus.Corrupt), Is.EqualTo(ShmCleanupOutcome.Failed));

        foreach ((ShmStatus native, ShmSendStatus expected) in new[]
        {
            (ShmStatus.NoBuffer, ShmSendStatus.NoBuffer),
            (ShmStatus.TooLarge, ShmSendStatus.TooLarge),
            (ShmStatus.Exhausted, ShmSendStatus.Exhausted),
            (ShmStatus.Removed, ShmSendStatus.Removed),
            (ShmStatus.Corrupt, ShmSendStatus.Corrupt),
            (ShmStatus.Forked, ShmSendStatus.Forked),
        })
        {
            Assert.That(ShmChannel.MapSendStatus((int)native), Is.EqualTo(expected));
        }

        foreach ((ShmStatus native, ShmReceiveStatus expected) in new[]
        {
            (ShmStatus.Empty, ShmReceiveStatus.Empty),
            (ShmStatus.Exhausted, ShmReceiveStatus.Exhausted),
            (ShmStatus.Removed, ShmReceiveStatus.Removed),
            (ShmStatus.Corrupt, ShmReceiveStatus.Corrupt),
            (ShmStatus.Forked, ShmReceiveStatus.Forked),
        })
        {
            Assert.That(ShmChannel.MapReceiveStatus((int)native), Is.EqualTo(expected));
        }

        _ = Assert.Throws<InvalidOperationException>(() => ShmChannel.MapSendStatus(99));
        _ = Assert.Throws<InvalidOperationException>(() => ShmChannel.MapReceiveStatus(99));
    }

    private static unsafe nint ConnectNotFound(
        byte* name,
        ref Interop.ShmConfig config,
        out int error)
    {
        _ = name;
        _ = config;
        error = (int)ShmStatus.NotFound;
        return 0;
    }

    private static unsafe nint ConnectWithoutError(
        byte* name,
        ref Interop.ShmConfig config,
        out int error)
    {
        _ = name;
        _ = config;
        error = 0;
        return 0;
    }

    [SuppressMessage(
        "Style",
        "IDE0018:Inline variable declaration",
        Justification = "The channel variable must be declared before the try block so the finally can dispose an unexpected handle.")]
    private static void AssertCorruptGeometry(ulong capacity, ulong slotSize)
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmCapacity = _ => capacity;
        Interop.NativeMethods.TestHooks.ShmSlotSize = _ => slotSize;
        ShmChannel? channel = null;
        ShmStatus status;
        try
        {
            Assert.That(
                ShmChannel.TryConnect(name, Options(), out channel, out status),
                Is.False);
            Assert.That(channel, Is.Null);
            Assert.That(status, Is.EqualTo(ShmStatus.Corrupt));
        }
        finally
        {
            channel?.Dispose();
        }
    }

    private static void AssertSendStatus(
        ShmChannel channel,
        ShmStatus native,
        ShmSendStatus expected,
        ShmCleanupOutcome cleanup)
    {
        Interop.NativeMethods.TestHooks.ShmSend = (_, _, _) => (int)native;
        ShmSendResult result = channel.TrySend([]);
        Assert.That(result.Status, Is.EqualTo(expected));
        Assert.That(result.Cleanup, Is.EqualTo(cleanup));
        Assert.That(
            result.Disposition,
            Is.EqualTo(native == ShmStatus.Ok
                ? ShmSendDisposition.Published
                : ShmSendDisposition.Failed));
    }

    private static void AssertReceiveStatus(
        ShmChannel channel,
        ShmStatus native,
        ShmReceiveStatus expected)
    {
        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)native;
        };
        ShmReceiveResult result = channel.TryReceive(0, static (_, _) => { });
        Assert.That(result.Status, Is.EqualTo(expected));
        Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
    }

    private static void ReserveBytes(out nint buffer, int size)
    {
        buffer = Marshal.AllocHGlobal(size);
        nint reserved = buffer;
        Interop.NativeMethods.TestHooks.ShmTryReserve = (nint _, out nint pointer, out ulong capacity, out Interop.ShmTicket ticket) =>
        {
            pointer = reserved;
            capacity = (ulong)size;
            ticket = default;
            return (int)ShmStatus.Ok;
        };
    }

    private static void ReceiveMessage(out Interop.ShmMessage message, nint data, ulong length)
    {
        message = new Interop.ShmMessage
        {
            Data = data,
            Len = length,
        };
    }
}

#pragma warning restore IDE0350
