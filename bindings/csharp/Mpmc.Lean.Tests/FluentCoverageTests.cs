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

/// <summary>Exercises fluent terminal wrappers, empty waits, faults, and bounded recipes.</summary>
/// <remarks>
/// The fault-injection tests reprogram the native hooks between runners. They
/// configure the hook and run the operation in the Act phase, then assert the
/// collected outcomes at the end; this is the documented fault-injection
/// exception to a single setup block.
/// </remarks>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class FluentCoverageTests
{
    private static ShmOptions Options(int slots = 8, int slotSize = 64)
    {
        return new(slots, slotSize, ShmPeers.SameUid);
    }

    /// <summary>Verifies null actions are rejected by every terminal shape.</summary>
    [Test]
    public void TerminalsRejectNullActions()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        Exception? tryForEach = TestEnvironment.CaptureException(
            () => channel.Consume().TryForEach(null!));
        Exception? forEach = TestEnvironment.CaptureException(
            () => channel.Consume().ForEach(null!));
        Exception? tryForEachDisposition = TestEnvironment.CaptureException(
            () => channel.Consume().TryForEachDisposition(null!));
        Exception? forEachDisposition = TestEnvironment.CaptureException(
            () => channel.Consume().ForEachDisposition(null!));
        Exception? takenTryForEachDisposition = TestEnvironment.CaptureException(
            () => channel.Consume().Take(1).TryForEachDisposition(null!));
        Exception? takenForEachDisposition = TestEnvironment.CaptureException(
            () => channel.Consume().Take(1).ForEachDisposition(null!));

        // Assert
        Assert.That(tryForEach, Is.TypeOf<ArgumentNullException>());
        Assert.That(forEach, Is.TypeOf<ArgumentNullException>());
        Assert.That(tryForEachDisposition, Is.TypeOf<ArgumentNullException>());
        Assert.That(forEachDisposition, Is.TypeOf<ArgumentNullException>());
        Assert.That(takenTryForEachDisposition, Is.TypeOf<ArgumentNullException>());
        Assert.That(takenForEachDisposition, Is.TypeOf<ArgumentNullException>());
    }

    /// <summary>Verifies every terminal wrapper reaches the shared runner.</summary>
    [Test]
    public void TerminalWrappersReachTheRunner()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        bool directTryInvoked = false;
        bool directBlockingInvoked = false;
        bool directStateInvoked = false;

        // Act
        ShmDrainResult blockingAction = channel.Consume()
            .AttemptBudget(1)
            .ForEach(static _ => ShmFlow.Continue);
        bool sentX = channel.TrySend("x"u8).IsPublished;
        ShmDrainResult dispositionAction = channel.Consume()
            .Take(1)
            .TryForEachDisposition(static _ => ShmDisposition.Ack);
        bool sentY = channel.TrySend("y"u8).IsPublished;
        ShmDrainResult blockingDispositionAction = channel.Consume()
            .Take(1)
            .ForEachDisposition(static _ => ShmDisposition.Ack);
        bool sentZ = channel.TrySend("z"u8).IsPublished;
        ShmDrainResult stateDisposition = channel.Consume()
            .Take(1)
            .ForEachDisposition(0, static (_, _) => ShmDisposition.Ack);
        bool sentA = channel.TrySend("a"u8).IsPublished;
        ShmDrainResult directTry = channel.Consume()
            .AttemptBudget(1)
            .TryForEachDisposition(_ =>
            {
                directTryInvoked = true;
                return ShmDisposition.Ack;
            });
        bool sentB = channel.TrySend("b"u8).IsPublished;
        ShmDrainResult directBlocking = channel.Consume()
            .AttemptBudget(1)
            .ForEachDisposition(_ =>
            {
                directBlockingInvoked = true;
                return ShmDisposition.Ack;
            });
        bool sentC = channel.TrySend("c"u8).IsPublished;
        ShmDrainResult directState = channel.Consume()
            .AttemptBudget(1)
            .ForEachDisposition(0, (_, _) =>
            {
                directStateInvoked = true;
                return ShmDisposition.Ack;
            });

        // Assert
        Assert.That(blockingAction.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(sentX, Is.True);
        Assert.That(dispositionAction.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(sentY, Is.True);
        Assert.That(blockingDispositionAction.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(sentZ, Is.True);
        Assert.That(stateDisposition.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(sentA, Is.True);
        Assert.That(directTryInvoked, Is.True);
        Assert.That(directTry.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(sentB, Is.True);
        Assert.That(directBlockingInvoked, Is.True);
        Assert.That(directBlocking.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(sentC, Is.True);
        Assert.That(directStateInvoked, Is.True);
        Assert.That(directState.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
    }

    /// <summary>Verifies the bounded recipe builders delegate to the base recipe.</summary>
    [Test]
    public void BoundedRecipeBuildersDelegate()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using CancellationTokenSource cancellation = new();

        // Act
        ShmBoundedConsume bounded = channel.Consume()
            .Take(0)
            .KeepIf(static _ => true)
            .AttemptBudget(1)
            .WithCancellation(cancellation.Token)
            .WithTimeout(TimeSpan.FromSeconds(1));
        ShmDrainResult tryForEach =
            bounded.TryForEach(static _ => ShmFlow.Continue);
        ShmDrainResult forEach =
            bounded.ForEach(static _ => ShmFlow.Continue);
        ShmDrainResult tryForEachDisposition =
            bounded.TryForEachDisposition(static _ => ShmDisposition.Ack);
        ShmDrainResult forEachDisposition =
            bounded.ForEachDisposition(static _ => ShmDisposition.Ack);
        ShmDrainResult stateTryForEachDisposition =
            bounded.TryForEachDisposition(0, static (_, _) => ShmDisposition.Ack);
        ShmDrainResult stateForEachDisposition =
            bounded.ForEachDisposition(0, static (_, _) => ShmDisposition.Ack);

        // Assert
        Assert.That(tryForEach.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(forEach.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(tryForEachDisposition.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(forEachDisposition.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(stateTryForEachDisposition.Status, Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(stateForEachDisposition.Status, Is.EqualTo(ShmDrainStatus.Completed));
    }

    /// <summary>Verifies the empty and budget observations at the top of the loop.</summary>
    [Test]
    public void EmptyAndBudgetTerminalsReturnObservations()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        ShmDrainResult timedOut = channel.Consume().WithTimeout(TimeSpan.Zero).ForEach(
            static _ => ShmFlow.Continue);
        ShmDrainResult zeroBudgetDisposition = channel.Consume().AttemptBudget(0).ForEachDisposition(
            static _ => ShmDisposition.Ack);
        ShmDrainResult emptyDisposition = channel.Consume().TryForEachDisposition(
            static _ => ShmDisposition.Ack);
        ShmDrainResult oneBudgetDisposition = channel.Consume().AttemptBudget(1).ForEachDisposition(
            static _ => ShmDisposition.Ack);
        ShmDrainResult oneBudgetFlow = channel.Consume().AttemptBudget(1).ForEach(
            static _ => ShmFlow.Continue);
        ShmDrainResult seventyBudgetFlow = channel.Consume().AttemptBudget(70).ForEach(
            static _ => ShmFlow.Continue);
        ShmDrainResult shortTimeoutFlow = channel.Consume()
            .WithTimeout(TimeSpan.FromMilliseconds(5))
            .AttemptBudget(1_000_000)
            .ForEach(static _ => ShmFlow.Continue);

        // Assert
        Assert.That(timedOut.Status, Is.EqualTo(ShmDrainStatus.TimedOut));
        Assert.That(zeroBudgetDisposition.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(emptyDisposition.Status, Is.EqualTo(ShmDrainStatus.Empty));
        Assert.That(oneBudgetDisposition.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(oneBudgetFlow.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(seventyBudgetFlow.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
        Assert.That(shortTimeoutFlow.Status, Is.EqualTo(ShmDrainStatus.TimedOut));
    }

    /// <summary>Verifies cancellation and timeout checks after an empty receive.</summary>
    [Test]
    public void EmptyReceiveRechecksCancellationAndTimeout()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        using CancellationTokenSource cancellation = new();
        using CancellationTokenSource dispositionCancellation = new();

        // Act
        // Fault injection: each runner needs its own hook behavior.
        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
        {
            cancellation.Cancel();
            message = default;
            return (int)ShmStatus.Empty;
        };
        ShmDrainResult canceledFlow = channel.Consume()
            .WithCancellation(cancellation.Token)
            .Take(1)
            .ForEach(static _ => ShmFlow.Continue);

        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
        {
            dispositionCancellation.Cancel();
            message = default;
            return (int)ShmStatus.Empty;
        };
        ShmDrainResult canceledDisposition = channel.Consume()
            .WithCancellation(dispositionCancellation.Token)
            .Take(1)
            .ForEachDisposition(static _ => ShmDisposition.Ack);

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            Thread.Sleep(20);
            message = default;
            return (int)ShmStatus.Empty;
        };
        ShmDrainResult timedOutFlow = channel.Consume()
            .WithTimeout(TimeSpan.FromMilliseconds(1))
            .Take(1)
            .ForEach(static _ => ShmFlow.Continue);
        ShmDrainResult timedOutDisposition = channel.Consume()
            .WithTimeout(TimeSpan.FromMilliseconds(1))
            .Take(1)
            .ForEachDisposition(static _ => ShmDisposition.Ack);

        // Assert
        Assert.That(canceledFlow.Status, Is.EqualTo(ShmDrainStatus.Canceled));
        Assert.That(canceledDisposition.Status, Is.EqualTo(ShmDrainStatus.Canceled));
        Assert.That(timedOutFlow.Status, Is.EqualTo(ShmDrainStatus.TimedOut));
        Assert.That(timedOutDisposition.Status, Is.EqualTo(ShmDrainStatus.TimedOut));
    }

    /// <summary>Verifies a filtered disposition releases and continues.</summary>
    [Test]
    public void FilteredDispositionContinuesAfterRelease()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        bool sent = channel.TrySend("filtered"u8).IsPublished;
        ShmDrainResult result = channel.Consume()
            .KeepIf(static _ => false)
            .Take(1)
            .TryForEachDisposition(static _ => ShmDisposition.Ack);

        // Assert
        Assert.That(sent, Is.True);
        Assert.That(result.Status, Is.EqualTo(ShmDrainStatus.Empty));
        Assert.That(result.Receives, Is.EqualTo(1));
        Assert.That(result.Matches, Is.Zero);
        Assert.That(result.Releases, Is.EqualTo(1));
    }

    /// <summary>Verifies every fault status maps to a fluent exception.</summary>
    [Test]
    public void FaultStatusesMapToExceptions()
    {
        // Arrange
        ShmReceiveResult received = new(
            ShmReceiveStatus.Corrupt,
            ShmCleanupOutcome.Failed,
            ShmStatus.Io);

        // Act
        List<(ShmReceiveStatus Status, Exception Failure)> faults = [];
        foreach (ShmReceiveStatus status in new[]
        {
            ShmReceiveStatus.Corrupt,
            ShmReceiveStatus.Forked,
            ShmReceiveStatus.Exhausted,
        })
        {
            faults.Add(
                (status, ShmConsume.FaultForStatus(status, received, 1, 2, 3, 4, 5)));
        }

        List<(ShmReceiveStatus Status, Exception Failure)> nonFaults = [];
        foreach (ShmReceiveStatus status in new[]
        {
            ShmReceiveStatus.None,
            ShmReceiveStatus.Ok,
            ShmReceiveStatus.Empty,
            ShmReceiveStatus.Removed,
            (ShmReceiveStatus)99,
        })
        {
            nonFaults.Add(
                (status, ShmConsume.FaultForStatus(status, received, 0, 0, 0, 0)));
        }

        // Assert
        foreach ((ShmReceiveStatus status, Exception exception) in faults)
        {
            ShmStatus expectedStatus = status == ShmReceiveStatus.Corrupt
                ? ShmStatus.Corrupt
                : status == ShmReceiveStatus.Forked
                    ? ShmStatus.Forked
                    : ShmStatus.Exhausted;
            ShmException failure = exception as ShmException
                ?? throw new AssertionException($"expected ShmException for {status}");
            Assert.That(failure.Attempts, Is.EqualTo(1));
            Assert.That(failure.Receives, Is.EqualTo(2));
            Assert.That(failure.Matches, Is.EqualTo(3));
            Assert.That(failure.Releases, Is.EqualTo(4));
            Assert.That(failure.Requeues, Is.EqualTo(5));
            Assert.That(failure.ReceiveStatus, Is.EqualTo(ShmReceiveStatus.Corrupt));
            Assert.That(failure.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(failure.CleanupStatus, Is.EqualTo(ShmStatus.Io));
            Assert.That(failure.Status, Is.EqualTo(expectedStatus));
        }

        foreach ((ShmReceiveStatus _, Exception exception) in nonFaults)
        {
            Assert.That(exception, Is.InstanceOf<InvalidOperationException>());
        }
    }

    /// <summary>Verifies fatal receive statuses throw from both runners.</summary>
    [Test]
    public void FatalReceiveStatusesThrowFromBothRunners()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        // Act
        // Fault injection: the native hook changes for each status.
        List<Exception?> flowFailures = [];
        List<Exception?> dispositionFailures = [];
        foreach (ShmStatus status in new[]
        {
            ShmStatus.Corrupt,
            ShmStatus.Forked,
            ShmStatus.Exhausted,
        })
        {
            Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
            {
                message = default;
                return (int)status;
            };
            flowFailures.Add(TestEnvironment.CaptureException(
                () => channel.Consume().Take(1).TryForEach(static _ => ShmFlow.Continue)));
            dispositionFailures.Add(TestEnvironment.CaptureException(
                () => channel.Consume().Take(1).TryForEachDisposition(
                    static _ => ShmDisposition.Ack)));
        }

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Removed;
        };
        ShmDrainResult removed = channel.Consume()
            .Take(1)
            .TryForEachDisposition(static _ => ShmDisposition.Ack);

        // Assert
        foreach (Exception? failure in flowFailures)
        {
            Assert.That(failure, Is.TypeOf<ShmException>());
        }
        foreach (Exception? failure in dispositionFailures)
        {
            Assert.That(failure, Is.TypeOf<ShmException>());
        }
        Assert.That(removed.Status, Is.EqualTo(ShmDrainStatus.Removed));
    }

    /// <summary>Verifies cleanup failures surface the native cleanup status.</summary>
    [Test]
    public void CleanupFailuresSurfaceTheNativeStatus()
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
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) =>
                (int)ShmStatus.Corrupt;

            // Act
            Exception? actionFailure = TestEnvironment.CaptureException(
                () => channel.Consume().Take(1).TryForEach(static _ => ShmFlow.Continue));
            Exception? dispositionFailure = TestEnvironment.CaptureException(
                () => channel.Consume().Take(1).TryForEachDisposition(
                    static _ => ShmDisposition.Ack));
            Exception? filteredFailure = TestEnvironment.CaptureException(
                () => channel.Consume()
                    .KeepIf(static _ => false)
                    .Take(1)
                    .TryForEachDisposition(static _ => ShmDisposition.Ack));

            // Assert
            ShmException actionException = actionFailure as ShmException
                ?? throw new AssertionException("expected ShmException for the action runner");
            ShmException dispositionException = dispositionFailure as ShmException
                ?? throw new AssertionException("expected ShmException for the disposition runner");
            ShmException filteredException = filteredFailure as ShmException
                ?? throw new AssertionException("expected ShmException for the filtered runner");
            Assert.That(actionFailure, Is.TypeOf<ShmException>());
            Assert.That(actionException.Status, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(actionException.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(actionException.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(actionException.ActionInvoked, Is.True);
            Assert.That(dispositionFailure, Is.TypeOf<ShmException>());
            Assert.That(dispositionException.Status, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(dispositionException.ActionInvoked, Is.True);
            Assert.That(dispositionException.Disposition, Is.EqualTo(ShmDisposition.Ack));
            Assert.That(filteredFailure, Is.TypeOf<ShmException>());
            Assert.That(filteredException.ActionInvoked, Is.False);
            Assert.That(filteredException.Disposition, Is.Null);
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>Verifies a default recipe has no channel in both runners.</summary>
    [Test]
    public void DefaultRecipeRejectsBothRunners()
    {
        // Act
        Exception? flowFailure = TestEnvironment.CaptureException(
            () => default(ShmConsume).Run(static _ => ShmFlow.Continue, -1, false));
        Exception? dispositionFailure = TestEnvironment.CaptureException(
            () => default(ShmConsume).RunDisposition(
                0,
                static (_, _) => ShmDisposition.Ack,
                -1,
                false));

        // Assert
        Assert.That(flowFailure, Is.TypeOf<InvalidOperationException>());
        Assert.That(dispositionFailure, Is.TypeOf<InvalidOperationException>());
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
