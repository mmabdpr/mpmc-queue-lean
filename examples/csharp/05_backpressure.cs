// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: bounded shared-memory backpressure and explicit retirement.
//
// A four-slot channel is filled completely. The next send is rejected with
// NoBuffer instead of blocking. The messages are drained in FIFO order, the
// channel accepts work again, and then Remove marks it retired: sends and
// receives report Removed, and a final Remove after Dispose reports NotFound.
//
// Usage: bazel test //examples/csharp:05_backpressure

using System;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Text;
using Mpmc.Lean;

namespace Examples.Backpressure;

internal static class Program
{
    private const int Capacity = 4;

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static int Main()
    {
        string name = NewChannelName();
        ShmChannel? channel = null;
        try
        {
            channel = ShmChannel.Connect(
                name,
                new ShmOptions(Capacity: Capacity, SlotSize: 64, Peers: ShmPeers.SameUid));

            for (int sequence = 0; sequence < Capacity; sequence++)
            {
                byte[] payload = Encoding.UTF8.GetBytes($"job-{sequence}");
                ShmSendResult sent = channel.TrySend(payload);
                if (!sent.IsPublished)
                {
                    throw new InvalidOperationException(
                        $"slot {sequence} was rejected before the channel was full: {sent.Status}");
                }
            }

            // The channel is full. A bounded queue must report the condition
            // to the caller rather than blocking the producer.
            ShmSendResult rejected = channel.TrySend("overflow"u8);
            if (rejected.IsPublished || rejected.Status != ShmSendStatus.NoBuffer)
            {
                throw new InvalidOperationException(
                    $"a full channel should reject with NoBuffer, got " +
                    $"{rejected.Disposition}/{rejected.Status}");
            }

            byte[] buffer = new byte[channel.SlotSize];
            for (int sequence = 0; sequence < Capacity; sequence++)
            {
                RequireDelivered(channel.TryReceive(buffer, out int length), sequence);
                string payload = Encoding.UTF8.GetString(buffer, 0, length);
                if (payload != $"job-{sequence}")
                {
                    throw new InvalidDataException(
                        $"FIFO violation: expected job-{sequence}, received '{payload}'");
                }
            }

            ShmReceiveResult empty = channel.TryReceive(buffer, out _);
            if (empty.Status != ShmReceiveStatus.Empty)
            {
                throw new InvalidOperationException(
                    $"drained channel should report Empty, got {empty.Status}");
            }

            // Draining returned every slot to the free queue.
            ShmSendResult afterDrain = channel.TrySend("after-drain"u8);
            if (!afterDrain.IsPublished)
            {
                throw new InvalidOperationException(
                    $"channel did not recover capacity after draining: {afterDrain.Status}");
            }
            RequireDelivered(channel.TryReceive(buffer, out int afterDrainLength), 0);
            if (Encoding.UTF8.GetString(buffer, 0, afterDrainLength) != "after-drain")
            {
                throw new InvalidDataException("after-drain message did not round-trip");
            }

            // Remove retires the name and wakes any attached holders. Existing
            // operations fail with Removed instead of touching a dead object.
            ShmStatus retired = ShmChannel.Remove(name);
            if (retired != ShmStatus.Ok)
            {
                throw new InvalidOperationException(
                    $"removing the channel returned {retired}, expected Ok");
            }

            ShmSendResult afterRemove = channel.TrySend("late"u8);
            if (afterRemove.Status != ShmSendStatus.Removed)
            {
                throw new InvalidOperationException(
                    $"send after Remove reported {afterRemove.Status}, expected Removed");
            }

            ShmReceiveResult receiveAfterRemove = channel.TryReceive(buffer, out _);
            if (receiveAfterRemove.Status != ShmReceiveStatus.Removed)
            {
                throw new InvalidOperationException(
                    $"receive after Remove reported {receiveAfterRemove.Status}, expected Removed");
            }

            channel.Dispose();
            channel = null;

            // The name is gone; a second Remove must report that there is
            // nothing left to retire.
            ShmStatus gone = ShmChannel.Remove(name);
            if (gone != ShmStatus.NotFound)
            {
                throw new InvalidOperationException(
                    $"Remove after Dispose returned {gone}, expected NotFound");
            }

            Console.WriteLine(
                $"05_backpressure: filled {Capacity} slots, rejected overflow with NoBuffer, " +
                "drained in order, and observed Removed then NotFound during cleanup");
            return 0;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine($"05_backpressure failed: {error.Message}");
            return 1;
        }
        finally
        {
            channel?.Dispose();
            _ = ShmChannel.Remove(name);
        }
    }

    private static void RequireDelivered(ShmReceiveResult result, int sequence)
    {
        if (!result.IsDelivered)
        {
            throw new InvalidOperationException(
                $"message {sequence} was not delivered: {result.Status}");
        }
        if (result.Cleanup != ShmCleanupOutcome.Succeeded)
        {
            throw new InvalidOperationException(
                $"message {sequence} was delivered but its slot release reported " +
                $"{result.Cleanup} ({result.CleanupStatus})");
        }
    }

    private static string NewChannelName()
    {
        return $"mpmc-cs-backpressure-{Environment.ProcessId}-{Guid.NewGuid():N}";
    }
}
