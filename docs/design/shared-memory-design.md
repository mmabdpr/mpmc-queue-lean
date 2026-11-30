# Shared-memory multi-process design

Status: revision 9.1, implemented for review. Local branch `dev/shm-multiprocess`; nothing pushed.

**User decision (fixed):** keep the safe Rust `connect` API under an explicit
same-UID, protocol-conforming-participant contract. Do not require callers to
write `unsafe`. A malicious or protocol-breaking same-UID peer is outside the
Rust safety guarantee; this is documented and visible at the call site. The
strictly-sound alternative is `unsafe fn connect`, which the user declined.

Revision 9 closes the final review round: a persistent coordination anchor and
version-independent ownership prefix prevent a replaced sidecar from
authorizing unlink; `Removed` is two observations, not a joint snapshot;
last-close cleanup is bounded and never hangs; known-magic stale versions are
reclaimed only after exact ownership authentication; marker/payload split-read
and non-LSE progress are proof-gated; and the benchmark decision rule handles
failed trials.

## 1. Summary

Add a named, same-machine, multi-process channel to `mpmc-lean`. A channel is a
bounded MPMC FIFO of fixed-size message slots. Producers and consumers are
ordinary processes; no broker, daemon, socket, or helper thread is required.
The hot path (`try_send`, `try_reserve`, `publish`, `cancel`, `try_recv`,
`release`) is non-blocking, allocation-free, and makes no explicit syscalls. It
is designed lock-free in the same sense as the existing kernel; no
machine-checked progress theorem is claimed. Large messages are written
directly into shared memory and read in place.

The design reuses the existing Lean-checked queue kernel twice per channel:

- a **free queue** of slot ids, and
- a **data queue** of packed `(slot_id, length)` descriptors.

A producer takes a slot from the free queue, writes the payload, and publishes
the descriptor. A consumer takes a descriptor, reads the payload in place, and
returns the slot to the free queue when the message is released. Reservation is
separate from FIFO publication, so a paused or dead producer cannot hold the
head of the data FIFO, and consumers may release out of order.

This is deliberately **not** a variable-size message allocator. A channel is
configured for a maximum message size; users create separate channels for
different size classes. A `mode`/`flags` field leaves room for an SPSC or
sharded fast path without an ABI break.

**Lifecycle semantics:** a channel is ephemeral across a gap with no live
participants. While at least one handle is open, ready objects and queued
messages survive. The last clean close attempts to unlink the object, with a
bounded non-blocking namespace-lock attempt; if cleanup cannot run, the next
`connect` reclaims it. After a crash, the next `connect` reclaims when the
coordination anchor and frozen ownership prefix authenticate. A creator that
dies after `shm_open` but before committing that prefix leaves an
unauthenticated empty/partial object. Creation writes a 64-byte
object-bound recovery witness immediately after the single `ftruncate`; the
witness carries the `.live` nonce, anchor nonce, public-name hash, and a
checksum; it sits at offset 1024, after the prefix and header struct, so the
prefix commit cannot destroy it. A crash after that witness and before the prefix is the explicit
`mpmc_shm_recover` window: recovery requires the exact witness and the
creating `.live` record, so a colliding scope or a foreign object is never
unlinked. A crash before the witness (or a lost/rewritten witness) remains a
manual-recovery event. Automatic reclaim resumes once the frozen ownership
prefix exists. Sidecar replacement also requires manual recovery. Persistence
across a no-participant gap is not provided by v1.

## 2. Goals and non-goals

### Goals

- Safe Rust API for protocol-conforming same-UID peers; no `unsafe` in the
  send/receive path.
- C11 and C++17 APIs with the same semantics.
- One named channel namespace on Linux x86-64/aarch64 and macOS arm64.
- MPMC, bounded, FIFO by publication order.
- Zero-copy receive; optional zero-copy send via a writable reservation.
- Fixed-size slots; payload up to `slot_size`; zero-length messages allowed.
- Hot path: no locks, malloc, explicit syscalls, or blocking on another
  process. Page faults and user callbacks are outside that statement.
- A crash cannot corrupt cells or wedge the kernel. It can leak capacity and
  lose an in-flight message. Clean last close or the next `connect` recovers.
- Mechanically checked kernel plus an abstract slot-ownership/FIFO model;
  layout arithmetic checked in Lean or CBMC; tests, fuzzing, bounded
  exploration, and multi-process stress.
- Benchmarks against Redis, NATS, and iceoryx2, with optional Aeron IPC, under
  a preregistered win/non-inferiority protocol and raw data.

### Non-goals

- Cross-machine/network transport.
- Variable-size messages or a general shared allocator.
- Persistence across a no-participant gap.
- Online reclamation while a live peer still holds slots.
- Exactly-once delivery, durability, or acknowledgements.
- Windows, 32-bit, big-endian, or targets without an audited lock-free 16-byte
  atomic backend.
- Replacing `mpmc_create` / `Queue`.
- Defending against malicious or protocol-breaking same-UID processes
  (section 9).
- Automatic recovery across coordination-anchor replacement; that is a manual
  recovery event.

## 3. Competitive context and performance gate

| System | Mechanism | Semantics | Fair comparison |
|---|---|---|---|
| iceoryx2 0.10.1 | shared memory, loans | pub/sub fan-out | 1P1C loan-to-loan, one subscriber |
| Redis | Unix socket | broker FIFO | LPUSH/BRPOP |
| NATS | loopback TCP | broker pub/sub | core NATS, queue group |
| Aeron IPC (optional) | shared-memory log + driver | reliable stream | 1P1C, fragmentation included |

iceoryx2's published 0.1 us small-payload figure is on different hardware and
is pub/sub. At 1P1C it is effectively an SPSC connection plus a sample pool,
intrinsically cheaper than four MPMC CAS operations. The 64 B 1P1C comparison
is a hypothesis at risk. iceoryx2 has no competing-consumer 4P4C comparator;
broker 4P4C is separate.

Aeron is optional, not part of the fixed primary gate. If included, it enters
the Holm family and the protocol must be updated before the pilot; it is not a
free extra comparison.

Local control-plane probes (macOS 27.2.1, M3 Max, Clang, 1P1C, 10^6 iterations,
median of seven): bare kernel **64.6 ns half-RTT** and **122.7 M msg/s**
(separate runs); free+data queue control plane **115.5 ns half-RTT** and
**105.6 M msg/s** (no payload). Latency and throughput are different
experiments. The control plane was likely cache-resident; a 4096-slot 4 KiB
pool is 16 MiB. A real cross-process prototype with fixed pool sizes and
matched working sets is the first implementation step.

### Preregistered protocol

Commit the protocol file by hash/tag before the pilot. Define:

- **Primary endpoints**: 1P1C 64 B/4 KiB half-RTT and throughput; 1P1C 1 MiB
  delivered GiB/s and half-RTT; 4P4C broker throughput separate. Aeron optional.
- **Samples**: pilot-sized N, at least 30 paired alternating runs per endpoint.
  Paired/block bootstrap; Holm-adjusted confidence levels across the declared
  family.
- **Win**: one-sided 95% lower bound on throughput ratio > `1 + delta`, or
  upper bound on latency ratio < `1 - delta`; `delta` is preregistered per
  endpoint and must exceed the non-inferiority margin. **Verdicts are mutually
  exclusive by order**: report **win** first; report **non-inferior only** if
  win fails; otherwise **neither**. Non-inferiority thresholds: lower bound >=
  0.97/0.98/0.97 for 64 B/4 KiB/1 MiB and latency upper bound <= 1.03. This
  ordering, not arithmetic disjointness, prevents overlap.
- **Failed trials**: lossy/timed-out/overloaded runs are failures at that
  offered load. A declared failure-rate gate disqualifies a win/non-inferiority
  claim; report frequency. With N=30, a 0.1% pair gate means any single failed
  pair disqualifies; state that explicitly or use a per-message/offered-window
  rate. Success-only ratios are labelled conditional. No silent replacement.
- **Latency**: closed-loop half-RTT (batched ping-pong) and open-loop latency
  are separate endpoints. Apple Silicon's ~24 MHz counter (41.7 ns) quantizes
  per-operation timestamps; report batched central values and tail quantization.
- **Aggregation**: fixed hierarchy/weights declared before running; report
  every size/contender even if an aggregate headline exists.
- **Scope**: headline on native macOS arm64 with all contenders; iceoryx2 Rust
  primary (C++ FFI separate); macOS is secondary for iceoryx2; no Linux x86-64
  performance claim without native hardware.
- If a fair comparison is impossible, report "not directly comparable", not a
  win.

Redis/NATS are expected to lose because they cross sockets and broker threads;
that is not the headline. A fair miss triggers optimization or explicit
sign-off.

## 4. Public API

### Rust

```rust
use mpmc_lean::shm::{Channel, Config, Peers};

let config = Config::new(4096, 64)?
    .trust_peers(Peers::SameUid);            // required, visible contract
let channel = Channel::connect("feed", config)?;

channel.try_send(b"hello")?;                  // one copy

channel.send_with(|buf| {                     // zero-copy send
    let n = fill(buf);                        // 0..=slot_size
    (n, ())
})?;

if let Some(message) = channel.try_recv()? {  // zero-copy receive
    consume(&message);                        // Deref<Target = [u8]>
}                                             // Drop returns the slot

Channel::remove("feed")?;                     // retirement; may not be final
```

- `Config::new(slots, slot_size)`: power-of-two slots in `[2, 2^24]`,
  `slot_size` in `[1, 1 GiB]`, total mapping at most the configured cap
  (default 64 GiB, compile-time override). `trust_peers(Peers::SameUid)` is
  required; without it `connect` returns `TrustNotDeclared`.
- `Channel::connect` creates or attaches under the namespace lock, persistent
  anchor, and `.live` protocol (section 6); validates geometry/ABI; reclaims a
  stale channel only when ownership authenticates and no live holder exists.
- `Channel` is `Send + Sync`; share with `Arc`. One handle supports both
  directions.
- `try_send` copies once. `send_with` has the signature
  `FnOnce(&mut [u8]) -> (usize, T)` with `T` independent of the buffer borrow
  (HRTB), so a borrow cannot escape. The closure may see stale **initialized**
  bytes; `n > slot_size` attempts recycle and returns `TooLarge`; if recycling
  fails, the slot leaks. `n == 0` publishes a valid empty message. Panic runs
  the same cancel path (recycle if possible, otherwise leak).
- `try_recv` returns `Ok(None)` when empty, `Ok(Some(Message))` when delivered,
  and `Err` for corrupt descriptor, terminal exhaustion, removed channel, or
  fork mismatch. `Removed` means **two observations**: a pop returned empty,
  then the retirement flag was observed. It is not a joint snapshot and not
  final: a reservation admitted before retirement may still publish. After
  observing retirement, `try_recv` makes one more pop attempt; if that yields a
  message, it returns the message. A final drain requires producer quiescence.
- `Message` is `Deref<Target = [u8]>`, move-only, and releases on `Drop`. The
  `Deref` implementation ties the slice to `&Message`; it borrows the channel,
  so the mapping cannot be unmapped while a message is alive in safe Rust.
  A future owned `Arc<Channel>` variant can remove the borrow; v1 keeps it.
- `Channel::remove` marks retirement. Sends/reservations return `Removed` at
  entry; existing reservations may publish. If the calling process also holds a
  handle, its own `.live` SH lock makes EX fail, so `remove` only marks; the
  handle's last close may finish cleanup. `remove` is a safe function with
  shared-namespace side effects.
- `Channel::capacity()`, `slot_size()`, and `generation()` are informational.
  `generation()` is a 128-bit nonce; app-level `is_current` is a snapshot.
  `free_slots_approx` and a built-in `is_current` are omitted from v1.
- Errors: `ConnectError` (invalid name/config, trust, timeout, busy, mismatch,
  version-mismatch, permission, I/O, unsupported, no space, corrupt),
  `TrySendError` (`NoBuffer`, `TooLarge`, `Exhausted`, `Removed`, `Corrupt`,
  `Forked`), `TryRecvError` (`Exhausted`, `Removed`, `Corrupt`, `Forked`).
  `NoBuffer` may be transient.

### C

```c
mpmc_shm_config cfg = {
  .size = sizeof(cfg), .slots = 4096, .slot_size = 64,
  .peers = MPMC_SHM_PEERS_SAME_UID
};
mpmc_shm_status err;
mpmc_shm *ch = mpmc_shm_connect("feed", &cfg, &err);
if (!ch) { fprintf(stderr, "%s\n", mpmc_shm_strerror(err)); return 1; }

mpmc_shm_send(ch, "hello", 5);                 /* NULL/0 is a valid empty message */

void *buf; uint64_t cap;
mpmc_shm_ticket ticket;
int st = mpmc_shm_try_reserve(ch, &buf, &cap, &ticket);
if (st == MPMC_SHM_OK) {
  if (len <= cap) {
    memcpy(buf, src, len);                     /* skip if len == 0 */
    mpmc_shm_publish(ch, &ticket, len);        /* consumes ticket on every path */
  } else {
    mpmc_shm_cancel(ch, &ticket);
  }
}

mpmc_shm_message msg;
while (mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK) {
  use(msg.data, msg.len);                      /* read in place; data non-NULL */
  mpmc_shm_release(ch, &msg);                  /* consumes; nulls owner/data */
}
mpmc_shm_close(ch);
mpmc_shm_remove("feed", NULL);
```

- C config is versioned by `size`; all statuses have `strerror` text. C getters
  expose capacity, slot size, and generation.
- `mpmc_shm_ticket` contains the originating handle and slot id; wrong-owner or
  out-of-range tickets are `INVALID` and do not consume the legitimate
  reservation. A stale in-range ticket cannot be authenticated; exactly-once
  is a C precondition.
- `mpmc_shm_message` contains `owner`, `slot`, `len`, and a non-NULL `data`
  even for zero-length messages. `release` nulls `owner`/`data`. Exactly-once.
- `mpmc_shm_close` with an outstanding token abandons it (slot leak); the
  token must not be used afterward. Concurrent close with another use of the
  same handle is a precondition violation. `publish` consumes the ticket even
  on `TOO_LARGE`; recycling is attempted (token table).
- `mpmc_shm_remove` marks retirement; with any live holder (including the
  caller's own) it does not unlink. Final drain needs producer quiescence.
  `try_recv` returns `Removed` after an empty pop followed by observing
  retirement; it is nonterminal.

### C++

```cpp
mpmc::shm::channel ch = mpmc::shm::channel::connect(
    "feed", {4096, 64, mpmc::shm::peers::same_uid});
ch.try_send(src, len);

// Zero-copy send over the C reserve/publish/cancel path.
ch.send_with([&](std::uint8_t *buf, std::uint64_t cap) -> std::uint64_t {
  if (len > cap) throw std::length_error("too large");
  std::memcpy(buf, src, len);
  return len;
});

mpmc::shm::message msg;
switch (ch.try_recv(msg)) {
  case mpmc::shm::status::ok: consume(msg.data(), msg.size()); break;
  case mpmc::shm::status::empty: break;
  default: handle_error();
}
```

The C++ wrapper is move-only for channels/messages, throws on connection
errors, and returns explicit statuses for the non-blocking path. A message
holds the stable `mpmc_shm*` handle, not the movable wrapper. If `try_recv(out)`
is called while `out` already owns a message, it returns `INVALID` without
modifying `out`. A message outliving its channel is a documented use-after-free.
`send_with` uses RAII cleanup on exceptions; a recycle failure leaks rather than
publishes partial data. The C++ layer uses the C ABI; no C++ object lives in
shared memory. A debug-only outstanding count catches close-with-live-message.

Waiting is out of scope for v1; callers spin/yield. A park helper can be added
without an ABI change.

## 5. Memory layout and ABI

```
+0                         channel header (4096 bytes)
|  magic, version, abi, kernel_abi, kernel_abi64, mode_flags, header_bytes, total_bytes,
|  slots, slot_size, slot_stride, data_off, dataq_off, freeq_off,
|  generation[2], anchor_nonce[2], live_nonce[2], atomic_abi,
|  name_len, name[200], creator_epoch, removed
|  ownership_prefix (fixed, version-independent)
+64 KiB                    page-aligned slot 0 payload | slot 1 | ...
+dataq_off                 mpmc_queue header + 128 * slots
+freeq_off                 mpmc_queue header + 128 * slots
```

- Data starts at 64 KiB, aligned on 4/16/64 KiB page systems. Padding is in the
  checked extent and Lean/CBMC bounds. A 2 KiB granule guard separates the data
  region from the data queue and the data queue from the free queue, so a
  conforming `send_with` payload write cannot share an exclusive-reservation
  granule with queue metadata on architectures whose ERG is up to 2 KiB.
- `slot_stride = align_up(slot_size, 128)`; slots 128-byte aligned.
- Slots are raw payload; length in the descriptor. 64 B receive touches one
  cache line. Zero-length messages use the same descriptor.
- Two in-place kernel instances; capacity `slots`; free queue seeded with real
  kernel pushes; data queue empty. Direct seeding would invalidate the
  initial-state theorems.
- Descriptor = `(length << 24) | slot_id`; slot_id 24 bits, length 40 bits,
  `slot_size <= 1 GiB`; spare bits zero. **Slot extraction uses the 24-bit
  descriptor mask**, never the capacity mask.
- Total size = `align_up(header, 64 KiB) + slots*stride + guard +
  queue_header + 128*slots + guard + queue_header + 128*slots`, checked for
  overflow/`off_t`/`size_t` and capped at 64 GiB default. At max geometry the
  queues alone are 4 GiB.
- `magic` published last with a release store after all fields and queues.
  Attach paths hold the namespace lock; magic is crash detection.
- **Ownership prefix**: a fixed, bounded prefix at a version-independent offset
  contains a **prefix magic** stored last within the prefix with a release
  store, a prefix version, the exact public name bytes, name length, anchor
  nonce, `.live` nonce, generation nonce, and header extent. A torn prefix
  reads as "no prefix"; a crash after the object witness is an explicit
  `mpmc_shm_recover` case, and a crash before it is manual. Before
  reclaiming/unlinking a known-magic object of an unknown version, the library
  authenticates this prefix exactly; otherwise it fails closed. Explicit
  decoders are added only for supported older formats that lack the prefix;
  unsupported formats are not guessed. The header's separate `magic` is the
  ready-publication word.
- `removed` is atomic in its own cache line. `try_send`/`try_reserve` check it
  at entry; `try_recv` checks it only after an empty pop, then makes one more
  pop. This is a read-mostly shared read, not a geometry read.
- `abi` hashes `kernel.inc` plus explicit layout constants, not all of
  `impl.h`. Attach validates queue headers' `capacity`,
  `limit = 2^63 - capacity`, `header_bytes`, and cell size against handle-local
  values.
- Attach recomputes every offset/stride from `(slots, slot_size)` and requires
  exact equality; queue offsets 128-byte aligned. Header fields are untrusted.
- Names hash to a short POSIX shm name; full name/anchor nonce in header;
  collisions resolve via the exact ownership prefix, never by splitting locks.
- Kernel uses handle-local geometry; no shared geometry reads on the hot path.
  Free ids/descriptors are bounds-checked before pointer arithmetic.

## 6. Lifecycle, naming, and cleanup

### Names and identity

- Public name: 1..200 bytes, no `/`, no NUL, not `.`/`..`.
- FNV-1a 64 over name bytes + uid + persistent-anchor path string + namespace
  discriminator (Linux boot id + `/dev/shm` mount identity; macOS boot UUID);
  lowercase 16-hex; golden vectors shared by C/C++/Rust.
- Internal shm name `/m<uid-hex><hash-hex>` (<= 26 bytes, macOS limit 31).
- Mode `0600`; Linux `fchmod`, macOS owner-bit check. Attach requires
  `st_uid == geteuid()` and no group/other bits. Other-user pre-creation =>
  `Permission`/`NameCollision`.
- Generation: 128-bit random nonce.
- Anchor nonce: 128-bit random value stored in the persistent anchor file and
  every header. `.live` record: `{nonce, state, name_hash, checksum}`, written
  by the creator under EX before `shm_open`; `state=creating` is diagnostic
  only and **never authorizes an unlink**, because it proves intent, not
  ownership. The name hash identifies the intended public name; the nonce is
  stored in the header. The record is written once before `shm_open` and is
  never rewritten while that generation is named, so a crash cannot leave a
  checksum-invalid authoritative record after the prefix commits. The state
  remains diagnostic; readers tolerate a short/zero record by retrying under
  `LOCK_SH`.

### Persistent coordination anchor

The anchor must not be a swept temp directory. It is a persistent per-user file:

- Linux: `$HOME/.mpmc/anchor` (home resolved with `getpwuid_r(geteuid())` into caller-owned storage, not `$HOME`; retry on `ERANGE`);
- macOS: `$HOME/Library/Application Support/mpmc/anchor` (same `getpwuid_r` rule);
- directory `0700`, file `0600`, regular, owner `euid`, `nlink == 1`;
  `O_CLOEXEC|O_NOFOLLOW`; fail closed if unavailable. Reject a non-local
  anchor filesystem (Linux `statfs`; macOS `MNT_LOCAL`); NFS/bind-mounted homes
  fail closed, and `flock` is not trusted on network filesystems.
- The anchor file contains a 128-bit nonce. Initialization is a cold path
  serialized by `flock`; readers take at least `LOCK_SH` or retry on a short/
  zero file. A creator writes the nonce before any channel creation. All
  sidecars live beside it.
- Include a namespace discriminator in the shm-name hash and sidecar key:
  Linux boot id plus the `/dev/shm` mount identity (`st_dev` + directory
  inode), macOS boot UUID. **Channel scope is the pair (anchor, shm mount).**
  Sharing a channel requires **identical hashed anchor-path bytes**, the same
  anchor nonce, and the same shm mount. Two peers that reach the same anchor
  through different path strings can compute different keys and are separate
  scopes; they may create same-public-name channels independently. Distinct
  anchors that nevertheless produce the same shm key are detected by the
  exact prefix and fail closed. Deployments that require one global name must
  provide a common anchor path bytes, anchor, and shm mount. This is documented
  as a scope limitation, not silent splitting.
- The anchor path string is hashed into the shm name. The anchor nonce is
  stored in the header/ownership prefix. It is **not** part of the shm-name
  hash, so a replaced anchor is detectable at the same name and fails closed
  instead of creating a parallel generation.
- Sidecar names use the exact internal shm name key. A public-name hash
  collision shares locks and is resolved by the exact ownership prefix.
- Environment variables (`TMPDIR`, `XDG_RUNTIME_DIR`, `HOME`) are not used for
  the anchor; `getpwuid` provides the canonical home. A sandbox/daemon with a
  different or inaccessible home fails closed.

### `.live`, namespace lock, and nonce authority

- Namespace `LOCK_EX` serializes create/attach/remove/reclaim; `.live` `LOCK_SH`
  is held for each handle lifetime; EX probes liveness. `.live` is released
  only by `close()`, never `LOCK_UN`. Every internal open (anchor, namespace,
  `.live`, last-close reopen) uses `O_CLOEXEC|O_NOFOLLOW`; an allowed `exec`
  must not carry a lock into an unrelated program.
- **Nonce authority table** applies identically to `connect`, `remove`, and
  last close; a check precedes any mark/reclaim/unlink:
  - `.live` nonce == header `.live` nonce and anchor nonce == header anchor
    nonce: proceed normally.
  - **no shm object exists, regardless of `.live` content**: under EX,
    overwrite the `.live` nonce and create fresh. This covers clean last-close,
    a crash between nonce write and `shm_open`, and a crash between reclaim's
    unlink and create.
  - shm object exists but the frozen ownership prefix is missing, empty,
    short, or cannot be authenticated: **fail closed; use the explicit
    `mpmc_shm_recover` pre-prefix call, or manual recovery for a replaced
    sidecar/anchor**. Do not unlink or mark automatically. An intent record
    is not ownership; two
    scopes can collide on one shm key, so no automatic unlink is authorized
    before an authenticated prefix. Automatic recovery resumes only after the
    prefix exists.
  - shm object exists and is ours with an authenticated prefix, but `.live`/
    anchor nonce differs: fail closed (`Mismatch`/`VersionMismatch`); do not
    mark, reclaim, or unlink. No automatic recovery across anchor replacement.
  - foreign magic: fail closed.
- Manual recovery for a fail-closed nonce mismatch: stop all participants and
  delete the named shm object plus its `.live`/lock sidecars (and, if the
  anchor itself is corrupt, reinitialize it). This is an operator action, not
  library automation.
- Last close verifies the header generation/anchor/.live nonces against its
  own handle before unlinking; it never unlinks a generation it does not own.
- After `flock`, compare `fstat(fd)` with `fstatat(dirfd, name)`; retry on
  mismatch. A post-check replacement by a same-UID peer is outside the
  protocol-conforming contract. `flock` uses `LOCK_NB` + backoff, handles
  `EINTR`; namespace `LOCK_UN` is explicit.
- Sidecars persist; v1 does not delete them online.

### Connect / reclaim / stale versions

1. Validate name/config/trust before any object.
2. Acquire namespace lock (deadline). After acquisition there is no live
   initializer to wait for.
3. Open/create `.live`; validate; try EX.
4. Holders (`EWOULDBLOCK`): open shm; validate extent and readable header. If
   ready, compatible, non-removed: verify nonces/ownership, attach, take SH,
   release lock. If ours-magic but version/ABI incompatible: `VersionMismatch`
   (not retryable `Busy`). If removed/missing/stale: `Busy`.
   A failed EX probe reserves the attach path. A last holder can close by
   crash or by a clean close that skipped cleanup because it timed out on the
   namespace lock. Either way, a successful attach preserves continuity from
   the failed EX probe and does not create a new generation. If the close
   skipped cleanup, the connector continues with leaked capacity.
5. No holders: inspect existing shm. If it has this library's prefix magic and
   the exact frozen prefix matches (name, anchor nonce, live nonce, generation,
   extent), reclaim regardless of version/ABI after EX: unlink and create
   fresh. If the prefix is missing/empty/short, fail closed; the explicit
   `mpmc_shm_recover` call may remove it only after the object-bound witness
   matches the CREATING `.live` nonce; otherwise do not unlink or map a
   wedged macOS object. An intent record alone is not ownership. Automatic
   recovery resumes only after the prefix authenticates.
   Creation itself is exclusive: `shm_open(O_CREAT|O_EXCL)`. `EEXIST` means a
   different scope or creator won the name; re-inspect, and fail closed
   (`NameCollision`/`Busy`) if the exact prefix/identity does not authenticate.
   Never initialize a pre-existing object. Track `created_by_us` and roll back
   only an object this call successfully created.
6. Create: under namespace EX and `.live` EX, write the `.live` diagnostic
   record (`state=creating`, public-name hash, fresh nonce) **once, before**
   `shm_open(O_CREAT|O_EXCL)`; `ftruncate(total)` once. On Linux, reserve the
   prefix page **through the fd** with `posix_fallocate(fd, 0, 4096)` before
   touching any mapping, so a full `/dev/shm` returns `NoSpace` instead of
   SIGBUS. Then map the first prefix page and publish the 64-byte recovery
   witness (`.live` nonce, anchor nonce, public-name hash, checksum); map the
   header, commit the frozen ownership prefix, then reserve the remainder
   (`posix_fallocate(fd, 4096, total-4096)`); on a failure, unlink/rollback.
   On macOS the mapping is sparse; a prefix-page touch can SIGBUS on a full
   backing store; the witness is already present, so the explicit
   `mpmc_shm_recover` path applies only if that witness survives. Initialize; seed
   free queue with kernel pushes; magic last. On commit, downgrade EX→SH
   without rewriting the record; on rollback or failed create, leave the
   record for the next creator to overwrite. A crash after the prefix is
   committed but before magic is automatically reclaimable; a crash after the
   witness but before the prefix is recovered by the explicit
   `mpmc_shm_recover` call only when the object witness and `.live` nonce
   match. A crash before the witness is manual. An intent record alone never
   authorizes an unlink.
7. Commit: EX→SH under namespace lock; release. Any failure before commit
   rolls back the new shm.
8. macOS cannot `read`/`pread` a shm fd; map the 4096-byte header after
   `st_size >= 4096`, validate, then remap full.

A ready object with no holders is reclaimed (ephemeral across a no-participant
gap). `Busy` is retryable and distinct from lock timeout.

### Removal and last close

- `remove` under namespace lock validates owner/mode, readable extent, nonces,
  and (when available) the exact ownership prefix. It never marks/unlinks a
  wrong-name, foreign-magic, or nonce-mismatched object. If ours but
  version/ABI incompatible and holders exist, return `VersionMismatch` without
  writing. If `.live` EX succeeds and the prefix authenticates, a
  prefix-authenticated but unready or incompatible object is unlinked directly
  **without touching the version-specific `removed` field**; `removed` is
  written only for a fully validated, ready, compatible header. If the prefix
  is missing/empty/short, fail closed; the explicit `mpmc_shm_recover`
  call may remove it only when the object witness matches
  the CREATING `.live` nonce; a diagnostic intent record alone is not
  ownership. If ready and ours, set `removed`; if `.live`
  EX succeeds, unlink immediately; otherwise leave marked.
- Sends/reservations return `Removed` at entry; existing reservations may
  publish. `try_recv` drains; after an empty pop it observes `removed`, then
  makes one more pop. If that pop is a message, it returns the message; if
  empty, it returns nonterminal `Removed`. A final drain requires producer
  quiescence. `release` recycles.
- Last close:
  1. try namespace `LOCK_EX` with `LOCK_NB` and a short bounded retry; on
     timeout skip cleanup (not an error), close `.live`, unmap, and return;
  2. on success, close the handle's `.live` SH fd; reopen `.live` with
     `O_CLOEXEC|O_NOFOLLOW`; try `LOCK_EX|LOCK_NB` on the new fd;
  3. verify header generation/anchor/.live nonces match this handle;
  4. if EX and nonce match, unlink; otherwise leave;
  5. release namespace lock.
  `Drop`/`close` never hangs or panics; skipped cleanup is left to the next
  `connect`. A timed-out cleanup leaves a holder-free object until the next
  `connect` or `remove` of that name; `remove` of a holder-free object unlinks
  it, and residency is bounded by the number of names. All internal fds,
  including namespace/`.live` opens and last-close reopens, use `O_CLOEXEC`;
  an allowed `exec` cannot carry a lock into an unrelated program. Test that
  exec releases inherited locks.
- A forked child's stale-epoch `Drop` only unmaps/closes inherited fds; no
  cleanup, no `.live` `LOCK_UN`.
- `remove` is idempotent on `NotFound`. Sidecars are never unlinked online.

### macOS verified behavior

- Names <= 31 bytes; longer `ENAMETOOLONG`.
- `ftruncate` once; second `EINVAL`.
- `st_size` rounds to 16 KiB; check `st_size >= total_bytes`.
- `flock`/`fcntl` on shm fd unsupported; regular sidecars used (test anchor).
- `fchmod` on shm fd unsupported; owner-bit check.
- 16-byte cross-process atomics and distinct mappings verified locally.
- POSIX shm is not Linux `/dev/shm`; backing-store exhaustion can SIGBUS.
- Anchor persistence in the user's Application Support path must be tested;
  a swept/replaced anchor fails closed via nonce mismatch.

## 7. Algorithms, invariants, and ordering

### Send

```
try_send(data, len):
  if len > slot_size: TOO_LARGE (before reserve/copy)
  if len == 0: no memcpy
  reserve; copy at most cap; publish

try_reserve():
  slot = freeq.pop()                  # EMPTY->NO_BUFFER; EXHAUSTED->EXHAUSTED
  if slot >= slots: CORRUPT
  return (slot, &slots[slot], slot_size)

publish(ticket, len):
  if ticket.owner != channel or ticket.slot >= slots: INVALID (do not consume)
  if len > slot_size: recycle; return TOO_LARGE
  desc = (len << 24) | slot
  status = dataq.push(desc)
  if status == FULL: leak; return CORRUPT
  if status == EXHAUSTED: recycle; return EXHAUSTED
  return OK
```

### Receive and release

```
try_recv():
  desc = dataq.pop()                  # EMPTY / EXHAUSTED
  if EMPTY and removed:
      desc = dataq.pop()              # second observation; may be a message
      if EMPTY: return REMOVED
  slot = desc & SLOT_MASK             # 24-bit mask, never capacity mask
  len = desc >> 24
  require slot < slots and len <= slot_size
  return token

release(token):
  status = freeq.push(token.slot)
  if status != OK: leak; return status   # FULL here is CORRUPT
```

`Removed` is two observations (empty, then retirement), not a joint snapshot.
A pre-retirement reservation may publish after it; it is nonterminal until
producer quiescence.

### Handoffs

1. **Data**: producer payload writes -> dataq push (release/seq_cst cell CAS)
   -> dataq pop (acquire/seq_cst) -> consumer payload reads.
2. **Reuse**: consumer last payload read -> freeq push (release) -> freeq pop
   (acquire) -> next producer payload writes.

Both are program order plus kernel atomics; machine refinement and
cross-process coherence are TCB.

### Capacity and token disposition

`F + R + D + M + L = slots`; transitions at the successful cell CAS.

| Event | Transition |
|---|---|
| reserve OK | F -> R |
| publish OK | R -> D |
| publish TOO_LARGE | attempt R -> F; else R -> L; consumed |
| publish EXHAUSTED | attempt R -> F; else R -> L; consumed |
| publish FULL / corrupt descriptor | R -> L; CORRUPT |
| cancel | attempt R -> F; else R -> L; consumed |
| receive OK | D -> M |
| receive corrupt descriptor | D -> L; CORRUPT |
| release OK | M -> F |
| release FULL/corrupt | M -> L; CORRUPT |
| invalid/wrong-owner ticket | no transition; ticket remains with caller |
| Removed/Forked at entry | no transition; caller owns/leaks |
| Drop failure | leak silently; never panic |

`EXHAUSTED` is per queue and terminal for that queue's future **pushes**; pops
may still drain, and a pop returns `EXHAUSTED` at its own read horizon, not
merely because pushes exhausted. `FULL` for a valid token is corruption.
`F = 0` may be transient; permanent only if all slots leak or a queue exhausts.
Production horizons are `2^63 - capacity`; a test-only horizon parameter
exercises tiny independent horizons, and seed tests require
`free_limit >= slots`.

Ordering: data FIFO is publication order; free order irrelevant; seq_cst cell
CAS + acquire/release hints; stale hints helped. Designed lock-free; not
machine-proved. On non-LSE arm64, the 16-byte atomic load is an LL/SC
writeback. Two producers targeting the same cell can invalidate each other's
pending `stlxp`, and the marker-only pre-check does not avoid the full load on
the CAS-needed path. A marker/payload split read (64-bit marker acquire, then
64-bit payload only when the marker requires a CAS; the 16-byte CAS revalidates)
is required before claiming non-LSE progress; until that lemma is proved and
4P4C hardware evidence passes, non-LSE is explicitly **experimental and not
claimed lock-free**. A passing stress test does not rule out the livelock
schedule.

## 8. Crash and delivery semantics

- Killed before publish: reservations leak; no descriptor visible.
- Killed after the publish CAS: message may be delivered even if the sender did
  not observe success.
- Killed after receive before release: message lost, slot leaked.
- One kill can leak multiple slots (multiple outstanding tokens).
- While a peer remains live, leaked capacity is not reclaimed. Last clean
  close attempts unlink; after a crash, the next `connect` reclaims the whole
  stale channel when the anchor/nonce/ownership prefix authenticate.
- If a holder crashes during an attach that saw EX fail, the connector may
  continue a generation with leaked capacity; it does not create a parallel
  generation.
- No publication hole; stale hints helped.
- At-most-once per published descriptor; no retry deduplication; sender may not
  observe delivery.

## 9. Trust, safety, and Rust soundness

User-approved contract: safe `connect` under **protocol-conforming same-UID
peers**. Mode/owner checks prevent other users, not a same-UID debugger or a
buggy C peer. The docs say "sound under the protocol-conforming-peers
contract", not absolute soundness. A malicious/protocol-breaking peer is
outside the guarantee.

Within the contract:

- `Deref<[u8]>` over published, immutable-first storage is the exact boundary.
  Peers must never write a published payload or a live reservation.
- **All slot bytes must remain initialized for the channel lifetime.** New shm
  is zero. C/C++ peers must not copy indeterminate storage/padding into a slot
  or leave an uninitialized tail after reserve/cancel. Rust `send_with` exposes
  the entire slot as `&mut [u8]`; it may read stale but initialized bytes.
- Rust guards leak on panic/early return rather than publish partial data or
  double-release.
- `send_with` uses `FnOnce(&mut [u8]) -> (usize, T)` with `T` independent of the
  buffer borrow; a borrow cannot escape. `n > slot_size` cancels/recycles;
  `n == 0` valid. `Deref` tied to `&Message`.
- C `NULL/0` maps to an empty message without constructing a slice from null.
- A truncated/shrunken backing object can SIGBUS; a conforming peer can
  trigger this on macOS via sparse backing exhaustion. Documented failure mode.
- C exactly-once token, initialized-slot, and no-concurrent-close rules are
  preconditions; a close with an outstanding token abandons it with a slot
  leak. The C++ wrapper is stricter and aborts on close with a live message.
  Double release can break the partition; a buggy peer outside the contract.
- Fork: process-global epoch bumped by `pthread_atfork`; handles/tokens record
  it. In a child, inherited operations return `Forked`/leak; they must not use
  inherited views. `Deref` cannot revoke an already-borrowed slice. v1 requires
  `exec`/`_exit`; inherited fds pin locks until then. A stale-epoch `Drop` only
  unmaps/closes inherited fds; it never releases a slot, never does last-close
  cleanup, and never `.live` `LOCK_UN`. Raw `clone`/`syscall(fork)` and
  `dlclose` are unsupported/documented.
- Using a token/view after `close` is C/C++ use-after-free; Rust lifetimes
  prevent it for tokens/views that can still be used. A safe
  `mem::forget(message)` ends the borrow without releasing the slot; dropping
  the channel is then legal and the slot is a capacity leak. The close path
  tolerates abandoned tokens; only tokens/views that remain usable must not be
  used after close. Add a regression test. C++ message outliving channel is
  the same manual contract.

## 10. Verification plan

### Models and proofs

- Reuse the kernel theorems; cite finite-path results (`initial_fifo`,
  `initial_linearizable`, open operations at schedule end) for crash at any
  kernel event.
- `Mpmc/ShmLayout.lean` **and/or CBMC on actual C** `compute_layout`/
  `validate_header`: non-overlap, alignment, bounds, no overflow, validated
  header + slot_id < slots => payload inside mapping. C and model arithmetic
  must match; CBMC bounds disclosed.
- `Mpmc/Shm.lean`: two kernel instances in one interleaving; clients as state
  machines; `Claimed-unobserved` tokens; payload heap exclusive ownership;
  crash at kernel-event granularity; seed prefixes; exhaustion; independent
  horizons.
- Invariants: partition F/R/D/M/L; duplicate-free ids across freeq/dataq/tokens;
  descriptor validity; ticket linearity; payload immutability; FULL impossible
  for a valid token before horizon; cancel/release R/M->F or L once.
- Effects, not returns: successful pop/push transfer at the CAS even if the
  process dies before return. Compose events with client/payload transitions.
- Product-schedule lemma: project a two-queue interleaving onto two `GPath`s;
  state composition (Herlihy-Wing locality or event reuse).
- Namespace/anchor/.live protocol: model-check or randomized kill-schedule
  test; validated, not proved. Include in TCB.
- Replay scheduled concurrent Lean histories through C/Rust; bounded
  exhaustive wrapper exploration (2 slots, 2-3 threads, crashes on both sides)
  is corroboration, not proof.

### Atomics and kernel binding

- The Lean printer is changed so `kernel.inc` is a pure algorithm calling
  hand-written wrappers in `impl.h` for 16-byte cell load/CAS and 64-bit hint
  load/CAS. In-process selects the existing `__atomic` wrappers; IPC selects
  audited inline wrappers compiled with a `memory` clobber. `kernel.inc`, the CI
  drift check, the kernel-ABI hash, and `proof.md` TCB are updated together.
  A link/objdump check proves the IPC object cannot fall through to the
  in-process helpers or libatomic.
- IPC primitives:
  - x86-64: inline `lock cmpxchg16b` for strong whole-pair CAS and 16-byte load
    (load is RMW; mappings writable);
  - arm64 LSE: `caspal` (acquire-release pair CAS) with the required SC
    barrier; `atomic_abi` records the exact sequence;
  - arm64 baseline: `ldaxp`/`stlxp` loop for the 16-byte cell. A bare `ldaxp`
    observation is not a validated load; the loop retries reservation loss and
    validates a mismatch by successfully storing back the observed pair.
    64-bit hints use an `ldaxr`/`stlxr` loop with `clrex` on compare failure.
    Strong CAS; compiler operands/barriers audited.
- Audit initialization, 64-bit atomics, final linked C/C++/Rust paths; reject
  unaudited runtime dispatch. GCC aarch64 outlined atomics/runtime LSE dispatch
  rejected for shm (or `-mno-outline-atomics` with hook audit).
- `atomic_abi` is a compatibility bitset of single-copy-atomic, lock-free
  backends. Lock-based libatomic rejected. Mixed backends allowed only within
  tested classes; v1 tests shipped mixes.
- Gate CX16/LSE before create/attach; writable mappings.
- **Marker-only pre-check / split-read lemma** (before kernel-ABI freeze): the
  marker must lie entirely within one aligned 64-bit half of the 16-byte cell;
  a plain 64-bit acquire load observes either the old or new marker, never a
  torn value, against `cmpxchg16b`, `casp`, and `ldaxp`/`stlxp`; EMPTY/FULL/
  help decisions from a stale marker must be linearizable at some point inside
  the call. On CAS-needed paths, a 64-bit payload read after the marker is
  sound only if the 16-byte CAS revalidates it and published payloads are
  immutable; prove this split-read lemma before claiming progress. If it
  cannot be proved, fall back to the full 16-byte load and keep non-LSE
  experimental.
- Non-LSE reservation granule (ERG) can be as large as 2 KiB architecturally;
  hints, adjacent cells, and plain stores in the same granule can spuriously
  fail `stlxp`. The 4P4C non-LSE test must cover the real hardware's ERG, not
  only contention. Non-LSE lock-freedom is qualified until then.
- Real non-LSE cross-process atomicity/progress is a shipping gate. QEMU TCG
  is functional only; real ARMv8.0 hardware (Cortex-A72/Pi 4) required. Split
  reads remove polling writebacks, but ordinary payload stores can still share
  an exclusive-reservation granule with queue cells unless the 2 KiB guard is
  present; require both the split-read lemma and a progress argument covering
  this interference, not just a passing 4P4C test, before lifting the
  experimental qualification. If hardware is unavailable, report the gap and
  keep non-LSE experimental. A creator death before the ownership-prefix commit
  is a manual-recovery window; after the prefix it is automatically
  reclaimable. A diagnostic intent record never authorizes an unlink.

### Weak memory

- Both handoffs. GenMC with a reduced packed 64-bit cell abstraction, preserving
  non-wrapping markers, CAS/RMW, both handoffs, cancel-to-reuse, and
  stale-hint failure observations; state the abstraction. Add herd AArch64
  litmus tests if supported; otherwise use a 128-bit single-event abstraction.
  Payload litmus alone does not establish wrapper status semantics.
- C/compiler lowering remains TCB.

### Tests

1. API/geometry: trust opt-in, invalid names/configs, min/max, zero-length,
   ABI/kernel-abi mismatch, short/truncated object, stale known-magic version,
   foreign magic, nonce mismatch, permissions, umask, versioned C config, all
   statuses, and a forged/missing recovery witness.
2. Single-process: FIFO, wraparound, full/empty, reuse, release, cancel,
   `send_with` panic/HRTB, zero-copy lifetime, threads/Arc, remove drain.
3. Two mappings, one process: position independence; TSan blind spot.
4. Multi-process: N producers/M consumers, sequence + pattern/checksum over
   every byte, exactly-once, per-producer order, 64 B/4 KiB/1 MiB.
5. Chaos/faults: SIGKILL/SIGSTOP at reserve, CAS, hints, receive, release;
   2-slot exhaustion; leak bound by outstanding tokens; last-close unlink;
   reclaim after crash; hooks compiled out of shipped/benchmark builds.
6. Init/lifecycle: 32 concurrent connects; different `TMPDIR`/`XDG_RUNTIME_DIR`;
   creator killed after the diagnostic `creating` write but before
   `shm_open`, after `shm_open`, after `ftruncate`, after prefix-page
   fallocate, after prefix commit, and after magic; post-witness pre-prefix
   cases are recovered only with a matching object witness; pre-witness cases
   require manual recovery; post-prefix cases reclaim; full
   `/dev/shm` returns `NoSpace` with rollback; removed-before-unlink; `.live` held/free;
   anchor/.live replacement with live holders; two anchors/different locks
   computing the same shm key; `O_EXCL` `EEXIST` collision; last close during
   attach; fork/kill during EX→SH conversion; 10k iterations.
7. Bounded wrapper exploration: 2 slots, 2-3 threads, kernel events, crashes on
   both sides; checked against Lean invariants.
8. Cross-language: C/C++/Rust combos, golden layout/hash/ABI vectors, fork
   epoch, inherited token rejection, initialized-slot rules, C++ send_with
   exception cleanup.
9. Fuzzing: static malformed header/descriptor; attach/remove must error, not
   crash/OOB. Live trusted-peer mutation out of contract.
10. Sanitizers: ASan/UBSan; TSan in-process; Rust debug/release.
11. Platforms: Linux x86-64 GCC/Clang, Linux arm64 Clang, macOS arm64, QEMU
    Cortex-A72 non-LSE; real ARMv8.0 gap stated.
12. Trace replay and artifact atomic audit, including marker-only pre-check.

### Claim

> The queue kernel is Lean-checked within its existing finite SC kernel-event
> scope. An abstract slot-ownership/FIFO protocol and layout bounds are
> machine-checked under sequential consistency or bounded C verification. The
> C channel layer, OS mapping, cold-path lifecycle, init race, weak-memory
> refinement, 16-byte atomic lowering, cross-process coherence, and
> lock-freedom are validated by audits, tests, and fuzzing but are not proved.

Do not call the IPC layer "verified" without that qualification.

## 11. Performance design and optimization ladder

Baseline: packed descriptor; 128-byte stride; 64 KiB data alignment; two proven
queues; handle-local geometry; a read-mostly `removed` flag; caller-side
spin/yield; metadata prefault; payload faults on first use; Linux
`MADV_HUGEPAGE`; `mode_flags` for future SPSC/sharded.

First step: cross-process 4-operation prototype with real payloads, fixed pool
sizes, and matched working sets, before ABI/Lean freeze. Include a marker-only
64-bit acquire pre-check for EMPTY/FULL/help paths and measure it. If 64 B
misses:

1. tune descriptor/validation/field layout;
2. marker pre-check (if not already) and sharded free allocator with specified
   spurious `NoBuffer` and proof; a naive single-word bitmap lost in a probe;
3. per-sender pools (strands capacity, harder crash semantics);
4. LIFO/sharded free list (FIFO free queue cycles the whole pool and makes
   payload lines cold; LIFO changes reuse distance);
5. explicit SPSC mode (separate API, not silent MPMC weakening).

No optimization without correctness and the preregistered gate. On non-LSE,
RMW polling/progress is qualified until 4P4C hardware evidence.

## 12. Benchmark plan

- Payloads 64 B/4 KiB/1 MiB; 1P1C; broker 4P4C separate; iceoryx2 1P1C only.
  Aeron optional; if included it joins the Holm family.
- `send` vs `send_with`; descriptor-only vs checksum-every-byte; never credit
  descriptor-only as delivered bytes.
- Fixed pool sizes per payload, swept at fixed in-flight depth; report resident
  bytes/cache residency; 1 MiB pools small (4096 x 1 MiB = 4 GiB).
- Match outstanding loans, in-flight bytes, queue depth, backpressure, payload
  touches, memory footprint, CPU budget.
- Open-loop intended send times; common absolute offered rates plus saturation;
  total CPU-seconds per message and broker/driver CPU.
- Native macOS all contenders; fixed QoS class; record placement/full
  distributions; no affinity claim. Linux HVF secondary, not bare metal.
- iceoryx2 0.10.1: Rust primary (C++ FFI separate), lossless blocking delivery,
  overwrite disabled, matched subscriber buffer/discovery overhead; macOS
  secondary platform noted.
- Redis 7.0.15 / NATS 2.15.3 pinned (or record exact); Unix socket/loopback;
  NATS `max_payload` > 1 MiB; slow-consumer loss is a failed trial.
- 30+ paired runs or pilot-sized; paired/block bootstrap; Holm-adjusted
  confidence levels; primary endpoints and mutually exclusive verdict order
  (win first, non-inferior only if win fails, otherwise neither) preregistered
  and committed by hash/tag; `delta` > non-inferiority margin.
- Failed-trial rate gate and failure-inclusive reporting; with N=30 a 0.1%
  pair gate means any single failure disqualifies; success-only ratios are
  labelled conditional. Non-inferiority is not a win. No best-of.
- Misleading-win checks: descriptor-only vs checksum, drop vs block, mismatched
  depth/pool, best-of, ignored CPU, fan-out vs competing consumers, one-way
  without common clock, macOS-only result presented as Linux.

## 13. Risks and open questions

1. iceoryx2 1P1C is SPSC-like and near the control-plane floor; 64 B win at
   risk.
2. Live-peer capacity leaks cannot be reclaimed exactly; whole-channel reclaim
   after all peers exit, or clean last close.
3. Safe Rust rests on the user-approved protocol-conforming same-UID contract.
4. x86-64 16-byte loads are RMW; performance unmeasured.
5. macOS shm quirks: 31-byte names, one ftruncate, page-rounded size, no fd
   locks, sparse backing/SIGBUS; anchor persistence must be tested.
6. ABI permanence; kernel ABI hash and golden tests; kernel printer change for
   atomic hooks.
7. Virtualized benchmarks are not bare metal; x86 performance unclaimed.
8. Fork: inherited views/tokens/locks unusable; child must exec/_exit; stale
   Drop only unmaps/closes.
9. Real ARMv8.0 non-LSE hardware unavailable locally; QEMU functional only; if
   unavailable, mark non-LSE experimental.
10. 4P4C has no shared-memory competing-consumer comparator.
11. Sidecar accumulation; no online deletion in v1.
12. Anchor replacement, sidecar/prefix loss, and a creator death before the
    object witness (or after losing that witness) are manual recovery events.
    A death after the witness is handled by the explicit `mpmc_shm_recover`
    path only with a matching witness; after the prefix, crashes are
    automatically reclaimable. Intent records are diagnostic only.
13. Non-LSE progress is not claimed until the split-read lemma and real-hardware
    ERG test pass; until then it is experimental.

## 14. Implementation plan

1. Prototype first: cross-process 4-operation channel, real payloads, fixed
   pool sizes, marker-only pre-check, `mode_flags`; measure before ABI/Lean
   freeze.
2. C core: in-place initializer, persistent anchor/.live, bounded last-close
   cleanup, layout/ownership prefix, connect/reclaim/remove, trust opt-in,
   operations, generator-level atomic hooks with inline audited backend; C
   tests.
3. C++ RAII wrapper/status/zero-copy send; tests.
4. Rust FFI/safe API with trust opt-in, fork epoch, HRTB, lifetimes; tests.
5. Lean printer change; layout/ownership/composition, CBMC C arithmetic, trace
   replay; docs/design/proof.md exact claims/TCB.
6. Multi-process/chaos/init/lifecycle/bounded exploration/fuzz; QEMU non-LSE;
   CI.
7. Benchmark harness, pinned competitors, preregistered runs/results;
   optimization gate.
8. Docs: user guide, API, crash/trust/lifecycle, benchmarks, CHANGELOG/version.
9. Independent reviews; address material findings; repeat until no substantial
   feedback or only the user-approved trust contract remains. Squash into
   `main` only after approval.

All work stays on `dev/shm-multiprocess` until the user approves; nothing is
pushed or tagged before that.
