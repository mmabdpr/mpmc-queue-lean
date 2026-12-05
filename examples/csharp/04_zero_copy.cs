// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: a zero-copy frame pipeline in one process.
//
// Frames have a validated 20-byte header (magic, version, kind, sequence,
// payload length, FNV-1a checksum) plus a UTF-8 job name. The example publishes
// one frame through an explicit ReservationSession, one through TrySendWith,
// and one through a copy-in TrySend. It then receives the first through a
// ReceiveSession, the second in place with TryReceive<TState>, and the third
// through the copy-out overload. Finally it shows that a writer can cancel a
// reservation without publishing anything.
//
// Usage: bazel test //examples/csharp:04_zero_copy

using System;
using System.Buffers.Binary;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Text;
using Mpmc.Lean;

namespace Examples.ZeroCopy;

internal static class Program
{
    private const int FrameCount = 3;
    private const int SlotSize = 128;

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static int Main()
    {
        string name = NewChannelName();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(
                name,
                new ShmOptions(Capacity: 8, SlotSize: SlotSize, Peers: ShmPeers.SameUid));
            using ReservationSession reservation = channel.CreateReservationSession();
            using ReceiveSession receiver = channel.CreateReceiveSession();

            // 1. Explicit reservation: reserve a slot, write the frame into the
            // real slot memory, then publish exactly the bytes written.
            OutgoingFrame first = new(0);
            if (reservation.TryReserve() != ShmSendStatus.Ok)
            {
                throw new InvalidOperationException("frame 0: could not reserve a slot");
            }
            reservation.WithBuffer(
                first,
                static (frame, destination) =>
                {
                    frame.Length = Frame.Write(destination, frame.Sequence, frame.Payload);
                });
            RequirePublished(reservation.Publish(first.Length), 0);

            // 2. Callback writer: the channel reserves and publishes around the
            // writer, so the payload is serialized straight into slot memory.
            OutgoingFrame second = new(1);
            RequirePublished(
                channel.TrySendWith(
                    second,
                    static (frame, destination) =>
                    {
                        int length = Frame.Write(destination, frame.Sequence, frame.Payload);
                        return ShmWriteDecision.Publish(length);
                    }),
                1);

            // 3. Copy-in send for comparison: build the frame in managed memory
            // and let the channel copy it into a slot.
            byte[] thirdPayload = PayloadFor(2);
            byte[] thirdFrame = new byte[Frame.HeaderSize + thirdPayload.Length];
            _ = Frame.Write(thirdFrame, 2, thirdPayload);
            RequirePublished(channel.TrySend(thirdFrame), 2);

            // 1. Explicit receive session: hold the slot, validate it in place,
            // then release it.
            if (receiver.TryReceive() != ShmReceiveStatus.Ok)
            {
                throw new InvalidOperationException("frame 0: could not receive a message");
            }
            if (receiver.PayloadLength < Frame.HeaderSize)
            {
                throw new InvalidDataException(
                    $"frame 0: payload is only {receiver.PayloadLength} bytes");
            }
            receiver.WithPayload(
                0,
                static (expected, payload) => Frame.Validate(payload, expected));
            RequireReleased(receiver.Release(), 0);

            // 2. Zero-copy callback receive: the reader sees the published slot
            // bytes directly and the slot is released when it returns.
            RequireReleased(
                channel.TryReceive(
                    1,
                    static (expected, payload) => Frame.Validate(payload, expected)),
                1);

            // 3. Copy-out receive: copy into a caller-owned buffer, then
            // validate the private copy.
            byte[] copy = new byte[channel.SlotSize];
            ShmReceiveResult copyOut = channel.TryReceive(copy, out int copiedLength);
            RequireReleased(copyOut, 2);
            Frame.Validate(copy.AsSpan(0, copiedLength), 2);

            // 4. Cancellation: a writer may reserve, inspect the slot, and
            // decide not to publish. Nothing reaches a consumer.
            ShmSendResult canceled = channel.TrySendWith(
                0,
                static (_, _) => ShmWriteDecision.Cancel);
            if (!canceled.IsCanceled)
            {
                throw new InvalidOperationException(
                    $"cancel path reported {canceled.Disposition}/{canceled.Status}");
            }

            byte[] empty = new byte[channel.SlotSize];
            ShmReceiveResult afterCancel = channel.TryReceive(empty, out _);
            if (afterCancel.Status != ShmReceiveStatus.Empty)
            {
                throw new InvalidOperationException(
                    $"cancelled reservation left a message behind: {afterCancel.Status}");
            }

            Console.WriteLine(
                $"04_zero_copy: published {FrameCount} validated frames into {SlotSize}-byte slots, " +
                "received two in place, drained one by copy-out, and canceled one reservation");
            return 0;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine($"04_zero_copy failed: {error.Message}");
            return 1;
        }
        finally
        {
            ShmStatus removed = ShmChannel.Remove(name);
            if (removed is not (ShmStatus.Ok or ShmStatus.NotFound))
            {
                Console.Error.WriteLine(
                    $"warning: could not remove channel '{name}': {removed}");
            }
        }
    }

    private static void RequirePublished(ShmSendResult result, int sequence)
    {
        if (!result.IsPublished)
        {
            throw new InvalidOperationException(
                $"frame {sequence} was not published: disposition={result.Disposition}, " +
                $"status={result.Status}");
        }
    }

    private static void RequireReleased(ShmReceiveResult result, int sequence)
    {
        if (!result.IsDelivered)
        {
            throw new InvalidOperationException(
                $"frame {sequence} was not delivered: {result.Status}");
        }
        if (result.Cleanup != ShmCleanupOutcome.Succeeded)
        {
            throw new InvalidOperationException(
                $"frame {sequence} was delivered but releasing its slot reported " +
                $"{result.Cleanup} ({result.CleanupStatus})");
        }
    }

    private static byte[] PayloadFor(int sequence)
    {
        return Encoding.UTF8.GetBytes($"job-{sequence:D4}");
    }

    private static string NewChannelName()
    {
        return $"mpmc-cs-zerocopy-{Environment.ProcessId}-{Guid.NewGuid():N}";
    }

    private sealed class OutgoingFrame(int sequence)
    {
        public int Sequence { get; } = sequence;

        public byte[] Payload { get; } = PayloadFor(sequence);

        public int Length { get; set; }
    }

    private static class Frame
    {
        internal const int HeaderSize = 20;
        internal const uint Magic = 0x434D504D; // "MPMC" in little-endian order
        internal const ushort Version = 1;

        internal static int Write(
            Span<byte> destination,
            int sequence,
            ReadOnlySpan<byte> payload)
        {
            int total = HeaderSize + payload.Length;
            if (destination.Length < total)
            {
                throw new ArgumentException(
                    $"frame needs {total} bytes but the slot holds {destination.Length}",
                    nameof(destination));
            }

            BinaryPrimitives.WriteUInt32LittleEndian(destination, Magic);
            BinaryPrimitives.WriteUInt16LittleEndian(destination[4..], Version);
            BinaryPrimitives.WriteUInt16LittleEndian(destination[6..], 1); // data frame
            BinaryPrimitives.WriteInt32LittleEndian(destination[8..], sequence);
            BinaryPrimitives.WriteInt32LittleEndian(destination[12..], payload.Length);
            BinaryPrimitives.WriteUInt32LittleEndian(destination[16..], Checksum(payload));
            payload.CopyTo(destination[HeaderSize..]);
            return total;
        }

        internal static void Validate(ReadOnlySpan<byte> frame, int expectedSequence)
        {
            if (frame.Length < HeaderSize)
            {
                throw new InvalidDataException(
                    $"frame is {frame.Length} bytes, shorter than its {HeaderSize}-byte header");
            }

            uint magic = BinaryPrimitives.ReadUInt32LittleEndian(frame);
            if (magic != Magic)
            {
                throw new InvalidDataException($"bad frame magic 0x{magic:X8}");
            }

            ushort version = BinaryPrimitives.ReadUInt16LittleEndian(frame[4..]);
            if (version != Version)
            {
                throw new InvalidDataException(
                    $"unsupported frame version {version}, expected {Version}");
            }

            ushort kind = BinaryPrimitives.ReadUInt16LittleEndian(frame[6..]);
            if (kind != 1)
            {
                throw new InvalidDataException($"expected a data frame, got kind {kind}");
            }

            int sequence = BinaryPrimitives.ReadInt32LittleEndian(frame[8..]);
            if (sequence != expectedSequence)
            {
                throw new InvalidDataException(
                    $"expected frame sequence {expectedSequence}, got {sequence}");
            }

            int payloadLength = BinaryPrimitives.ReadInt32LittleEndian(frame[12..]);
            if (payloadLength < 0 || payloadLength != frame.Length - HeaderSize)
            {
                throw new InvalidDataException(
                    $"frame declares {payloadLength} payload bytes but carries " +
                    $"{frame.Length - HeaderSize}");
            }

            ReadOnlySpan<byte> payload = frame[HeaderSize..];
            uint checksum = BinaryPrimitives.ReadUInt32LittleEndian(frame[16..]);
            uint actual = Checksum(payload);
            if (checksum != actual)
            {
                throw new InvalidDataException(
                    $"frame checksum 0x{checksum:X8} does not match 0x{actual:X8}");
            }
        }

        private static uint Checksum(ReadOnlySpan<byte> payload)
        {
            uint hash = 2_166_136_261u;
            foreach (byte value in payload)
            {
                unchecked
                {
                    hash = (hash ^ value) * 16_777_619u;
                }
            }
            return hash;
        }
    }
}
