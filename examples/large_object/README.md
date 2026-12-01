# Large-object stream

The channel carries one fixed-size slot per message. A 4 GiB or 8 GiB object
does not fit in one slot, so this profile streams it as an ordered sequence of
chunks over a channel dedicated to one producer and one consumer. The channel
never holds the whole object; its mapping is the ring plus alignment and
queue metadata, not the logical object size.

The same wire format is implemented by the C, C++, Rust, and C# examples. All
fields are little-endian. A receiver must not retain a slot while doing slow
I/O.

## Wire format

Each published message is a 64-byte header followed by `payload_bytes` bytes.
The header is a fixed encoding, not a native struct.

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | `magic` | `0x4d504d434c415247` |
| 8 | 4 | `version` | `1` |
| 12 | 4 | `header_bytes` | `64` |
| 16 | 8 | `stream_id` | Unique id for this transfer |
| 24 | 8 | `total_bytes` | Logical object size |
| 32 | 8 | `offset` | Byte offset of this chunk |
| 40 | 4 | `payload_bytes` | Chunk length, at most `slot_size - 64` |
| 44 | 4 | `chunk_index` | Zero-based index |
| 48 | 4 | `chunk_count` | Total number of chunks |
| 52 | 2 | `kind` | `1` = u64 array, `2` = 32-byte records |
| 54 | 2 | `flags` | Bit 0 set on the final chunk |
| 56 | 8 | `checksum` | Cumulative word-wise FNV-1a-style hash over all payload bytes so far |

`offset = chunk_index * chunk_capacity`, `slot_size = 64 + chunk_capacity`, and
`payload_bytes = min(chunk_capacity, total_bytes - offset)`. The final chunk has
the final flag; every other flag bit must be zero. The chunk count is
`total_bytes / chunk_capacity + (total_bytes % chunk_capacity != 0)` and must
fit in 32 bits. A receiver rejects a wrong stream id, count, order, length,
flag, checksum, or payload pattern before accepting the object.

`checksum` is a 64-bit FNV-1a-style hash over whole words, with arithmetic
modulo 2^64. It is not byte-wise FNV-1a:

```text
h = 0xcbf29ce484222325
for each 8-byte little-endian word: h = (h ^ word) * 0x100000001b3
for remaining bytes:                h = (h ^ byte) * 0x100000001b3
```

The receiver updates the same value across chunks in publication order. This
is an integrity check, not authentication.

## Payloads

Both payloads are generated from the global byte offset, so the producer never
materializes the object.

- `array`: little-endian `u64` values. At value index `i`,
  `value = stream_id ^ (i * 0x9e3779b97f4a7c15)`.
- `records`: 32-byte records of four little-endian `u64` fields:
  `key = record_index`, `value = key * 0x9e3779b97f4a7c15`,
  `tag = stream_id`, `check = key ^ value`.

The object size and chunk size must be multiples of 8 for `array` and 32 for
`records`. The default chunk size is 4 MiB; the default object is 64 MiB.
The final chunk may be shorter; use `--bytes 67108896` with the defaults to
exercise a 32-byte tail.

## Deployment notes

The peers must agree out of band on the channel name, `stream_id`,
`total_bytes`, chunk capacity, slot count, kind, and schema version. The wire
header does not carry the chunk capacity, so it cannot be inferred from a
message.

The mapping is larger than `slots * slot_size`: the library adds alignment,
queue headers, and guards. Use the library's geometry validation and budget
for the actual mapping. On Linux, a 16 MiB chunk with 8 slots is already a
128 MiB ring plus metadata, which exceeds many default 64 MiB `/dev/shm`
mounts. Raise the mount or choose a smaller chunk/ring. Per-transfer channel
names also leave the normal anchor/live sidecars; call `mpmc_shm_remove` on
every successful path and clean up crashed generations explicitly.

For a durable sink, write into a temporary or staged destination, release each
slot before slow I/O, and publish/rename the result only after the final chunk
and cumulative checksum validate. On any failure or timeout, discard the
partial output and retire the channel generation. The receiver does not
acknowledge delivery and the channel does not promise exactly-once delivery,
durability, or crash recovery of the logical object.

The examples use a 120-second stall guard and two threads in one process for a
self-contained test. The wire format is process-neutral, but a multi-process
deployment must pass the out-of-band descriptor itself and test its own
cross-language interop.

## Run

```sh
bazel test -c opt //examples/c:06_large_object --test_output=all
bazel test -c opt //examples/cpp:06_large_object --test_output=all
bazel test -c opt //examples/rust:06_large_object_test --test_output=all
bazel test -c opt //examples/csharp:06_large_object --test_output=all
```

Production-sized transfers are opt-in:

```sh
bazel run -c opt //examples/c:06_large_object -- \
  --bytes 4G --chunk 4M --slots 2 --kind records
```

`8G` is accepted the same way. The default 64 MiB test keeps CI bounded; a
4/8 GiB run touches the full object and must have enough time and mapping
headroom. The example uses one thread per endpoint; the wire format is
process-neutral, so a process can use the same producer or consumer code
across a channel.

The channel is used as a **dedicated ordered stream**. Multiple producers or
consumers would interleave chunks; a real system should either use one channel
per transfer or write chunks into an offset-addressed destination with its own
completion protocol. This example intentionally does not claim atomic
multi-chunk delivery.

## See also

- [Shared-memory limits](../../docs/concepts/shared-memory.md#limits)
- [Large-object benchmark](../../bench/shm/README.md)
