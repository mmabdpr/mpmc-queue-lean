// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: stream a 4 GiB or 8 GiB logical object through a dedicated
// shared-memory channel without materializing the object.
//
// Usage:
//   bazel run -c opt //examples/csharp:06_large_object -- \
//     --bytes 64M --chunk 4M --slots 8 --kind records
//
// The default is small for CI; pass 4G or 8G for a production-sized run.
// The wire format is documented in examples/large_object/README.md.

using System;
using System.Buffers.Binary;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using Mpmc.Lean;

namespace Examples.LargeObject;

internal static class Program
{
    private const int HeaderBytes = 64;
    private const ulong Magic = 0x4d504d434c415247;
    private const uint Version = 1;
    private const ushort KindArray = 1;
    private const ushort KindRecords = 2;
    private const ushort FlagLast = 1;
    private const ulong HashOffset = 0xcbf29ce484222325;
    private const ulong HashPrime = 0x100000001b3;
    private const ulong ValuePrime = 0x9e3779b97f4a7c15;
    private const long WaitMilliseconds = 120_000;

    private static int Main(string[] args)
    {
        ulong total = 64UL << 20;
        int chunk = 4 << 20;
        ulong slots = 2;
        ushort kind = KindRecords;
        string name = $"mpmc-cs-large-{Environment.ProcessId}-{Guid.NewGuid():N}";
        ShmChannel? channel = null;
        try
        {
            for (int i = 0; i < args.Length; i++)
            {
                switch (args[i])
                {
                    case "--bytes":
                        total = ParseSize(Next(args, ref i));
                        break;
                    case "--chunk":
                        chunk = checked((int)ParseSize(Next(args, ref i)));
                        break;
                    case "--slots":
                        slots = ulong.Parse(Next(args, ref i));
                        break;
                    case "--kind":
                        kind = Next(args, ref i) switch
                        {
                            "array" => KindArray,
                            "records" => KindRecords,
                            _ => throw new ArgumentException("invalid --kind"),
                        };
                        break;
                    case "--help":
                        Usage(Console.Out);
                        return 0;
                    default:
                        throw new ArgumentException($"unknown argument: {args[i]}");
                }
            }

            int width = kind == KindArray ? 8 : 32;
            if (total % (ulong)width != 0 || chunk % width != 0 ||
                chunk < HeaderBytes || chunk > (1 << 30) - HeaderBytes ||
                slots < 2 || slots > 1UL << 24 || (slots & (slots - 1)) != 0)
            {
                throw new ArgumentException("invalid geometry or object width");
            }
            ulong chunkCount = checked(total / (ulong)chunk +
                (total % (ulong)chunk != 0 ? 1UL : 0UL));
            if (chunkCount == 0 || chunkCount > uint.MaxValue)
            {
                throw new ArgumentException("object needs too many chunks");
            }
            int slotSize = checked(chunk + HeaderBytes);
            if (slots > (64UL << 30) / (ulong)slotSize)
            {
                throw new ArgumentException("channel geometry exceeds the mapping limit");
            }

            if (!BitConverter.IsLittleEndian)
            {
                throw new PlatformNotSupportedException(
                    "this large-object wire format requires little-endian");
            }
            ulong streamId = ((ulong)Environment.ProcessId << 32) ^
                             (ulong)DateTime.UtcNow.Ticks;
            Console.Error.WriteLine($"06_large_object: channel={name}");
            channel = ShmChannel.Connect(
                name,
                new ShmOptions((int)slots, slotSize, ShmPeers.SameUid));
            var run = new Runner(channel, total, (ulong)chunk, chunkCount, streamId, kind);
            var consumer = new Thread(run.Consume)
            {
                IsBackground = true,
                Name = "large-object-consumer",
            };
            consumer.Start();
            try
            {
                run.Produce();
            }
            catch (Exception error)
            {
                run.MarkFailed(error.Message);
            }
            consumer.Join();
            if (run.Failed)
            {
                throw new InvalidOperationException(run.ErrorMessage);
            }

            Console.WriteLine(
                $"06_large_object: kind={(kind == KindArray ? "array" : "records")} " +
                $"bytes={total} chunks={chunkCount} chunk={chunk} slots={slots} " +
                $"stream={streamId:x}");
            return 0;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine($"06_large_object failed: {error.Message}");
            return 1;
        }
        finally
        {
            if (channel is not null)
            {
                channel.Dispose();
                ShmStatus removed = ShmChannel.Remove(name);
                if (removed is not (ShmStatus.Ok or ShmStatus.NotFound))
                {
                    Console.Error.WriteLine(
                        $"warning: remove {name} failed: {removed}");
                }
            }
        }
    }

    private static string Next(string[] args, ref int index) =>
        index + 1 < args.Length ? args[++index] : throw new ArgumentException("missing value");

    private static ulong ParseSize(string text)
    {
        int split = 0;
        while (split < text.Length && char.IsAsciiDigit(text[split]))
        {
            split++;
        }
        ulong value = ulong.Parse(text[..split]);
        ulong multiplier = text[split..].ToLowerInvariant() switch
        {
            "" => 1,
            "k" or "kb" or "kib" => 1UL << 10,
            "m" or "mb" or "mib" => 1UL << 20,
            "g" or "gb" or "gib" => 1UL << 30,
            _ => throw new ArgumentException("invalid size suffix"),
        };
        return checked(value * multiplier);
    }

    private static void Usage(TextWriter output) =>
        output.WriteLine(
            "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] " +
            "[--kind array|records]\n" +
            "  defaults: --bytes 64M --chunk 4M --slots 2 --kind records\n" +
            "  suffixes: K, M, G (powers of 1024)");

    private sealed class WriteState
    {
        internal WriteState(Runner run)
        {
            Run = run;
        }

        internal Runner Run { get; }
        internal ulong Index { get; set; }
        internal ulong Offset { get; set; }
        internal ulong Payload { get; set; }
        internal ulong Hash { get; set; }
        internal ulong Checksum { get; set; }
    }

    private sealed class Runner
    {
        private readonly ShmChannel _channel;
        private readonly ulong _total;
        private readonly ulong _chunk;
        private readonly ulong _chunkCount;
        private readonly ulong _streamId;
        private readonly ushort _kind;
        private readonly object _errorLock = new();
        private string _error = string.Empty;
        private volatile bool _failed;
        private ulong _received;
        private ulong _hash = HashOffset;

        internal Runner(
            ShmChannel channel,
            ulong total,
            ulong chunk,
            ulong chunkCount,
            ulong streamId,
            ushort kind)
        {
            _channel = channel;
            _total = total;
            _chunk = chunk;
            _chunkCount = chunkCount;
            _streamId = streamId;
            _kind = kind;
        }

        internal ulong ChunkCount => _chunkCount;

        internal bool Failed => _failed;

        internal string ErrorMessage => _failed && _error.Length != 0
            ? _error
            : "consumer failed";

        internal void MarkFailed(string message)
        {
            lock (_errorLock)
            {
                if (!_failed)
                {
                    _error = message;
                    _failed = true;
                }
            }
        }

        internal void Produce()
        {
            ulong hash = HashOffset;
            var write = new WriteState(this);
            long deadline = Environment.TickCount64 + WaitMilliseconds;
            for (ulong index = 0; index < _chunkCount; index++)
            {
                if (_failed)
                {
                    throw new InvalidOperationException("consumer failed");
                }
                ulong offset = index * _chunk;
                ulong payload = Math.Min(_chunk, _total - offset);
                for (;;)
                {
                    if (_failed)
                    {
                        throw new InvalidOperationException("consumer failed");
                    }
                    write.Index = index;
                    write.Offset = offset;
                    write.Payload = payload;
                    write.Hash = hash;
                    ShmSendResult result = _channel.TrySendWith(
                        write,
                        static (state, destination) =>
                        {
                            int length = checked(HeaderBytes + (int)state.Payload);
                            if (destination.Length < length)
                            {
                                throw new InvalidOperationException("slot is too small");
                            }
                            Span<byte> payloadSpan = destination[
                                HeaderBytes..(HeaderBytes + (int)state.Payload)];
                            state.Run.FillPayload(payloadSpan, state.Offset);
                            state.Hash = Runner.HashUpdate(state.Hash, payloadSpan);
                            state.Checksum = state.Hash;
                            state.Run.WriteHeader(
                                destination[..HeaderBytes],
                                state.Offset,
                                state.Payload,
                                (uint)state.Index,
                                state.Index + 1 == state.Run.ChunkCount,
                                state.Checksum);
                            return ShmWriteDecision.Publish(length);
                        });
                    if (result.Status == ShmSendStatus.NoBuffer)
                    {
                        if (Environment.TickCount64 > deadline)
                        {
                            throw new TimeoutException("producer timed out");
                        }
                        Thread.Yield();
                        continue;
                    }
                    if (!result.IsPublished)
                    {
                        throw new InvalidOperationException(
                            $"send failed: {result.Disposition}/{result.Status}");
                    }
                    hash = write.Checksum;
                    deadline = Environment.TickCount64 + WaitMilliseconds;
                    break;
                }
            }
        }

        internal void Consume()
        {
            long deadline = Environment.TickCount64 + WaitMilliseconds;
            while (_received < _chunkCount)
            {
                if (_failed)
                {
                    return;
                }
                ShmReceiveResult result;
                try
                {
                    result = _channel.TryReceive(
                        this,
                        static (run, payload) => run.ValidateChunk(payload));
                }
                catch (Exception error)
                {
                    MarkFailed(error.Message);
                    return;
                }
                if (result.Status == ShmReceiveStatus.Empty)
                {
                    if (Environment.TickCount64 > deadline)
                    {
                        MarkFailed("consumer timed out");
                        return;
                    }
                    Thread.Yield();
                    continue;
                }
                if (!result.IsDelivered)
                {
                    MarkFailed($"receive failed: {result.Status}");
                    return;
                }
                if (result.Cleanup != ShmCleanupOutcome.Succeeded)
                {
                    MarkFailed($"release failed: {result.CleanupStatus}");
                    return;
                }
                _received++;
                deadline = Environment.TickCount64 + WaitMilliseconds;
            }
        }

        internal void WriteHeader(
            Span<byte> header,
            ulong offset,
            ulong payload,
            uint index,
            bool last,
            ulong checksum)
        {
            header.Clear();
            BinaryPrimitives.WriteUInt64LittleEndian(header, Magic);
            BinaryPrimitives.WriteUInt32LittleEndian(header[8..], Version);
            BinaryPrimitives.WriteUInt32LittleEndian(header[12..], HeaderBytes);
            BinaryPrimitives.WriteUInt64LittleEndian(header[16..], _streamId);
            BinaryPrimitives.WriteUInt64LittleEndian(header[24..], _total);
            BinaryPrimitives.WriteUInt64LittleEndian(header[32..], offset);
            BinaryPrimitives.WriteUInt32LittleEndian(header[40..], (uint)payload);
            BinaryPrimitives.WriteUInt32LittleEndian(header[44..], index);
            BinaryPrimitives.WriteUInt32LittleEndian(header[48..], (uint)_chunkCount);
            header[52] = (byte)_kind;
            header[54] = (byte)(last ? FlagLast : 0);
            BinaryPrimitives.WriteUInt64LittleEndian(header[56..], checksum);
        }

        private void ValidateChunk(ReadOnlySpan<byte> message)
        {
            if (message.Length < HeaderBytes)
            {
                throw new InvalidDataException("short chunk");
            }
            ReadOnlySpan<byte> header = message[..HeaderBytes];
            if (BinaryPrimitives.ReadUInt64LittleEndian(header) != Magic ||
                BinaryPrimitives.ReadUInt32LittleEndian(header[8..]) != Version ||
                BinaryPrimitives.ReadUInt32LittleEndian(header[12..]) != HeaderBytes ||
                BinaryPrimitives.ReadUInt64LittleEndian(header[16..]) != _streamId ||
                BinaryPrimitives.ReadUInt64LittleEndian(header[24..]) != _total ||
                BinaryPrimitives.ReadUInt32LittleEndian(header[48..]) != (uint)_chunkCount ||
                header[52] != (byte)_kind || header[53] != 0 || header[55] != 0 ||
                (header[54] & ~(byte)FlagLast) != 0)
            {
                throw new InvalidDataException("bad header");
            }
            ulong offset = BinaryPrimitives.ReadUInt64LittleEndian(header[32..]);
            ulong payload = BinaryPrimitives.ReadUInt32LittleEndian(header[40..]);
            uint index = BinaryPrimitives.ReadUInt32LittleEndian(header[44..]);
            bool last = (header[54] & (byte)FlagLast) != 0;
            ulong checksum = BinaryPrimitives.ReadUInt64LittleEndian(header[56..]);
            ulong expected = Math.Min(_chunk, _total - offset);
            if (index != _received ||
                offset != (ulong)index * _chunk ||
                offset >= _total ||
                payload != expected ||
                last != (index + 1 == _chunkCount) ||
                message.Length != checked(HeaderBytes + (int)payload))
            {
                throw new InvalidDataException("bad chunk geometry");
            }
            ReadOnlySpan<byte> body = message[HeaderBytes..];
            _hash = HashUpdate(_hash, body);
            if (_hash != checksum || !CheckPayload(body, offset))
            {
                throw new InvalidDataException("bad chunk contents");
            }
        }

        internal void FillPayload(Span<byte> data, ulong offset)
        {
            if (data.Length % 8 != 0)
            {
                throw new InvalidDataException("payload is not word-aligned");
            }
            Span<ulong> words = MemoryMarshal.Cast<byte, ulong>(data);
            if (_kind == KindArray)
            {
                for (int i = 0; i < words.Length; i++)
                {
                    ulong index = (offset + (ulong)i * 8) / 8;
                    words[i] = _streamId ^ unchecked(index * ValuePrime);
                }
            }
            else
            {
                for (int i = 0; i < words.Length; i += 4)
                {
                    ulong index = (offset + (ulong)i * 8) / 32;
                    ulong value = unchecked(index * ValuePrime);
                    words[i] = index;
                    words[i + 1] = value;
                    words[i + 2] = _streamId;
                    words[i + 3] = index ^ value;
                }
            }
        }

        private bool CheckPayload(ReadOnlySpan<byte> data, ulong offset)
        {
            if (data.Length % 8 != 0)
            {
                return false;
            }
            ReadOnlySpan<ulong> words = MemoryMarshal.Cast<byte, ulong>(data);
            if (_kind == KindArray)
            {
                for (int i = 0; i < words.Length; i++)
                {
                    ulong index = (offset + (ulong)i * 8) / 8;
                    if (words[i] != (_streamId ^ unchecked(index * ValuePrime)))
                    {
                        return false;
                    }
                }
            }
            else
            {
                for (int i = 0; i < words.Length; i += 4)
                {
                    ulong index = (offset + (ulong)i * 8) / 32;
                    ulong value = unchecked(index * ValuePrime);
                    if (words[i] != index || words[i + 1] != value ||
                        words[i + 2] != _streamId || words[i + 3] != (index ^ value))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        internal static ulong HashUpdate(ulong hash, ReadOnlySpan<byte> data)
        {
            if (data.Length % 8 != 0)
            {
                throw new InvalidDataException("payload is not word-aligned");
            }
            ReadOnlySpan<ulong> words = MemoryMarshal.Cast<byte, ulong>(data);
            foreach (ulong word in words)
            {
                hash = unchecked((hash ^ word) * HashPrime);
            }
            return hash;
        }
    }
}
