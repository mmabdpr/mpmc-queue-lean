# Shared-memory channel concepts

## What it is

A named, same-machine channel of fixed-size slots. Producers copy into a slot
or reserve it and write in place; consumers may receive a scoped view of the
slot without copying, then release it. The channel is bounded and non-blocking:
a full queue reports no buffer, and an empty queue reports empty.

It is not a network transport, a durable log, or a security boundary against a
malicious same-UID process.

## Trust contract

The supported contract is **same UID, protocol-conforming peers**. The library
declares this explicitly: a connection fails with `TRUST_NOT_DECLARED` unless
the caller asks for the same-UID peer policy. A same-UID process can read and
write the mapping; the channel protects against accidental corruption and
protocol mistakes, not against a hostile peer that deliberately breaks the
protocol.

Shared memory is same-machine only and requires a local filesystem for its
anchor, lock, and live sidecars. Network filesystems and unsupported filesystem
classes fail closed.

## Names and geometry

- Public names are 1 to `MPMC_SHM_NAME_MAX` (200) bytes, without `/` or NUL,
  and are not the special names `.` or `..`.
- `slots` is in `[2, 2^24]`; `slot_size` is in `[1, 2^30]`; the total mapping
  is bounded by `MPMC_SHM_MAX_BYTES` (64 GiB by default).
- Every peer must use the same geometry, kernel ABI, and atomic backend. A
  mismatch is reported, not silently reinterpreted.
- Each generation has a nonce. Reusing a name after removal creates a new
  generation; a stale handle from an older generation is rejected.

## Tokens and exactly-once ownership

A send is either a copy (`send`) or a reservation:

1. `try_reserve` returns a slot buffer and a ticket.
2. The producer writes the payload.
3. `publish` commits a prefix of the buffer; `cancel` returns the slot without
   publishing.

A receive returns a message token. The consumer may read it in place and must
release it exactly once; a copy-out receive copies the bytes and releases the
slot. A wrong-owner or out-of-range token is rejected with `INVALID`. A stale
in-range token cannot be authenticated, so exactly-once disposition is a
caller precondition.

Closing a handle with an outstanding token abandons the token: it must never
be used again and its slot leaks for that generation. C++ and C# add stricter
lifetime rules in their wrappers; see the binding pages and the C API's
[token rules](../bindings/c.md#shared-memory-api).

## Lifecycle

Each name has a persistent private anchor, a namespace lock, and a `.live`
sidecar. The anchor holds the generation and the ownership witness; the lock
serializes create/remove/recover; the live record names the mapping and its
creator.

- `remove` retires the name. A live holder keeps its mapping until it closes;
  new connects fail with `BUSY` while a retired holder remains. The last close
  or a later connect finishes the cleanup.
- `recover` is for a crashed creator. It completes or rolls back a partial
  prefix according to the witness and the live record. It is not a retry loop
  and is not safe to use while a conforming peer is still live.
- After `fork`, inherited handles report `FORKED` and leak the inherited
  reservation. A multithreaded parent's child must `exec` or `_exit` (only
  async-signal-safe functions are safe there) and connect afresh. A
  single-threaded child may close the inherited handle and reconnect.

The exhaustive status list, including `CORRUPT`, `MISMATCH`,
`VERSION_MISMATCH`, `PERMISSION`, `IO`, `UNSUPPORTED`, `NO_SPACE`,
`NOT_FOUND`, and `NAME_COLLISION`, is in the
[C binding reference](../bindings/c.md#shared-memory-api).

## Backpressure and zero copy

`send`/`try_send` and `try_reserve` are non-blocking. A full channel returns
`NO_BUFFER`; callers choose whether to retry, drop, or apply their own
backpressure. A zero-copy consumer must not retain the scoped view after the
callback returns or after the message is released.

## Where to go next

- [Portability](portability.md)
- [Verification boundary](verification-boundary.md)
- [Benchmark protocol](../operations/benchmark.md)
- Binding pages: [C](../bindings/c.md), [C++](../bindings/cpp.md),
  [Rust](../bindings/rust.md), [C#](../bindings/csharp.md)
