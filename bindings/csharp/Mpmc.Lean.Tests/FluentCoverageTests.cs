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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        _ = Assert.Throws<ArgumentNullException>(() => channel.Consume().TryForEach(null!));
        _ = Assert.Throws<ArgumentNullException>(() => channel.Consume().ForEach(null!));
        _ = Assert.Throws<ArgumentNullException>(
            () => channel.Consume().TryForEachDisposition(null!));
        _ = Assert.Throws<ArgumentNullException>(
            () => channel.Consume().ForEachDisposition(null!));
        _ = Assert.Throws<ArgumentNullException>(
            () => channel.Consume().Take(1).TryForEachDisposition(null!));
        _ = Assert.Throws<ArgumentNullException>(
            () => channel.Consume().Take(1).ForEachDisposition(null!));
    }

    /// <summary>Verifies every terminal wrapper reaches the shared runner.</summary>
    [Test]
    public void TerminalWrappersReachTheRunner()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        ShmDrainResult blockingAction = channel.Consume()
            .AttemptBudget(1)
            .ForEach(static _ => ShmFlow.Continue);
        Assert.That(blockingAction.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));

        Assert.That(channel.TrySend("x"u8).IsPublished, Is.True);
        ShmDrainResult dispositionAction = channel.Consume()
            .Take(1)
            .TryForEachDisposition(static _ => ShmDisposition.Ack);
        Assert.That(dispositionAction.Status, Is.EqualTo(ShmDrainStatus.Completed));

        Assert.That(channel.TrySend("y"u8).IsPublished, Is.True);
        ShmDrainResult blockingDispositionAction = channel.Consume()
            .Take(1)
            .ForEachDisposition(static _ => ShmDisposition.Ack);
        Assert.That(blockingDispositionAction.Status, Is.EqualTo(ShmDrainStatus.Completed));

        Assert.That(channel.TrySend("z"u8).IsPublished, Is.True);
        ShmDrainResult stateDisposition = channel.Consume()
            .Take(1)
            .ForEachDisposition(0, static (_, _) => ShmDisposition.Ack);
        Assert.That(stateDisposition.Status, Is.EqualTo(ShmDrainStatus.Completed));

        bool directTryInvoked = false;
        Assert.That(channel.TrySend("a"u8).IsPublished, Is.True);
        ShmDrainResult directTry = channel.Consume()
            .AttemptBudget(1)
            .TryForEachDisposition(_ =>
            {
                directTryInvoked = true;
                return ShmDisposition.Ack;
            });
        Assert.That(directTryInvoked, Is.True);
        Assert.That(directTry.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));

        bool directBlockingInvoked = false;
        Assert.That(channel.TrySend("b"u8).IsPublished, Is.True);
        ShmDrainResult directBlocking = channel.Consume()
            .AttemptBudget(1)
            .ForEachDisposition(_ =>
            {
                directBlockingInvoked = true;
                return ShmDisposition.Ack;
            });
        Assert.That(directBlockingInvoked, Is.True);
        Assert.That(directBlocking.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));

        bool directStateInvoked = false;
        Assert.That(channel.TrySend("c"u8).IsPublished, Is.True);
        ShmDrainResult directState = channel.Consume()
            .AttemptBudget(1)
            .ForEachDisposition(0, (_, _) =>
            {
                directStateInvoked = true;
                return ShmDisposition.Ack;
            });
        Assert.That(directStateInvoked, Is.True);
        Assert.That(directState.Status, Is.EqualTo(ShmDrainStatus.AttemptBudget));
    }

    /// <summary>Verifies the bounded recipe builders delegate to the base recipe.</summary>
    [Test]
    public void BoundedRecipeBuildersDelegate()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using CancellationTokenSource cancellation = new();

        ShmBoundedConsume bounded = channel.Consume()
            .Take(0)
            .KeepIf(static _ => true)
            .AttemptBudget(1)
            .WithCancellation(cancellation.Token)
            .WithTimeout(TimeSpan.FromSeconds(1));

        Assert.That(
            bounded.TryForEach(static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(
            bounded.ForEach(static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(
            bounded.TryForEachDisposition(static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(
            bounded.ForEachDisposition(static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(
            bounded.TryForEachDisposition(0, static (_, _) => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.Completed));
        Assert.That(
            bounded.ForEachDisposition(0, static (_, _) => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.Completed));
    }

    /// <summary>Verifies the empty and budget observations at the top of the loop.</summary>
    [Test]
    public void EmptyAndBudgetTerminalsReturnObservations()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        Assert.That(
            channel.Consume().WithTimeout(TimeSpan.Zero).ForEach(
                static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.TimedOut));

        Assert.That(
            channel.Consume().AttemptBudget(0).ForEachDisposition(
                static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.AttemptBudget));

        Assert.That(
            channel.Consume().TryForEachDisposition(
                static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.Empty));

        Assert.That(
            channel.Consume().AttemptBudget(1).ForEachDisposition(
                static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.AttemptBudget));

        Assert.That(
            channel.Consume().AttemptBudget(1).ForEach(
                static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.AttemptBudget));

        Assert.That(
            channel.Consume().AttemptBudget(70).ForEach(
                static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.AttemptBudget));

        Assert.That(
            channel.Consume().WithTimeout(TimeSpan.FromMilliseconds(5))
                .AttemptBudget(1_000_000)
                .ForEach(static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.TimedOut));
    }

    /// <summary>Verifies cancellation and timeout checks after an empty receive.</summary>
    [Test]
    public void EmptyReceiveRechecksCancellationAndTimeout()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        using CancellationTokenSource cancellation = new();
        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
        {
            cancellation.Cancel();
            message = default;
            return (int)ShmStatus.Empty;
        };
        Assert.That(
            channel.Consume().WithCancellation(cancellation.Token).Take(1).ForEach(
                static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.Canceled));

        using CancellationTokenSource dispositionCancellation = new();
        Interop.NativeMethods.TestHooks.ShmTryRecv = (nint _, out Interop.ShmMessage message) =>
        {
            dispositionCancellation.Cancel();
            message = default;
            return (int)ShmStatus.Empty;
        };
        Assert.That(
            channel.Consume().WithCancellation(dispositionCancellation.Token)
                .Take(1)
                .ForEachDisposition(static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.Canceled));

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            Thread.Sleep(20);
            message = default;
            return (int)ShmStatus.Empty;
        };
        Assert.That(
            channel.Consume().WithTimeout(TimeSpan.FromMilliseconds(1)).Take(1).ForEach(
                static _ => ShmFlow.Continue).Status,
            Is.EqualTo(ShmDrainStatus.TimedOut));
        Assert.That(
            channel.Consume().WithTimeout(TimeSpan.FromMilliseconds(1)).Take(1)
                .ForEachDisposition(static _ => ShmDisposition.Ack).Status,
            Is.EqualTo(ShmDrainStatus.TimedOut));
    }

    /// <summary>Verifies a filtered disposition releases and continues.</summary>
    [Test]
    public void FilteredDispositionContinuesAfterRelease()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.That(channel.TrySend("filtered"u8).IsPublished, Is.True);

        ShmDrainResult result = channel.Consume()
            .KeepIf(static _ => false)
            .Take(1)
            .TryForEachDisposition(static _ => ShmDisposition.Ack);
        Assert.That(result.Status, Is.EqualTo(ShmDrainStatus.Empty));
        Assert.That(result.Receives, Is.EqualTo(1));
        Assert.That(result.Matches, Is.Zero);
        Assert.That(result.Releases, Is.EqualTo(1));
    }

    /// <summary>Verifies every fault status maps to a fluent exception.</summary>
    [Test]
    public void FaultStatusesMapToExceptions()
    {
        ShmReceiveResult received = new(
            ShmReceiveStatus.Corrupt,
            ShmCleanupOutcome.Failed,
            ShmStatus.Io);

        foreach (ShmReceiveStatus status in new[]
        {
            ShmReceiveStatus.Corrupt,
            ShmReceiveStatus.Forked,
            ShmReceiveStatus.Exhausted,
        })
        {
            Exception exception = ShmConsume.FaultForStatus(status, received, 1, 2, 3, 4, 5);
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
            ShmStatus expectedStatus = status == ShmReceiveStatus.Corrupt
                ? ShmStatus.Corrupt
                : status == ShmReceiveStatus.Forked
                    ? ShmStatus.Forked
                    : ShmStatus.Exhausted;
            Assert.That(failure.Status, Is.EqualTo(expectedStatus));
        }

        foreach (ShmReceiveStatus status in new[]
        {
            ShmReceiveStatus.None,
            ShmReceiveStatus.Ok,
            ShmReceiveStatus.Empty,
            ShmReceiveStatus.Removed,
            (ShmReceiveStatus)99,
        })
        {
            Assert.That(
                ShmConsume.FaultForStatus(status, received, 0, 0, 0, 0),
                Is.InstanceOf<InvalidOperationException>());
        }
    }

    /// <summary>Verifies fatal receive statuses throw from both runners.</summary>
    [Test]
    public void FatalReceiveStatusesThrowFromBothRunners()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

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
            _ = Assert.Throws<ShmException>(
                () => channel.Consume().Take(1).TryForEach(static _ => ShmFlow.Continue));
            _ = Assert.Throws<ShmException>(
                () => channel.Consume().Take(1).TryForEachDisposition(
                    static _ => ShmDisposition.Ack));
        }

        Interop.NativeMethods.TestHooks.ShmTryRecv = static (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)ShmStatus.Removed;
        };
        ShmDrainResult removed = channel.Consume()
            .Take(1)
            .TryForEachDisposition(static _ => ShmDisposition.Ack);
        Assert.That(removed.Status, Is.EqualTo(ShmDrainStatus.Removed));
    }

    /// <summary>Verifies cleanup failures surface the native cleanup status.</summary>
    [Test]
    public void CleanupFailuresSurfaceTheNativeStatus()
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
            Interop.NativeMethods.TestHooks.ShmRelease = static (nint _, ref Interop.ShmMessage _) =>
                (int)ShmStatus.Corrupt;

            ShmException actionFailure = Assert.Throws<ShmException>(
                () => channel.Consume().Take(1).TryForEach(static _ => ShmFlow.Continue))!;
            Assert.That(actionFailure.Status, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(actionFailure.CleanupStatus, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(actionFailure.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(actionFailure.ActionInvoked, Is.True);

            ShmException dispositionFailure = Assert.Throws<ShmException>(
                () => channel.Consume().Take(1).TryForEachDisposition(
                    static _ => ShmDisposition.Ack))!;
            Assert.That(dispositionFailure.Status, Is.EqualTo(ShmStatus.Corrupt));
            Assert.That(dispositionFailure.ActionInvoked, Is.True);
            Assert.That(dispositionFailure.Disposition, Is.EqualTo(ShmDisposition.Ack));

            ShmException filteredFailure = Assert.Throws<ShmException>(
                () => channel.Consume()
                    .KeepIf(static _ => false)
                    .Take(1)
                    .TryForEachDisposition(static _ => ShmDisposition.Ack))!;
            Assert.That(filteredFailure.ActionInvoked, Is.False);
            Assert.That(filteredFailure.Disposition, Is.Null);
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
        _ = Assert.Throws<InvalidOperationException>(
            () => default(ShmConsume).Run(static _ => ShmFlow.Continue, -1, false));
        _ = Assert.Throws<InvalidOperationException>(
            () => default(ShmConsume).RunDisposition(
                0,
                static (_, _) => ShmDisposition.Ack,
                -1,
                false));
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
