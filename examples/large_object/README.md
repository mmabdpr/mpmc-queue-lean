<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Large-object stream

This page specifies the chunked wire format used to stream a 4 GiB or 8 GiB
logical object over a channel dedicated to one producer and one consumer.

## Scope

The channel carries one fixed-size slot per message. A 4 GiB or 8 GiB object
does not fit in one slot, so this profile streams it as an ordered sequence of
chunks.

The channel never holds the whole object; its mapping is the ring plus
alignment and queue metadata, not the logical object size.

The same wire format is implemented by the C, C++, Rust, and C# examples. All
fields are little-endian. A receiver must not retain a slot while doing slow
I/O.

## Wire format

Each published message is a 64-byte header followed by `payload_bytes` bytes.
The header is a fixed encoding, not a native struct.

| Offset | Size | Field           | Meaning                                                              |
| -----: | ---: | --------------- | -------------------------------------------------------------------- |
|      0 |    8 | `magic`         | `0x4d504d434c415247`                                                 |
|      8 |    4 | `version`       | `1`                                                                  |
|     12 |    4 | `header_bytes`  | `64`                                                                 |
|     16 |    8 | `stream_id`     | Unique id for this transfer                                          |
|     24 |    8 | `total_bytes`   | Logical object size                                                  |
|     32 |    8 | `offset`        | Byte offset of this chunk                                            |
|     40 |    4 | `payload_bytes` | Chunk length, at most `slot_size - 64`                               |
|     44 |    4 | `chunk_index`   | Zero-based index                                                     |
|     48 |    4 | `chunk_count`   | Total number of chunks                                               |
|     52 |    2 | `kind`          | `1` = u64 array, `2` = 32-byte records, `3` = document               |
|     54 |    2 | `flags`         | Bit 0 set on the final chunk                                         |
|     56 |    8 | `checksum`      | Cumulative word-wise FNV-1a-style hash over all payload bytes so far |

`offset = chunk_index * chunk_capacity`, `slot_size = 64 + chunk_capacity`, and
`payload_bytes = min(chunk_capacity, total_bytes - offset)`.

The final chunk has the final flag; every other flag bit must be zero. The
chunk count is `total_bytes / chunk_capacity + (total_bytes % chunk_capacity != 0)`
and must fit in 32 bits. A receiver rejects a wrong stream id, count, order,
length, flag, checksum, or payload pattern before accepting the object.

### Checksum

`checksum` is a 64-bit FNV-1a-style hash over whole words, with arithmetic
modulo 2^64. It is not byte-wise FNV-1a:

```text
h = 0xcbf29ce484222325
for each 8-byte little-endian word: h = (h ^ word) * 0x100000001b3
for remaining bytes:                h = (h ^ byte) * 0x100000001b3
```

The receiver updates the same value across chunks in publication order. Each
chunk is hashed as 8-byte little-endian words followed by any remaining bytes;
the accumulator is carried into the next chunk.

The result therefore depends on the chunk boundaries by design, and both
endpoints must use the same chunk capacity. This is an integrity check, not
authentication.

## Payload kinds

Both payloads are generated from the global byte offset, so the producer never
materializes the object.

- `array`: little-endian `u64` values. At value index `i`,
  `value = stream_id ^ (i * 0x9e3779b97f4a7c15)`.
- `records`: 32-byte records of four little-endian `u64` fields:
  `key = record_index`, `value = key * 0x9e3779b97f4a7c15`,
  `tag = stream_id`, `check = key ^ value`.

The object size and chunk size must be multiples of 8 for `array` and 32 for
`records`.

The `document` kind has no width alignment: the object is the first
`total_bytes` bytes of its generated stream, and the final chunk may be any
length. The default kind is `document`, the default chunk size is 4 MiB, and
the default object is 64 MiB. Use `--bytes 67108896` with the defaults to
exercise a 32-byte tail.

## Document payload (kind 3)

`document` is an infinite stream of fixed 4096-byte little-endian synthetic
records. A chunk may start and end in the middle of a record. The object is the
first `total_bytes` bytes of the stream; there is no padding at the end.

Every byte is a pure function of `stream_id`, the record index
`global_offset / 4096`, and the byte offset inside the record.

All arithmetic is unsigned 64-bit and wraps modulo 2^64 before each remainder.
Unused entries and padding are zero.

| Offset | Size | Field                                                         |
| -----: | ---: | ------------------------------------------------------------- |
|      0 |    8 | `magic` = `0x31434f44434d504d` (`MPMCDOC1`)                   |
|      8 |    8 | `record_index`                                                |
|     16 |    8 | `stream_id`                                                   |
|     24 |    4 | `doc_bytes` = 4096                                            |
|     28 |    4 | `field_mask` = `0x1f`                                         |
|     32 |    4 | `string_len`                                                  |
|     36 |    4 | `map_count`                                                   |
|     40 |    4 | `tree_nodes`                                                  |
|     44 |    4 | `graph_edges`                                                 |
|     48 |    4 | `version` = 1                                                 |
|     52 |    4 | reserved = 0                                                  |
|     56 |    8 | reserved = 0                                                  |
|     64 |  256 | `string`: printable ASCII, zero padded                        |
|    320 |  512 | `map`: 32 entries of `{u64 key, u64 value}`                   |
|    832 |  768 | `tree`: 32 nodes of `{u64 parent, u64 value, u64 child_mask}` |
|   1600 | 1536 | `graph`: 64 edges of `{u64 from, u64 to, u64 weight}`         |
|   3136 |  960 | `blob`: opaque deterministic bytes                            |

The variable fields are generated with `r = record_index` and
`kValuePrime = 0x9e3779b97f4a7c15`:

```text
string_len = 32 + r % 193
string[j]  = 0x20 + ((r*37 + j*11 + ((stream_id >> ((j % 8) * 8)) & 0xff)) % 95)
map_count  = 8 + r % 25
map[k]     = { key = (r*kValuePrime) ^ (k*0x100000001b3),
               value = key ^ (stream_id + k) }
tree_nodes = 8 << (r % 3)                  # 8, 16, or 32
tree[n]    = { parent = n == 0 ? 2^64-1 : (n-1)/2,
               value = r*kValuePrime + n,
               child_mask = bit0 if 2n+1 < tree_nodes,
                            bit1 if 2n+2 < tree_nodes }
graph_edges = 16 + r % 49
graph[e]    = { from = (r + e*7) & (tree_nodes - 1),
                to = (r + e*13 + 1) & (tree_nodes - 1),
                weight = stream_id ^ (r*kValuePrime) ^ e }
blob[i]     = (0x5a + r*31 + i*17) & 0xff
```

`child_mask` bit 0 is the left child `2n+1`; bit 1 is the right child `2n+2`;
all higher bits are zero for every node. Graph edges are ordered entries and may
repeat endpoints or contain loops.

### Conformance hashes

The C, C++, Rust, and C# examples run a built-in conformance check before
parsing arguments. It generates the full records at `stream_id`
`0x0123456789abcdef`, `0xfedcba9876543210`, and `0xfffffffffffffffd`, covers
record indices `0, 1, 2, 709274, 2^32+3, 2^64-1`, the unaligned slices, a
13-byte tail, and a 5000-byte slice at global offset `4294996091`.

Record 709274 simultaneously maximizes the string, map, tree, and graph
cardinalities; the `0xfffffffffffffffd` stream makes `stream_id + k` wrap in the
map. The aggregate wire hash must be `0x34f3b4e52e57f20b` and the byte hash must
be `0x238fb2d77ea8c547`. A two-frame hash of 13 bytes then 4083 bytes must be
`0x327cc9a6152af18d`. A mismatch is a startup failure, not a skipped test.

## Deployment notes

The peers must agree out of band on the channel name, `stream_id`,
`total_bytes`, chunk capacity, slot count, kind, and schema version. The wire
header does not carry the chunk capacity, so it cannot be inferred from a
message.

The mapping is larger than `slots * slot_size`: the library adds alignment,
queue headers, and guards. Use the library's geometry validation and budget for
the actual mapping. On Linux, a 16 MiB chunk with 8 slots is already a 128 MiB
ring plus metadata, which exceeds many default 64 MiB `/dev/shm` mounts. Raise
the mount or choose a smaller chunk/ring.

Per-transfer channel names also leave the normal anchor/live sidecars; call
`mpmc_shm_remove` on every successful path and clean up crashed generations
explicitly.

For a durable sink, write into a temporary or staged destination, release each
slot before slow I/O, and publish/rename the result only after the final chunk
and cumulative checksum validate. On any failure or timeout, discard the
partial output and retire the channel generation.

The receiver does not acknowledge delivery and the channel does not promise
exactly-once delivery, durability, or crash recovery of the logical object.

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
  --bytes 4G --chunk 4M --slots 2 --kind document
```

`8G` is accepted the same way. The default 64 MiB test keeps CI bounded; a
4/8 GiB run touches the full object and must have enough time and mapping
headroom. The example uses one thread per endpoint; the wire format is
process-neutral, so a process can use the same producer or consumer code across
a channel.

## Limits

The channel is used as a **dedicated ordered stream**. Multiple producers or
consumers would interleave chunks; a real system should either use one channel
per transfer or write chunks into an offset-addressed destination with its own
completion protocol.

This example intentionally does not claim atomic multi-chunk delivery.

## See also

- [Shared-memory limits](../../docs/concepts/shared-memory.md#limits)
- [Large-object benchmark](../../bench/shm/README.md)
