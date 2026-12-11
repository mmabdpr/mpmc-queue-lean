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
/// <remarks>
/// The status-mapping tests drive the native hooks through several scenarios.
/// The Act phase runs every scenario and collects the produced results; the
/// Assert phase then checks the collected results. This is the documented
/// fault-injection exception to a single setup block.
/// </remarks>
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        string actualName = channel.Name;
        int capacity = channel.Capacity;
        int slotSize = channel.SlotSize;
        long initial = channel.RecycleFailures;
        channel.NoteRecycleFailure();
        channel.NoteRecycleFailure();
        long afterFailures = channel.RecycleFailures;

        // Assert
        Assert.That(actualName, Is.EqualTo(name));
        Assert.That(capacity, Is.EqualTo(16));
        Assert.That(slotSize, Is.EqualTo(64));
        Assert.That(initial, Is.Zero);
        Assert.That(afterFailures, Is.EqualTo(2));
    }

    /// <summary>Verifies every native atomic backend class is mapped or rejected.</summary>
    [Test]
    public void AtomicBackendMapsEveryNativeClass()
    {
        // Arrange
        using NativeHookScope hooks = new();

        // Act
        List<(ShmAtomicBackend Expected, ShmAtomicBackend Actual)> mapped = [];
        foreach (ShmAtomicBackend expected in Enum.GetValues<ShmAtomicBackend>())
        {
            Interop.NativeMethods.TestHooks.ShmAtomicBackendClass = () => (int)expected;
            mapped.Add((expected, ShmChannel.AtomicBackend));
        }

        Interop.NativeMethods.TestHooks.ShmAtomicBackendClass = static () => 42;
        Exception? unknownClass =
            TestEnvironment.CaptureException(() => _ = ShmChannel.AtomicBackend);

        // Assert
        foreach ((ShmAtomicBackend expected, ShmAtomicBackend actual) in mapped)
        {
            Assert.That(actual, Is.EqualTo(expected));
        }
        Assert.That(unknownClass, Is.TypeOf<PlatformNotSupportedException>());
    }

    /// <summary>Verifies a lease acquired concurrently with disposal is rejected.</summary>
    [Test]
    public void LeaseAcquiredAfterDisposeIsRejected()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        channel.TestAfterAddRef = channel.Dispose;
        Exception? failure;
        try
        {
            // Act
            failure = TestEnvironment.CaptureException(() => channel.TrySend([]));
        }
        finally
        {
            channel.TestAfterAddRef = null;
        }

        // Assert
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies native connect failures and a zero native error are reported.</summary>
    [Test]
    public unsafe void ConnectReportsNativeFailure()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmConnect = ConnectNotFound;

        // Act
        bool firstConnected = ShmChannel.TryConnect(
            name,
            Options(),
            out ShmChannel? firstChannel,
            out ShmStatus firstStatus);
        Interop.NativeMethods.TestHooks.ShmConnect = ConnectWithoutError;
        bool secondConnected = ShmChannel.TryConnect(
            name,
            Options(),
            out ShmChannel? secondChannel,
            out ShmStatus secondStatus);
        firstChannel?.Dispose();
        secondChannel?.Dispose();

        // Assert
        Assert.That(firstConnected, Is.False);
        Assert.That(firstChannel, Is.Null);
        Assert.That(firstStatus, Is.EqualTo(ShmStatus.NotFound));
        Assert.That(secondConnected, Is.False);
        Assert.That(secondChannel, Is.Null);
        Assert.That(secondStatus, Is.EqualTo(ShmStatus.Invalid));
    }

    /// <summary>Verifies the throwing connect path reports the native status.</summary>
    [Test]
    public void ConnectThrowsShmExceptionForInvalidNames()
    {
        // Act
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = ShmChannel.Connect(string.Empty, Options()));

        // Assert
        ShmException exception = (ShmException)failure!;
        Assert.That(failure, Is.TypeOf<ShmException>());
        Assert.That(exception.Status, Is.EqualTo(ShmStatus.InvalidName));
    }

    /// <summary>Verifies corrupt native geometry closes the handle and reports corruption.</summary>
    [Test]
    public void ConnectRejectsCorruptNativeGeometry()
    {
        // Act
        List<(bool Connected, ShmChannel? Channel, ShmStatus Status)> outcomes = [];
        foreach ((ulong Capacity, ulong SlotSize) geometry in new[]
        {
            ((ulong)int.MaxValue + 1, 64UL),
            (16UL, 0UL),
            (16UL, (ulong)int.MaxValue + 1),
        })
        {
            using TestEnvironment.ChannelScope scope =
                TestEnvironment.NewChannelScope(out string name);
            using NativeHookScope hooks = new();
            Interop.NativeMethods.TestHooks.ShmCapacity = _ => geometry.Capacity;
            Interop.NativeMethods.TestHooks.ShmSlotSize = _ => geometry.SlotSize;
            bool connected = ShmChannel.TryConnect(
                name,
                Options(),
                out ShmChannel? channel,
                out ShmStatus status);
            outcomes.Add((connected, channel, status));
            channel?.Dispose();
        }

        // Assert
        foreach ((bool connected, ShmChannel? channel, ShmStatus status) in outcomes)
        {
            Assert.That(connected, Is.False);
            Assert.That(channel, Is.Null);
            Assert.That(status, Is.EqualTo(ShmStatus.Corrupt));
        }
    }

    /// <summary>Verifies invalid names are rejected by remove, recover, and generation removal.</summary>
    [Test]
    public void RemoveRoutesRejectInvalidNames()
    {
        // Arrange
        string[] invalid = ["", ".", "..", "a/b", "a\0b", "\uD800", new string('n', 300)];

        // Act
        List<(string Name, ShmStatus Remove, ShmStatus Recover, ShmStatus RemoveGeneration)> removed = [];
        foreach (string name in invalid)
        {
            removed.Add(
                (name,
                 ShmChannel.Remove(name),
                 ShmChannel.Recover(name),
                 ShmChannel.RemoveIfGeneration(name, default)));
        }

        bool shortDestination = ShmChannel.TryEncodeName("ab", new byte[1], out _);
        bool invalidName = ShmChannel.TryEncodeName("\uD800", new byte[4], out _);

        // Assert
        foreach ((string name, ShmStatus remove, ShmStatus recover, ShmStatus removeGeneration) in removed)
        {
            Assert.That(remove, Is.EqualTo(ShmStatus.InvalidName), name);
            Assert.That(recover, Is.EqualTo(ShmStatus.InvalidName), name);
            Assert.That(removeGeneration, Is.EqualTo(ShmStatus.InvalidName), name);
        }
        Assert.That(shortDestination, Is.False);
        Assert.That(invalidName, Is.False);
    }

    /// <summary>Verifies copy-send results expose cleanup and mapped statuses.</summary>
    [Test]
    public void TrySendMapsStatuses()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        (ShmStatus Native, ShmSendStatus Status, ShmCleanupOutcome Cleanup)[] statuses =
        [
            (ShmStatus.Ok, ShmSendStatus.Ok, ShmCleanupOutcome.NotAttempted),
            (ShmStatus.NoBuffer, ShmSendStatus.NoBuffer, ShmCleanupOutcome.NotAttempted),
            (ShmStatus.TooLarge, ShmSendStatus.TooLarge, ShmCleanupOutcome.NotAttempted),
            (ShmStatus.Removed, ShmSendStatus.Removed, ShmCleanupOutcome.NotAttempted),
            (ShmStatus.Exhausted, ShmSendStatus.Exhausted, ShmCleanupOutcome.Unknown),
            (ShmStatus.Corrupt, ShmSendStatus.Corrupt, ShmCleanupOutcome.Unknown),
        ];

        // Act
        List<(ShmSendStatus Expected, ShmCleanupOutcome Cleanup, ShmSendResult Result)> sends = [];
        foreach ((ShmStatus native, ShmSendStatus expected, ShmCleanupOutcome cleanup) in statuses)
        {
            sends.Add((expected, cleanup, SendWithStatus(channel, native)));
        }

        Interop.NativeMethods.TestHooks.ShmSend = static (_, _, _) => (int)ShmStatus.Invalid;
        Exception? invalid = TestEnvironment.CaptureException(() => channel.TrySend([]));
        Interop.NativeMethods.TestHooks.ShmSend = static (_, _, _) => (int)ShmStatus.Forked;
        Exception? forked = TestEnvironment.CaptureException(() => channel.TrySend([]));

        // Assert
        foreach ((ShmSendStatus expected, ShmCleanupOutcome cleanup, ShmSendResult result) in sends)
        {
            Assert.That(result.Status, Is.EqualTo(expected));
            Assert.That(result.Cleanup, Is.EqualTo(cleanup));
            Assert.That(
                result.Disposition,
                Is.EqualTo(expected == ShmSendStatus.Ok
                    ? ShmSendDisposition.Published
                    : ShmSendDisposition.Failed));
        }
        Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
        Assert.That(forked, Is.TypeOf<InvalidOperationException>());
    }

    /// <summary>Verifies a failed reservation is mapped without cleanup.</summary>
    [Test]
    public void TrySendWithMapsReserveFailure()
    {
        // Arrange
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

        // Act
        ShmSendResult result = channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(0));

        // Assert
        Assert.That(result.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
        Assert.That(result.Status, Is.EqualTo(ShmSendStatus.NoBuffer));
        Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
    }

    /// <summary>Verifies invalid reservation buffers are cancelled and reported.</summary>
    [Test]
    public void TrySendWithRejectsInvalidReservationBuffer()
    {
        // Arrange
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

        // Act
        Exception? zeroBuffer = TestEnvironment.CaptureException(
            () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
        long afterZeroBuffer = channel.RecycleFailures;
        Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
        Exception? corruptCancel = TestEnvironment.CaptureException(
            () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
        long afterCorruptCancel = channel.RecycleFailures;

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
            Exception? oversizedCapacity = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));

            // Assert
            Assert.That(zeroBuffer, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterZeroBuffer, Is.EqualTo(baseline));
            Assert.That(corruptCancel, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterCorruptCancel, Is.EqualTo(baseline + 1));
            Assert.That(oversizedCapacity, Is.TypeOf<InvalidOperationException>());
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        ReserveBytes(out nint buffer, 16);
        try
        {
            long baseline = channel.RecycleFailures;

            // Act
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            Exception? successfulCancel = TestEnvironment.CaptureException(
                () => channel.TrySendWith(
                    0,
                    static (_, _) => throw new InvalidOperationException("writer")));
            long afterSuccessfulCancel = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
            Exception? failedCancel = TestEnvironment.CaptureException(
                () => channel.TrySendWith(
                    0,
                    static (_, _) => throw new InvalidOperationException("writer")));
            long afterFailedCancel = channel.RecycleFailures;

            // Assert
            Assert.That(successfulCancel, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterSuccessfulCancel, Is.EqualTo(baseline));
            Assert.That(failedCancel, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterFailedCancel, Is.EqualTo(baseline + 1));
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        ReserveBytes(out nint buffer, 16);
        try
        {
            long baseline = channel.RecycleFailures;

            // Act
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            ShmSendResult canceled = channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel);
            long afterCanceled = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
            ShmSendResult failed = channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel);
            long afterFailed = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Invalid;
            Exception? invalid = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Forked;
            Exception? forked = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Cancel));
            long afterFatal = channel.RecycleFailures;

            // Assert
            Assert.That(canceled.Disposition, Is.EqualTo(ShmSendDisposition.Canceled));
            Assert.That(canceled.Status, Is.EqualTo(ShmSendStatus.Ok));
            Assert.That(canceled.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(afterCanceled, Is.EqualTo(baseline));
            Assert.That(failed.Disposition, Is.EqualTo(ShmSendDisposition.Canceled));
            Assert.That(failed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(failed.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(afterFailed, Is.EqualTo(baseline + 1));
            Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
            Assert.That(forked, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterFatal, Is.EqualTo(baseline + 3));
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        ReserveBytes(out nint buffer, 4);
        try
        {
            long baseline = channel.RecycleFailures;

            // Act
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Ok;
            ShmSendResult tooLarge = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(5));
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Corrupt;
            ShmSendResult cleanupFailed = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(5));
            long afterCleanupFailed = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Invalid;
            Exception? invalid = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(5)));
            Interop.NativeMethods.TestHooks.ShmCancel = static (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.Forked;
            Exception? forked = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(5)));
            long afterFatal = channel.RecycleFailures;

            // Assert
            Assert.That(tooLarge.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
            Assert.That(tooLarge.Status, Is.EqualTo(ShmSendStatus.TooLarge));
            Assert.That(tooLarge.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(cleanupFailed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(cleanupFailed.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(afterCleanupFailed, Is.EqualTo(baseline + 1));
            Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
            Assert.That(forked, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterFatal, Is.EqualTo(baseline + 3));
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        ReserveBytes(out nint buffer, 4);
        try
        {
            // Act
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Ok;
            ShmSendResult published = channel.TrySendWith(
                0,
                static (_, slot) =>
                {
                    slot[0] = 1;
                    return ShmWriteDecision.Publish(1);
                });
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.NoBuffer;
            ShmSendResult noBuffer = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(1));
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Corrupt;
            ShmSendResult corrupt = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Publish(1));
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Invalid;
            Exception? invalid = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(1)));
            Interop.NativeMethods.TestHooks.ShmPublish = static (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.Forked;
            Exception? forked = TestEnvironment.CaptureException(
                () => channel.TrySendWith(0, static (_, _) => ShmWriteDecision.Publish(1)));

            // Assert
            Assert.That(published.Disposition, Is.EqualTo(ShmSendDisposition.Published));
            Assert.That(published.Status, Is.EqualTo(ShmSendStatus.Ok));
            Assert.That(published.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
            Assert.That(noBuffer.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
            Assert.That(noBuffer.Status, Is.EqualTo(ShmSendStatus.NoBuffer));
            Assert.That(noBuffer.Cleanup, Is.EqualTo(ShmCleanupOutcome.Unknown));
            Assert.That(corrupt.Status, Is.EqualTo(ShmSendStatus.Corrupt));
            Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
            Assert.That(forked, Is.TypeOf<InvalidOperationException>());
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        (ShmStatus Native, ShmReceiveStatus Expected)[] statuses =
        [
            (ShmStatus.Empty, ShmReceiveStatus.Empty),
            (ShmStatus.Exhausted, ShmReceiveStatus.Exhausted),
            (ShmStatus.Removed, ShmReceiveStatus.Removed),
            (ShmStatus.Corrupt, ShmReceiveStatus.Corrupt),
            (ShmStatus.Forked, ShmReceiveStatus.Forked),
        ];

        // Act
        List<(ShmReceiveStatus Expected, ShmReceiveResult Result)> receives = [];
        foreach ((ShmStatus native, ShmReceiveStatus expected) in statuses)
        {
            receives.Add((expected, ReceiveWithStatus(channel, native)));
        }

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Invalid;
        };
        Exception? invalid = TestEnvironment.CaptureException(
            () => channel.TryReceive(0, static (_, _) => { }));

        // Assert
        foreach ((ShmReceiveStatus expected, ShmReceiveResult result) in receives)
        {
            Assert.That(result.Status, Is.EqualTo(expected));
            Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
        }
        Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
    }

    /// <summary>Verifies invalid native messages are released with cleanup reported.</summary>
    [Test]
    public void TryReceiveRejectsInvalidMessages()
    {
        // Arrange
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

            // Act
            List<(ShmStatus Release, ShmReceiveResult Result, long Baseline, long After, bool ReaderRan)> receives = [];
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
                    bool readerRan = false;
                    ShmReceiveResult result = channel.TryReceive(
                        0,
                        (_, _) => readerRan = true);
                    receives.Add((release, result, baseline, channel.RecycleFailures, readerRan));
                }
            }

            // Assert
            foreach ((ShmStatus release, ShmReceiveResult result, long baseline, long after, bool readerRan) in receives)
            {
                Assert.That(result.Status, Is.EqualTo(ShmReceiveStatus.Corrupt));
                Assert.That(
                    result.Cleanup,
                    Is.EqualTo(release == ShmStatus.Ok
                        ? ShmCleanupOutcome.Succeeded
                        : ShmCleanupOutcome.Failed));
                Assert.That(
                    after,
                    Is.EqualTo(release == ShmStatus.Ok ? baseline : baseline + 1));
                Assert.False(readerRan);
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
        // Arrange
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

            // Act
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            Exception? successfulRelease = TestEnvironment.CaptureException(
                () => channel.TryReceive(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            long afterSuccessfulRelease = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            Exception? failedRelease = TestEnvironment.CaptureException(
                () => channel.TryReceive(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            long afterFailedRelease = channel.RecycleFailures;

            // Assert
            Assert.That(successfulRelease, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterSuccessfulRelease, Is.EqualTo(baseline));
            Assert.That(failedRelease, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterFailedRelease, Is.EqualTo(baseline + 1));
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
        // Arrange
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

            // Act
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            byte[]? captured = null;
            ShmReceiveResult delivered = channel.TryReceive(
                0,
                (_, payloadBytes) => captured = payloadBytes.ToArray());
            long afterDelivered = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            ShmReceiveResult cleanupFailed = channel.TryReceive(
                delivered,
                static (_, _) => { });
            long afterCleanupFailed = channel.RecycleFailures;

            // Assert
            Assert.That(delivered.Status, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(delivered.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(captured, Is.EqualTo(payload));
            Assert.That(afterDelivered, Is.EqualTo(baseline));
            Assert.That(cleanupFailed.Status, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(cleanupFailed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(afterCleanupFailed, Is.EqualTo(baseline + 1));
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        byte[] destination = new byte[channel.SlotSize];

        // Act
        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Empty;
        };
        ShmReceiveResult empty = channel.TryReceive(destination, out int emptyLength);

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
            ShmReceiveResult ok = channel.TryReceive(destination, out int length);
            long afterOk = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = channel.TryReceive(destination, out _);
            long afterFailed = channel.RecycleFailures;

            ReceiveMessage(out Interop.ShmMessage invalid, 0, 1);
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage received) =>
            {
                received = invalid;
                return (int)ShmStatus.Ok;
            };
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            ShmReceiveResult corrupt = channel.TryReceive(destination, out _);
            long afterCorrupt = channel.RecycleFailures;

            // Assert
            Assert.That(empty.Status, Is.EqualTo(ShmReceiveStatus.Empty));
            Assert.That(emptyLength, Is.Zero);
            Assert.That(ok.Status, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(ok.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            Assert.That(length, Is.EqualTo(4));
            Assert.That(destination[..4], Is.EqualTo(new byte[] { 9, 8, 7, 6 }));
            Assert.That(afterOk, Is.EqualTo(baseline));
            Assert.That(afterFailed, Is.EqualTo(baseline + 1));
            Assert.That(corrupt.Status, Is.EqualTo(ShmReceiveStatus.Corrupt));
            Assert.That(corrupt.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(afterCorrupt, Is.EqualTo(baseline + 2));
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        (ShmStatus Native, ShmReceiveStatus Expected)[] statuses =
        [
            (ShmStatus.Empty, ShmReceiveStatus.Empty),
            (ShmStatus.Exhausted, ShmReceiveStatus.Exhausted),
            (ShmStatus.Removed, ShmReceiveStatus.Removed),
            (ShmStatus.Corrupt, ShmReceiveStatus.Corrupt),
            (ShmStatus.Forked, ShmReceiveStatus.Forked),
        ];

        // Act
        List<(ShmReceiveStatus Expected, ShmDispositionResult Result)> dispositions = [];
        foreach ((ShmStatus native, ShmReceiveStatus expected) in statuses)
        {
            int status = (int)native;
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
            {
                message = default;
                return status;
            };
            dispositions.Add(
                (expected,
                 channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Ack)));
        }

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Invalid;
        };
        Exception? invalid = TestEnvironment.CaptureException(
            () => channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Ack));

        // Assert
        foreach ((ShmReceiveStatus expected, ShmDispositionResult result) in dispositions)
        {
            Assert.That(result.Status, Is.EqualTo(expected));
            Assert.That(result.Disposition, Is.EqualTo(ShmDisposition.Ack));
            Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
        }
        Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
    }

    /// <summary>Verifies invalid disposition messages are released.</summary>
    [Test]
    public void DispositionRejectsInvalidMessage()
    {
        // Arrange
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

        // Act
        Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
        ShmDispositionResult ok = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Requeue);
        long afterOk = channel.RecycleFailures;
        Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
        ShmDispositionResult failed = channel.TryReceiveDisposition(
            0,
            static (_, _) => ShmDisposition.Requeue);
        long afterFailed = channel.RecycleFailures;

        // Assert
        Assert.That(ok.Status, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(ok.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
        Assert.That(afterOk, Is.EqualTo(baseline));
        Assert.That(failed.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
        Assert.That(failed.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
        Assert.That(afterFailed, Is.EqualTo(baseline + 1));
    }

    /// <summary>Verifies disposition reader failures release the token.</summary>
    [Test]
    public void DispositionReaderFailureReleasesToken()
    {
        // Arrange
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

            // Act
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            Exception? successfulRelease = TestEnvironment.CaptureException(
                () => channel.TryReceiveDisposition(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            long afterSuccessfulRelease = channel.RecycleFailures;
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            Exception? failedRelease = TestEnvironment.CaptureException(
                () => channel.TryReceiveDisposition(
                    0,
                    static (_, _) => throw new InvalidOperationException("reader")));
            long afterFailedRelease = channel.RecycleFailures;

            // Assert
            Assert.That(successfulRelease, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterSuccessfulRelease, Is.EqualTo(baseline));
            Assert.That(failedRelease, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterFailedRelease, Is.EqualTo(baseline + 1));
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
        // Arrange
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

            // Act
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            Interop.NativeMethods.TestHooks.ShmRequeue = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            List<(ShmDisposition Disposition, ShmDispositionResult Result)> applied = [];
            foreach (ShmDisposition disposition in new[]
            {
                ShmDisposition.Ack,
                ShmDisposition.AckAndStop,
                ShmDisposition.Requeue,
            })
            {
                applied.Add(
                    (disposition,
                     channel.TryReceiveDisposition(0, (_, _) => disposition)));
            }

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            Interop.NativeMethods.TestHooks.ShmRequeue = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            _ = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Ack);
            _ = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.AckAndStop);
            _ = channel.TryReceiveDisposition(0, static (_, _) => ShmDisposition.Requeue);
            long afterCleanupFailures = channel.RecycleFailures;

            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
            Exception? invalidWithCleanup = TestEnvironment.CaptureException(
                () => channel.TryReceiveDisposition(0, static (_, _) => (ShmDisposition)99));
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Corrupt;
            Exception? invalidWithCleanupFailure = TestEnvironment.CaptureException(
                () => channel.TryReceiveDisposition(0, static (_, _) => (ShmDisposition)99));
            long afterInvalid = channel.RecycleFailures;

            // Assert
            foreach ((ShmDisposition disposition, ShmDispositionResult result) in applied)
            {
                Assert.That(result.Status, Is.EqualTo(ShmReceiveStatus.Ok));
                Assert.That(result.Disposition, Is.EqualTo(disposition));
                Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Succeeded));
            }
            Assert.That(afterCleanupFailures, Is.EqualTo(baseline + 3));
            Assert.That(invalidWithCleanup, Is.TypeOf<InvalidOperationException>());
            Assert.That(invalidWithCleanupFailure, Is.TypeOf<InvalidOperationException>());
            Assert.That(afterInvalid, Is.EqualTo(baseline + 4));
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
        // Arrange
        (ShmStatus Native, ShmSendStatus Expected)[] sendStatuses =
        [
            (ShmStatus.NoBuffer, ShmSendStatus.NoBuffer),
            (ShmStatus.TooLarge, ShmSendStatus.TooLarge),
            (ShmStatus.Exhausted, ShmSendStatus.Exhausted),
            (ShmStatus.Removed, ShmSendStatus.Removed),
            (ShmStatus.Corrupt, ShmSendStatus.Corrupt),
            (ShmStatus.Forked, ShmSendStatus.Forked),
        ];
        (ShmStatus Native, ShmReceiveStatus Expected)[] receiveStatuses =
        [
            (ShmStatus.Empty, ShmReceiveStatus.Empty),
            (ShmStatus.Exhausted, ShmReceiveStatus.Exhausted),
            (ShmStatus.Removed, ShmReceiveStatus.Removed),
            (ShmStatus.Corrupt, ShmReceiveStatus.Corrupt),
            (ShmStatus.Forked, ShmReceiveStatus.Forked),
        ];

        // Act
        ShmCleanupOutcome cleanupOk = ShmChannel.CleanupOutcome((int)ShmStatus.Ok);
        ShmCleanupOutcome cleanupCorrupt = ShmChannel.CleanupOutcome((int)ShmStatus.Corrupt);
        List<(ShmSendStatus Expected, ShmSendStatus Actual)> mappedSends = [];
        foreach ((ShmStatus native, ShmSendStatus expected) in sendStatuses)
        {
            mappedSends.Add((expected, ShmChannel.MapSendStatus((int)native)));
        }

        List<(ShmReceiveStatus Expected, ShmReceiveStatus Actual)> mappedReceives = [];
        foreach ((ShmStatus native, ShmReceiveStatus expected) in receiveStatuses)
        {
            mappedReceives.Add((expected, ShmChannel.MapReceiveStatus((int)native)));
        }

        Exception? invalidSend = TestEnvironment.CaptureException(() => ShmChannel.MapSendStatus(99));
        Exception? invalidReceive = TestEnvironment.CaptureException(
            () => ShmChannel.MapReceiveStatus(99));

        // Assert
        Assert.That(cleanupOk, Is.EqualTo(ShmCleanupOutcome.Succeeded));
        Assert.That(cleanupCorrupt, Is.EqualTo(ShmCleanupOutcome.Failed));
        foreach ((ShmSendStatus expected, ShmSendStatus actual) in mappedSends)
        {
            Assert.That(actual, Is.EqualTo(expected));
        }
        foreach ((ShmReceiveStatus expected, ShmReceiveStatus actual) in mappedReceives)
        {
            Assert.That(actual, Is.EqualTo(expected));
        }
        Assert.That(invalidSend, Is.TypeOf<InvalidOperationException>());
        Assert.That(invalidReceive, Is.TypeOf<InvalidOperationException>());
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

    private static ShmSendResult SendWithStatus(ShmChannel channel, ShmStatus native)
    {
        Interop.NativeMethods.TestHooks.ShmSend = (_, _, _) => (int)native;
        return channel.TrySend([]);
    }

    private static ShmReceiveResult ReceiveWithStatus(ShmChannel channel, ShmStatus native)
    {
        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)native;
        };
        return channel.TryReceive(0, static (_, _) => { });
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
