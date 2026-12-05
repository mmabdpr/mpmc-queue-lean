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
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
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
    private const ushort KindDocument = 3;
    private const ushort FlagLast = 1;
    private const ulong HashOffset = 0xcbf29ce484222325;
    private const ulong HashPrime = 0x100000001b3;
    private const ulong ValuePrime = 0x9e3779b97f4a7c15;
    private const long WaitMilliseconds = 120_000;
    private const int DocumentBytes = 4096;
    private const ulong DocumentMagic = 0x31434f44434d504d;
    private const ulong ByteHashOffset = 0x84222325cbf29ce4;

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static int Main(string[] args)
    {
        if (!DocumentConformance())
        {
            Console.Error.WriteLine("06_large_object: document conformance failed");
            return 1;
        }
        ulong total = 64UL << 20;
        int chunk = 4 << 20;
        ulong slots = 2;
        ushort kind = KindDocument;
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
                        slots = ulong.Parse(
                            Next(args, ref i), CultureInfo.InvariantCulture);
                        break;
                    case "--kind":
                        kind = Next(args, ref i) switch
                        {
                            "array" => KindArray,
                            "records" => KindRecords,
                            "document" => KindDocument,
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

            int width = kind == KindArray ? 8 : (kind == KindRecords ? 32 : 1);
            if ((width > 1 && (total % (ulong)width != 0 || chunk % width != 0)) ||
                chunk == 0 || chunk > (1 << 30) - HeaderBytes ||
                slots < 2 || slots > 1UL << 24 || (slots & (slots - 1)) != 0)
            {
                throw new ArgumentException("invalid geometry or object width");
            }
            ulong chunkCount = checked((total / (ulong)chunk) +
                (total % (ulong)chunk != 0 ? 1UL : 0UL));
            if (chunkCount is 0 or > uint.MaxValue)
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
                new((int)slots, slotSize, ShmPeers.SameUid));
            Runner run = new(channel, total, (ulong)chunk, chunkCount, streamId, kind);
            Thread consumer = new(run.Consume)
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
                $"06_large_object: kind={(kind == KindArray ? "array" : kind == KindRecords ? "records" : "document")} " +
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

    private static string Next(string[] args, ref int index)
    {
        return index + 1 < args.Length ? args[++index] : throw new ArgumentException("missing value");
    }

    private static ulong ParseSize(string text)
    {
        int split = 0;
        while (split < text.Length && char.IsAsciiDigit(text[split]))
        {
            split++;
        }
        ulong value = ulong.Parse(text[..split], CultureInfo.InvariantCulture);
        ulong multiplier = text[split..].ToUpperInvariant() switch
        {
            "" => 1,
            "K" or "KB" or "KIB" => 1UL << 10,
            "M" or "MB" or "MIB" => 1UL << 20,
            "G" or "GB" or "GIB" => 1UL << 30,
            _ => throw new ArgumentException("invalid size suffix"),
        };
        return checked(value * multiplier);
    }

    private static void Usage(TextWriter output)
    {
        output.WriteLine(
            "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] " +
            "[--kind array|records|document]\n" +
            "  defaults: --bytes 64M --chunk 4M --slots 2 --kind document\n" +
            "  suffixes: K, M, G (powers of 1024)");
    }

    private static void DocumentFill(Span<byte> output, ulong streamId, ulong record)
    {
        output.Clear();
        ulong stringLength = 32 + (record % 193);
        ulong mapCount = 8 + (record % 25);
        ulong treeNodes = 8UL << (int)(record % 3);
        ulong edgeCount = 16 + (record % 49);
        BinaryPrimitives.WriteUInt64LittleEndian(output, DocumentMagic);
        BinaryPrimitives.WriteUInt64LittleEndian(output[8..], record);
        BinaryPrimitives.WriteUInt64LittleEndian(output[16..], streamId);
        BinaryPrimitives.WriteUInt32LittleEndian(output[24..], DocumentBytes);
        BinaryPrimitives.WriteUInt32LittleEndian(output[28..], 0x1f);
        BinaryPrimitives.WriteUInt32LittleEndian(output[32..], (uint)stringLength);
        BinaryPrimitives.WriteUInt32LittleEndian(output[36..], (uint)mapCount);
        BinaryPrimitives.WriteUInt32LittleEndian(output[40..], (uint)treeNodes);
        BinaryPrimitives.WriteUInt32LittleEndian(output[44..], (uint)edgeCount);
        BinaryPrimitives.WriteUInt32LittleEndian(output[48..], 1);
        BinaryPrimitives.WriteUInt32LittleEndian(output[52..], 0);
        BinaryPrimitives.WriteUInt64LittleEndian(output[56..], 0);
        for (ulong j = 0; j < stringLength; j++)
        {
            ulong value = (streamId >> (int)(j % 8 * 8)) & 0xff;
            ulong mixed = unchecked((record * 37) + (j * 11) + value) % 95;
            output[64 + (int)j] = (byte)(0x20 + mixed);
        }
        for (ulong k = 0; k < mapCount; k++)
        {
            ulong key = unchecked(record * ValuePrime) ^ unchecked(k * HashPrime);
            ulong value = key ^ unchecked(streamId + k);
            BinaryPrimitives.WriteUInt64LittleEndian(output[(320 + ((int)k * 16))..], key);
            BinaryPrimitives.WriteUInt64LittleEndian(output[(320 + ((int)k * 16) + 8)..], value);
        }
        for (ulong n = 0; n < treeNodes; n++)
        {
            ulong parent = n == 0 ? ulong.MaxValue : (n - 1) / 2;
            ulong value = unchecked((record * ValuePrime) + n);
            ulong childMask = 0;
            if ((2 * n) + 1 < treeNodes)
            {
                childMask |= 1;
            }
            if ((2 * n) + 2 < treeNodes)
            {
                childMask |= 2;
            }
            BinaryPrimitives.WriteUInt64LittleEndian(output[(832 + ((int)n * 24))..], parent);
            BinaryPrimitives.WriteUInt64LittleEndian(output[(832 + ((int)n * 24) + 8)..], value);
            BinaryPrimitives.WriteUInt64LittleEndian(output[(832 + ((int)n * 24) + 16)..], childMask);
        }
        ulong mask = treeNodes - 1;
        for (ulong e = 0; e < edgeCount; e++)
        {
            ulong source = unchecked(record + (e * 7)) & mask;
            ulong target = unchecked(record + (e * 13) + 1) & mask;
            ulong weight = streamId ^ unchecked(record * ValuePrime) ^ e;
            BinaryPrimitives.WriteUInt64LittleEndian(output[(1600 + ((int)e * 24))..], source);
            BinaryPrimitives.WriteUInt64LittleEndian(output[(1600 + ((int)e * 24) + 8)..], target);
            BinaryPrimitives.WriteUInt64LittleEndian(output[(1600 + ((int)e * 24) + 16)..], weight);
        }
        for (int i = 0; i < 960; i++)
        {
            output[3136 + i] = unchecked((byte)(0x5a + (record * 31) + ((ulong)i * 17)));
        }
    }

    private static void DocumentFillRange(Span<byte> data, ulong offset, ulong streamId)
    {
        Span<byte> scratch = stackalloc byte[DocumentBytes];
        int done = 0;
        while (done < data.Length)
        {
            ulong global = offset + (ulong)done;
            ulong record = global / DocumentBytes;
            int within = (int)(global % DocumentBytes);
            int take = Math.Min(data.Length - done, DocumentBytes - within);
            DocumentFill(scratch, streamId, record);
            scratch.Slice(within, take).CopyTo(data.Slice(done, take));
            done += take;
        }
    }

    private static bool DocumentCheckRange(ReadOnlySpan<byte> data, ulong offset, ulong streamId)
    {
        Span<byte> scratch = stackalloc byte[DocumentBytes];
        int done = 0;
        while (done < data.Length)
        {
            ulong global = offset + (ulong)done;
            ulong record = global / DocumentBytes;
            int within = (int)(global % DocumentBytes);
            int take = Math.Min(data.Length - done, DocumentBytes - within);
            DocumentFill(scratch, streamId, record);
            if (!scratch.Slice(within, take).SequenceEqual(data.Slice(done, take)))
            {
                return false;
            }
            done += take;
        }
        return true;
    }

    private static ulong HashByte(ulong hash, ReadOnlySpan<byte> data)
    {
        foreach (byte value in data)
        {
            hash = unchecked((hash ^ value) * HashPrime);
        }
        return hash;
    }

    private static bool DocumentConformance()
    {
        (ulong Stream, ulong Record, int Begin, int Length, ulong Offset, bool Global)[] cases =
        [
            (0x0123456789abcdef, 0, 0, DocumentBytes, 0, false),
            (0x0123456789abcdef, 1, 0, DocumentBytes, 0, false),
            (0x0123456789abcdef, 2, 0, DocumentBytes, 0, false),
            (0x0123456789abcdef, (1UL << 32) + 3, 0, DocumentBytes, 0, false),
            (0xfedcba9876543210, ulong.MaxValue, 0, DocumentBytes, 0, false),
            (0x0123456789abcdef, 709274, 0, DocumentBytes, 0, false),
            (0xfffffffffffffffd, 0, 0, DocumentBytes, 0, false),
            (0x0123456789abcdef, 1, 1000, 1000, 0, false),
            (0x0123456789abcdef, 2, 0, 32, 0, false),
            (0xfedcba9876543210, 3, 0, 13, 0, false),
            (0x0123456789abcdef, 0, 0, 5000, 4_294_996_091, true),
        ];
        byte[] record = new byte[DocumentBytes];
        byte[] slice = new byte[5000];
        ulong wire = HashOffset;
        ulong byteHash = ByteHashOffset;
        foreach ((ulong Stream, ulong Record, int Begin, int Length, ulong Offset, bool Global) test in cases)
        {
            ReadOnlySpan<byte> data;
            if (test.Global)
            {
                DocumentFillRange(slice.AsSpan(0, test.Length), test.Offset, test.Stream);
                data = slice.AsSpan(0, test.Length);
            }
            else
            {
                DocumentFill(record, test.Stream, test.Record);
                data = record.AsSpan(test.Begin, test.Length);
            }
            wire = Runner.HashUpdate(wire, data);
            byteHash = HashByte(byteHash, data);
        }
        byte[] first = new byte[DocumentBytes];
        DocumentFill(first, 0x0123456789abcdef, 0);
        ulong chunked = Runner.HashUpdate(HashOffset, first.AsSpan(0, 13));
        chunked = Runner.HashUpdate(chunked, first.AsSpan(13));
        byte[] range = new byte[1000];
        DocumentFillRange(range, 4096 + 1000, 0x0123456789abcdef);
        if (chunked != 0x327cc9a6152af18d ||
            !DocumentCheckRange(range, 4096 + 1000, 0x0123456789abcdef))
        {
            return false;
        }
        range[0] ^= 1;
        return !DocumentCheckRange(range, 4096 + 1000, 0x0123456789abcdef)
            && wire == 0x34f3b4e52e57f20b
            && byteHash == 0x238fb2d77ea8c547;
    }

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
        private readonly ulong _streamId;
        private readonly ushort _kind;
        private readonly Lock _errorLock = new();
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
            ChunkCount = chunkCount;
            _streamId = streamId;
            _kind = kind;
        }

        internal ulong ChunkCount { get; }

        internal bool Failed => _failed;

        internal string ErrorMessage
        {
            get => _failed && field.Length != 0
            ? field
            : "consumer failed"; private set;
        } = string.Empty;

        internal void MarkFailed(string message)
        {
            lock (_errorLock)
            {
                if (!_failed)
                {
                    ErrorMessage = message;
                    _failed = true;
                }
            }
        }

        internal void Produce()
        {
            ulong hash = HashOffset;
            WriteState write = new(this);
            long deadline = Environment.TickCount64 + WaitMilliseconds;
            for (ulong index = 0; index < ChunkCount; index++)
            {
                if (_failed)
                {
                    throw new InvalidOperationException("consumer failed");
                }
                ulong offset = index * _chunk;
                ulong payload = Math.Min(_chunk, _total - offset);
                for (; ; )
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
                            state.Hash = HashUpdate(state.Hash, payloadSpan);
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
                        _ = Thread.Yield();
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

        [SuppressMessage("Design", "CA1031:Do not catch general exception types",
            Justification = "The consumer worker records any failure for the main thread instead of terminating the process.")]
        internal void Consume()
        {
            long deadline = Environment.TickCount64 + WaitMilliseconds;
            while (_received < ChunkCount)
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
                    _ = Thread.Yield();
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
            BinaryPrimitives.WriteUInt32LittleEndian(header[48..], (uint)ChunkCount);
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
                BinaryPrimitives.ReadUInt32LittleEndian(header[48..]) != (uint)ChunkCount ||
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
                offset != index * _chunk ||
                offset >= _total ||
                payload != expected ||
                last != (index + 1 == ChunkCount) ||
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
            if (_kind == KindDocument)
            {
                DocumentFillRange(data, offset, _streamId);
                return;
            }
            if (data.Length % 8 != 0)
            {
                throw new InvalidDataException("payload is not word-aligned");
            }
            Span<ulong> words = MemoryMarshal.Cast<byte, ulong>(data);
            if (_kind == KindArray)
            {
                for (int i = 0; i < words.Length; i++)
                {
                    ulong index = (offset + ((ulong)i * 8)) / 8;
                    words[i] = _streamId ^ unchecked(index * ValuePrime);
                }
            }
            else
            {
                for (int i = 0; i < words.Length; i += 4)
                {
                    ulong index = (offset + ((ulong)i * 8)) / 32;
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
            if (_kind == KindDocument)
            {
                return DocumentCheckRange(data, offset, _streamId);
            }
            if (data.Length % 8 != 0)
            {
                return false;
            }
            ReadOnlySpan<ulong> words = MemoryMarshal.Cast<byte, ulong>(data);
            if (_kind == KindArray)
            {
                for (int i = 0; i < words.Length; i++)
                {
                    ulong index = (offset + ((ulong)i * 8)) / 8;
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
                    ulong index = (offset + ((ulong)i * 8)) / 32;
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
            int whole = data.Length & ~7;
            ReadOnlySpan<ulong> words = MemoryMarshal.Cast<byte, ulong>(data[..whole]);
            foreach (ulong word in words)
            {
                hash = unchecked((hash ^ word) * HashPrime);
            }
            for (int i = whole; i < data.Length; i++)
            {
                hash = unchecked((hash ^ data[i]) * HashPrime);
            }
            return hash;
        }
    }
}
