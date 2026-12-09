<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Shared-memory multi-process design

A named, same-machine, bounded MPMC channel built from two queue-kernel
instances; this page covers its layout, lifecycle, trust model, and verification
boundary.

## At a glance

| Property    | Design                                                                                                                                              |
| ----------- | --------------------------------------------------------------------------------------------------------------------------------------------------- |
| Transport   | Named, same-machine, bounded MPMC FIFO of fixed-size byte slots                                                                                     |
| Queues      | Two instances of the Lean-checked queue kernel (finite SC kernel-event scope)                                                                       |
| I/O         | Receivers read in place; producers write in place through a reservation or send with one copy                                                       |
| Trust       | Safe Rust `connect` requires protocol-conforming same-UID peers; this is not a sandbox                                                              |
| Not offered | Broker, network transport, blocking API, durability, acknowledgements, exactly-once delivery, or persistence across a gap with no live participants |

## Goals and non-goals

- One named namespace per scope on Linux x86-64/aarch64 and macOS arm64;
  C11, C++17, and safe Rust APIs with the same channel semantics.
- Ordinary processes communicate without a daemon, socket, or helper thread.
- Bounded MPMC with FIFO by publication order. A paused or dead producer
  holding a reservation cannot block the FIFO head; consumers may release
  out of order.
- `try_send`, `try_reserve`, `publish`, `cancel`, `try_recv`, and `release`
  take no locks, allocate nothing, make no explicit syscalls, and do not block
  on another process. Page faults and user callbacks are outside this claim.
- A crash can leak capacity or lose an in-flight message.
  - Under the peer contract it should not corrupt queue cells or leave the
    queue unusable; that behavior is tested and audited, not proved.
  - There is no online reclamation of leaked slots while a peer is live;
    reclaim is at generation granularity.
- Fixed-size slots are not a variable-size allocator. Use separate channels for
  different size classes; this API does not replace `mpmc_create` / `Queue`.
- Windows, 32-bit, big-endian, and targets without an audited lock-free 16-byte
  atomic backend are out of scope. See
  [non-LSE progress](#non-lse-progress).
- A replaced anchor or sidecar does not authorize automatic recovery.

## Public API

See the [Rust](../bindings/rust.md#shared-memory-api),
[C](../bindings/c.md#shared-memory-api), and
[C++](../bindings/cpp.md#shared-memory-api) binding pages for signatures,
examples, and error mappings. The
[C# binding](../bindings/csharp.md#shared-memory-api) wraps the same C channel.

| Surface       | Shape                                                                                                                                                                                                                                                                                         |
| ------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Configuration | Power-of-two `slots` in `[2, 2^24]`, `slot_size` in `[1, 1 GiB]`, and a 64 GiB default mapping cap (compile-time override). Payload length is `0..=slot_size`.                                                                                                                                |
| Lifecycle     | `connect` creates or attaches one bidirectional handle; `remove` retires the name; `recover` handles the explicit pre-prefix recovery window. `remove` is safe in Rust and has shared-namespace side effects.                                                                                 |
| Rust          | `Config::new(...).trust_peers(Peers::SameUid)` makes trust visible at the call site; without opt-in `connect` returns `TrustNotDeclared`. `Channel` is `Send + Sync` and can be shared with `Arc`.                                                                                            |
| Rust I/O      | `try_send` copies once; `send_with` reserves, calls the writer, and publishes or cancels. `try_recv` maps `EMPTY` to `Ok(None)`, delivery to `Ok(Some(Message))`, and `Exhausted`, `Removed`, `Corrupt`, and `Forked` to errors. A move-only `Message` reads in place and releases on `Drop`. |
| C             | Config is versioned by `size`, with `MPMC_SHM_PEERS_SAME_UID` required. Copy `send`, or use `try_reserve` → `publish`/`cancel`; use `try_recv` → `release`/`requeue` for in-place receive. All statuses have `strerror` text.                                                                 |
| C++           | Move-only channel and message wrappers use the C ABI. `connect` throws; non-blocking calls return statuses, with `send_with` also able to throw. `try_recv(out)` returns `INVALID` without changing an already-owning `out`.                                                                  |
| Getters       | `capacity()`, `slot_size()`, and `generation()` are informational; generation is a 128-bit nonce. No `free_slots_approx` or built-in `is_current`; an app-level `is_current` is a snapshot.                                                                                                   |

Callers spin or yield; a park helper can be added without an ABI change.

## Memory layout and ABI

| Offset from mapping base  | Contents                                                                            |
| ------------------------- | ----------------------------------------------------------------------------------- |
| `0`                       | 512-byte frozen ownership prefix.                                                   |
| `512`                     | Versioned channel header; `removed` is at `512 + 384 = 896`, on its own cache line. |
| `1024`                    | 64-byte object-bound recovery witness, after the prefix and header struct.          |
| `0..4096` (end exclusive) | Reserved first page, including prefix, header, and witness.                         |
| `65536` (`64 KiB`)        | Payload slots, page-aligned on 4/16/64 KiB systems.                                 |
| `dataq_off`               | Data queue: 384-byte kernel header + `128 * slots` bytes.                           |
| `freeq_off`               | Free queue: 384-byte kernel header + `128 * slots` bytes.                           |

```text
slot_stride = align_up(slot_size, 128)
data_off    = align_up(4096, 64 KiB)
queue_bytes = 384 + 128 * slots
dataq_off   = data_off + slots * slot_stride + 2048
freeq_off   = dataq_off + queue_bytes + 2048
total_bytes = freeq_off + queue_bytes
```

- Slots and queue offsets are 128-byte aligned. The extent includes padding and
  both 2 KiB guards; the arithmetic is checked for overflow, `off_t`, `size_t`,
  and the configured cap. At max slot count the queues alone occupy 4 GiB plus
  their headers.
- The guards separate payload from data queue and data queue from free queue. On
  architectures with exclusive-reservation granules (ERGs) up to 2 KiB, a
  conforming `send_with` payload write cannot share a granule with queue
  metadata.
- Slots contain raw payload, not lengths. A descriptor is
  `(length << 24) | slot_id`: 40 length bits, 24 slot bits, spare bits zero.
  Zero-length messages use the same format; decode the slot with the **24-bit
  descriptor mask**, never the capacity mask.
- Both kernel instances have capacity `slots`. Initialize dataq empty and seed
  freeq using real kernel pushes; direct seeding would invalidate the
  initial-state theorems.

### Identity and ready publication

The frozen prefix stores prefix magic and version, the exact public name bytes
and length, anchor nonce, `.live` nonce, generation nonce, and extents. Its magic
is stored last within the prefix with release ordering; a torn, uncommitted
prefix reads as no prefix.

| Record           | Fields and offsets (relative to record start)                                                                                                                                                                                       |
| ---------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Ownership prefix | `+0` magic, `+8` version, `+12` prefix size, `+16` name length, `+20` flags, `+24` name (200 bytes), `+224` anchor nonce, `+240` `.live` nonce, `+256` generation, `+272` total extent, `+280` header extent, `+288` reserved tail. |
| Recovery witness | `+0` magic, `+8` version, `+12` reserved, `+16` `.live` nonce, `+32` anchor nonce, `+48` public-name hash, `+56` checksum. Its location keeps prefix commit from destroying it.                                                     |

The versioned header carries the name, nonces, geometry and extents, version,
`abi`, `kernel_abi`, `kernel_abi64`, `mode_flags`, `atomic_abi`,
`creator_epoch`, and `removed`.

- Its separate `magic` is the ready word: the creator writes it with a release
  store **after** all fields and queues are initialized.
- Attachers hold the namespace lock and load magic with acquire ordering; magic
  detects a crash during initialization.

### Compatibility and validation

- The kernel/layout fingerprint hashes a reviewed compatibility digest pinned to
  the base live-channel value and explicit layout constants, not all of
  `impl.h`.
  - The rendered generated-text digest in `kernel.inc` tracks generated-file
    integrity only and is not an ABI input.
  - A generated-text-only change therefore does not reject live attach, while a
    reviewed kernel-semantic/ABI change updates the compatibility digest.
  - `atomic_abi` is a separate compatibility bitset. `mode_flags` leaves room
    for an explicit SPSC or sharded fast path without an ABI break.
- Header fields are untrusted. Attach recomputes offsets and stride from
  `(slots, slot_size)` and requires exact equality, then checks each queue's
  `capacity`, `limit = 2^63 - capacity`, `header_bytes`, and cell size against
  handle-local values.
- The kernel uses handle-local geometry; no hot-path shared geometry reads.
  Free IDs and descriptors are bounds-checked before pointer arithmetic.
- A known-magic object of an unknown header version may be reclaimed only after
  exact frozen-prefix authentication. Older formats without the prefix would
  require explicit supported decoders; unsupported formats are not guessed.

## Names, identity, and coordination

### Namespace and anchor

| Item             | Rule                                                                                                                                                                                                                                       |
| ---------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Public name      | 1..200 bytes; no `/` or NUL; not `.` or `..`.                                                                                                                                                                                              |
| Name hash        | FNV-1a 64 over public name bytes, UID (8 bytes little-endian), exact anchor-path bytes, and the namespace discriminator. Linux uses boot ID + `/dev/shm` mount identity (`st_dev` and directory inode); macOS uses boot UUID.              |
| POSIX shm name   | `/m<uid-hex><hash-hex>`: 8 lowercase UID hex digits and 16 lowercase hash hex digits, 26 bytes total (macOS limit 31).                                                                                                                     |
| Sidecars         | `<key>.lock` and `<key>.live` beside the anchor use the same internal name key (without `/`). A public-name hash collision shares locks and is resolved by the exact ownership prefix, never by splitting locks.                           |
| Shm access       | Mode `0600`; Linux uses `fchmod`, macOS checks owner bits. Attach requires `st_uid == geteuid()` and no group/other bits; other-user pre-creation yields `Permission`/`NameCollision`.                                                     |
| Anchor path      | `<home>/.mpmc/anchor` on Linux; `<home>/Library/Application Support/mpmc/anchor` on macOS. Use `getpwuid_r(geteuid())` with caller-owned storage, retrying `ERANGE`; ignore `TMPDIR`, `XDG_RUNTIME_DIR`, and `HOME`.                       |
| Anchor access    | Persistent per-user regular file, not in a swept temp directory. Directory `0700`, file `0600`, owner `euid`, `nlink == 1`, `O_CLOEXEC\|O_NOFOLLOW`; fail closed if unavailable.                                                           |
| Local filesystem | Require local backing (Linux `statfs`, macOS `MNT_LOCAL`); do not trust `flock` on network filesystems. NFS and non-local backing reached through bind mounts fail closed. This is a filesystem check, not a general bind-mount detector.  |
| Nonces           | 128-bit random generation and anchor nonces. Initialize the persistent anchor under `flock` before any channel creation; readers take at least `LOCK_SH` or retry on a short/zero file. Store the anchor nonce in every prefix and header. |

### Scope and anchor identity

**Scope is the pair (anchor, shm mount).** Sharing requires identical hashed
anchor-path bytes, the same anchor nonce, and the same shm mount.

- Different path strings to one anchor can create separate scopes and
  independent channels with the same public name; a deployment requiring one
  global name must share all three inputs.
- The anchor **path**, not its nonce, enters the shm-name hash, so replacement
  at the same path fails closed at the same name rather than creating a parallel
  generation.
- Distinct anchors with the same shm key also fail closed on exact prefix
  authentication.
- A sandbox or daemon whose home resolves differently cannot join the scope; an
  inaccessible home fails closed.

### Locks and `.live` authority

| Lock or check       | Role                                                                                                                                                                                                                      |
| ------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Namespace `LOCK_EX` | Serializes create, attach, remove, reclaim, and recover. `flock` uses `LOCK_NB` with bounded backoff and handles `EINTR`; namespace release uses explicit `LOCK_UN`.                                                      |
| `.live` `LOCK_SH`   | Held for each handle lifetime. Release the handle's lock only by `close()`, never by `LOCK_UN` on its fd.                                                                                                                 |
| `.live` `LOCK_EX`   | Liveness probe: `EWOULDBLOCK` means holders exist. Exclusive ownership is required for creation, reclaim, or unlink.                                                                                                      |
| File identity       | Compare `fstat(fd)` and `fstatat(dirfd, name)` around `flock`; retry on mismatch when opening and fail closed if a locked authority has changed. Same-UID replacement after the final check is outside the peer contract. |
| Internal fds        | Anchor, namespace, `.live`, and last-close reopens use `O_CLOEXEC\|O_NOFOLLOW`; an allowed `exec` cannot carry a lock into an unrelated program. Sidecars persist and are not removed online.                             |

`.live` holds `{nonce, state, name_hash, checksum}`. Under EX the creator writes
it once, before `shm_open`, with a fresh nonce, the intended public-name hash,
and `state=creating` (`CREATING`).

- The state is diagnostic and never authorizes an unlink on its own: intent is
  not object ownership.
- The record is not rewritten while the generation is named, so a crash cannot
  tear a record rewrite after the prefix commits.
- A reader retries a short/zero record under `LOCK_SH`; an unauthenticated
  record still fails closed.

| Object state                                         | Authority for `connect`, `remove`, and last close                                                                                                                               |
| ---------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| No object, any `.live` content                       | Under EX, `connect` may overwrite the `.live` nonce and create. A crash before `shm_open` or between reclaim unlink and create cannot block creation.                           |
| Exact prefix plus matching anchor and `.live` nonces | Proceed with the requested operation's liveness, identity, and readiness checks. When using the ready header, require it to agree with the prefix.                              |
| Prefix missing, empty, short, or unauthenticated     | No automatic mark or unlink. Use explicit `mpmc_shm_recover` only in its witness window; otherwise manual recovery. An intent record alone cannot distinguish colliding scopes. |
| Anchor/`.live` mismatch or wrong name                | Fail closed; no mark, reclaim, or unlink. Nonce/format failures report `Mismatch`/`VersionMismatch` as applicable; replacement requires manual recovery.                        |
| Foreign magic                                        | Fail closed; no mark, reclaim, or unlink.                                                                                                                                       |

## Connect, reclaim, remove, and recover

Ready objects and queued messages survive while a handle remains open, subject
to normal consumption. With no live holders, `connect` reclaims a ready object
whose ownership authenticates instead of reopening its messages.

### Connect and create

| State or event                                                        | Result                                                                                                                                                                                                               |
| --------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Entry                                                                 | Validate name/config/trust before opening objects. Acquire namespace `LOCK_EX` with a deadline; no conforming live initializer remains to wait for after acquisition. Open and validate `.live`, then probe EX.      |
| `.live` EX fails (`EWOULDBLOCK`); ready, compatible, not removed      | Validate owner, extent, readable header, nonces, exact identity, and geometry/ABI; attach, take `.live` SH, then release namespace EX.                                                                               |
| EX fails; ours-magic, version/ABI incompatible                        | `VersionMismatch`, not retryable `Busy`.                                                                                                                                                                             |
| EX fails; missing, retired, or stale (unready)                        | `Busy` is retryable and distinct from lock timeout; malformed metadata fails validation.                                                                                                                             |
| Last holder closes or crashes after EX fails                          | The failed EX probe reserves the attach path. A successful attach preserves that generation and may continue with leaked capacity, including when the closer skipped cleanup after timing out on the namespace lock. |
| `.live` EX succeeds; existing object with authenticated frozen prefix | Reclaim even if unready or known-magic with incompatible header version/ABI. Require exact name, anchor nonce, `.live` nonce, generation, and extent as applicable; unlink and create fresh.                         |
| `.live` EX succeeds; prefix missing/empty/short or identity fails     | Fail closed; do not unlink or map a short, wedged macOS object. Explicit recovery requires a matching object-bound witness.                                                                                          |
| No object under EX (or reclaim completed)                             | Create exclusively. Never initialize an existing object.                                                                                                                                                             |
| `shm_open(O_CREAT\|O_EXCL)` hits `EEXIST`                             | Another creator won the name. Return `NameCollision`; do not treat it as proof of a different scope. Require validation before any subsequent attach.                                                                |

Creation ordering, with namespace EX and `.live` EX held:

| Step                           | Action                                                                                                                                                             |
| ------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| 1. Record and size             | Write the diagnostic `.live` record **once**, then `shm_open(O_CREAT\|O_EXCL)` and a single `ftruncate(total)`.                                                    |
| 2. Reserve first page on Linux | `posix_fallocate(fd, 0, 4096)` through the fd **before touching any mapping**; a full `/dev/shm` returns `NoSpace` rather than SIGBUS when writing the witness.    |
| 3. Witness                     | Map the first-page region and write the 64-byte witness at offset `1024` before committing the prefix.                                                             |
| 4. Prefix and extent           | Map the header; commit the frozen prefix; on Linux reserve the remainder with `posix_fallocate(fd, 4096, total-4096)`. Roll back on allocation failure.            |
| 5. Ready                       | Initialize the header and queues; seed freeq with kernel pushes; publish header `magic` last.                                                                      |
| 6. Commit                      | Downgrade EX→SH while holding namespace EX, without rewriting `.live`; release the namespace lock.                                                                 |
| Failure before commit          | Roll back only the object this call successfully created (`created_by_us`), not a pre-existing object; leave the `.live` record for the next creator to overwrite. |

### Retirement and last close

`remove` validates owner/mode, readable extent, nonces, and the exact prefix
under namespace EX. It never marks or unlinks a wrong-name, foreign-magic, or
nonce-mismatched object.

| State or event                                                 | Result                                                                                                          |
| -------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------- |
| No object                                                      | `NotFound`; removal is idempotent.                                                                              |
| Ready, compatible, authenticated; `.live` EX fails             | Set `removed` with a release store; leave the name linked. Even the caller's own handle holds SH and blocks EX. |
| Ready, compatible, authenticated; `.live` EX succeeds          | Set `removed`, then unlink immediately.                                                                         |
| Authenticated but unready or incompatible; `.live` EX succeeds | Unlink directly without writing the version-specific `removed` field.                                           |
| Incompatible with holders; unready with holders                | `VersionMismatch` for version/ABI incompatibility, `Busy` if unready; no mark.                                  |
| Missing or unauthenticated prefix                              | Fail closed. Only explicit recovery with an exact witness can unlink a pre-prefix object through the library.   |

| Close event                                                    | Result                                                                                                                                                                                        |
| -------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Try namespace `LOCK_EX` with `LOCK_NB` and a 4 ms retry budget | On timeout, skip cleanup (not an error), close `.live`, unmap, and return. `close`/`Drop` never hangs or panics.                                                                              |
| Namespace EX acquired                                          | Close the handle's `.live` SH fd; reopen `.live` with `O_CLOEXEC\|O_NOFOLLOW` and try `LOCK_EX\|LOCK_NB` on the reopened fd.                                                                  |
| `.live` EX acquired                                            | Check the reopened `.live` inode and the named shm inode against the handle. Validate prefix and header, including generation/anchor/`.live` nonces; unlink only the handle's own generation. |
| EX fails or identity differs                                   | Leave the object in place. Release namespace EX on exit.                                                                                                                                      |
| Cleanup skipped                                                | A holder-free object can remain until `connect` or `remove` of the same name; residency is bounded by the number of names.                                                                    |
| Child closes a stale-epoch handle                              | Only unmap and close inherited fds; no slot release, last-close cleanup, or `.live` `LOCK_UN`.                                                                                                |

### Explicit and manual recovery

`mpmc_shm_recover` takes namespace EX and requires `.live` EX. It checks
owner/mode/extent, a valid `CREATING` record for the intended name, no committed
prefix magic, and the exact object-bound witness: checksum and format valid,
`.live` nonce, anchor nonce, and public-name hash all match.

| Recovery state                                                                       | Result                                                                                                                           |
| ------------------------------------------------------------------------------------ | -------------------------------------------------------------------------------------------------------------------------------- |
| Exact witness, no committed prefix, no holders                                       | Revalidate the named object, then unlink it. This is not an automatic retry of `connect`.                                        |
| Name absent or `.live` held                                                          | `NOT_FOUND` or `BUSY`, respectively.                                                                                             |
| Witness absent, foreign, or mismatched                                               | `MISMATCH`; leave object in place. No intent-only unlink.                                                                        |
| Committed prefix magic                                                               | `CORRUPT` from the pre-prefix call; use `remove` for an authenticated generation.                                                |
| Pre-witness object, lost/rewritten witness before prefix, or replaced sidecar/anchor | Manual recovery. Stop participants and delete the shm object plus its `.live`/lock sidecars; reinitialize the anchor if corrupt. |

### macOS constraints

- POSIX shm names over 31 bytes fail with `ENAMETOOLONG`. A second `ftruncate`
  fails with `EINVAL`; `st_size` rounds to 16 KiB, so require
  `st_size >= total_bytes`, not equality.
- Shm fd `read`/`pread` are unavailable: check `st_size >= 4096`, map the
  4096-byte header for validation, then remap the full extent for attach.
  `flock`/`fcntl` on shm fds are unsupported; use regular sidecars.
- `fchmod` is unsupported on shm fds; check owner bits. Sparse backing can raise
  SIGBUS on a prefix-page touch or other mapping access when full. Explicit
  pre-prefix recovery applies only if the witness survives.
- Local testing exercised 16-byte cross-process atomics and distinct mappings.
  Anchor persistence in Application Support needs platform testing; a
  swept/replaced anchor fails closed on nonce mismatch.

## Send, receive, and handoff

| Operation | Kernel effect and status                                                                                                                                                                                                                                      |
| --------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Copy send | Reject `len > slot_size` (`TOO_LARGE`) before reserve/copy. Otherwise reserve, copy at most capacity, and publish; skip `memcpy` for zero length (`NULL/0` is valid in C).                                                                                    |
| Reserve   | Pop freeq: `EMPTY` → `NO_BUFFER`; `EXHAUSTED` propagates. Out-of-range slot → `CORRUPT`; otherwise return ticket, writable slot pointer, and `slot_size`.                                                                                                     |
| Publish   | Wrong owner or out-of-range slot → `INVALID`, without consuming the legitimate ticket. An oversized length consumes the ticket, attempts recycle, and returns `TOO_LARGE`. Otherwise push the packed descriptor to dataq; see token disposition for failures. |
| Receive   | Pop dataq and propagate `EXHAUSTED`. For a descriptor, require `slot < slots` and `len <= slot_size` before returning an in-place token; a bad descriptor is consumed and returns `CORRUPT`.                                                                  |
| Release   | Recycle by pushing the slot to freeq. Failure leaks the slot; `FULL` is `CORRUPT`.                                                                                                                                                                            |

Sends and reservations check the atomic, read-mostly `removed` flag with acquire
ordering at entry and return `Removed` if it is set. A reservation admitted
before retirement may still publish; `release` still recycles.

On receive, `Removed` means **two observations**: a pop returned empty, then
retirement was observed.

- The receiver makes one more pop: deliver if it succeeds, return `Removed` if
  it is empty, otherwise propagate the error.
- This is not a joint snapshot or a terminal result; final drain requires
  publisher and requeuer quiescence.

| Handoff | Ordering                                                                                                        |
| ------- | --------------------------------------------------------------------------------------------------------------- |
| Data    | Producer payload writes → dataq push (release/seq_cst cell CAS) → dataq pop (acquire/seq_cst) → consumer reads. |
| Reuse   | Consumer's last read → freeq push (release) → freeq pop (acquire) → next producer writes.                       |

The handoffs rely on program order and kernel atomics; machine refinement and
cross-process coherence are in the trusted computing base (TCB). Cell CAS is
seq_cst; hints use acquire/release and stale hints are helped.

## Capacity and token disposition

`F + R + D + M + L = slots`: free, reserved, queued, received, and leaked. A
successful cell CAS transfers ownership even if the process dies before
observing the result; the free queue's order does not affect the data FIFO.

| Event                                 | Disposition                                                                                      |
| ------------------------------------- | ------------------------------------------------------------------------------------------------ |
| Reserve `OK`                          | `F → R`.                                                                                         |
| Publish `OK`                          | `R → D`; consumes the ticket.                                                                    |
| Publish `TOO_LARGE` or `EXHAUSTED`    | Attempt `R → F`; else `R → L`; consumes the ticket and returns the original status.              |
| Publish `FULL` / corrupt              | `R → L`; consumes the ticket and returns `CORRUPT`.                                              |
| Cancel                                | Attempt `R → F`; else `R → L`; consumes the ticket.                                              |
| Receive `OK`                          | `D → M`.                                                                                         |
| Receive corrupt descriptor            | `D → L`; `CORRUPT`, no guessed recycle.                                                          |
| Release `OK`                          | `M → F`; consumes the message.                                                                   |
| Release `FULL`/corrupt or `EXHAUSTED` | `M → L`; consumes the message and returns `CORRUPT` or `EXHAUSTED`.                              |
| Requeue `OK`                          | `M → D` at the tail with the same payload and length; consumes the message.                      |
| Requeue `FULL`/corrupt or `EXHAUSTED` | `M → L`; consumes the message and returns `CORRUPT` or `EXHAUSTED`; never falls back to release. |
| Invalid/wrong-owner token             | `INVALID`; no transition; legitimate token remains with caller.                                  |
| `Removed`/`Forked` at entry           | No transition; caller owns/leaks any token.                                                      |
| Drop fails to recycle                 | Leak silently; never panic.                                                                      |

`EXHAUSTED` is per queue and terminal for future **pushes** to that queue. Pops
can still drain and return `EXHAUSTED` at their own read horizon, not merely
because pushes exhausted. `FULL` for a valid token is corruption.

`F = 0` can be transient (`NoBuffer`), becoming permanent only if all slots leak
or a queue exhausts. Production horizons are `2^63 - capacity`; test-only
parameters exercise tiny independent horizons, with `free_limit >= slots`
required for seeding.

## Crash and delivery semantics

| Crash point or event                                  | Result                                                                                                                                                                      |
| ----------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| After `.live` write, before successful `shm_open`     | No new object; next creator can overwrite the record under EX.                                                                                                              |
| After `shm_open`, before a complete witness           | Unauthenticated empty/partial object; manual recovery (including death after `ftruncate` or Linux prefix-page reservation if the witness is not yet present).               |
| After the witness, before prefix commit               | Explicit recovery only, with the matching witness and creating `.live` record. A lost/rewritten witness requires manual recovery.                                           |
| After prefix commit, before ready magic               | Next holder-free `connect` automatically reclaims if anchor, nonce, and frozen prefix authenticate.                                                                         |
| After ready magic or after retirement, before unlink  | Ready/retired generation remains named. It can be reclaimed with authenticated ownership once there are no holders.                                                         |
| After reclaim unlink, before create                   | No object; next holder-free creator can create anew.                                                                                                                        |
| Producer killed before publish CAS                    | Reservation leaks; no descriptor or publication hole.                                                                                                                       |
| Producer killed after publish CAS                     | The message may be delivered even if the sender did not observe success.                                                                                                    |
| Consumer killed after receive CAS, before release CAS | In-flight message is lost; the slot leaks.                                                                                                                                  |
| One process dies holding several tokens               | It can leak multiple slots, bounded by outstanding tokens.                                                                                                                  |
| Holder dies during attach after EX failed             | An attaching peer can preserve the generation with leaked capacity; it does not create a parallel generation.                                                               |
| Peer remains live / last holder exits                 | No live-peer leak reclamation. Last clean close attempts bounded unlink; after a crash the next holder-free `connect` can reclaim the whole authenticated stale generation. |

### Delivery and requeue

Delivery is **at most once per published descriptor**, with no retry
deduplication. A sender may not observe delivery; queue effect and caller
observation are distinct.

`requeue` is a cooperative, non-copying retry: the same descriptor becomes a new
tail publication event, so the same logical message can be delivered more than
once and external side effects may be duplicated.

- It is not a crash recovery mechanism.
- A consumer that dies before requeue loses its message and leaks the slot for
  that generation. A paused consumer is not reclaimed.
- There is no acknowledgement protocol and no exactly-once delivery.

### Generation fence

`remove_if_generation` adds a generation fence for cooperating supervisors.

- It checks the authenticated generation under the existing namespace lock and
  fails closed on an unready or incompatible object; a stale generation leaves a
  replacement untouched.
- It does not make lifecycle operations lock-free and does not defend against an
  external process replacing the name while the namespace lock is held.

### Atomic backend observation

`mpmc_shm_atomic_backend_class()` reports the compiled atomic backend after the
runtime CPU gate: x86-64 CX16, arm64 LSE, the experimental LL/SC path, or
unavailable. It is an observation, not a lock-freedom proof.

## Trust, safety, and Rust soundness

Safe Rust `connect` is sound **under the protocol-conforming same-UID peers
contract**. Owner/mode checks keep out other users, not a same-UID debugger or a
buggy C peer. A malicious or protocol-breaking same-UID process is outside the
safety guarantee.

- Peers use the API and never forge tokens, mutate shared metadata, or write a
  published payload or another token's live reservation. Rust exposes a
  published immutable byte slice, with `Deref` tying it to `&Message`; the
  message borrows its channel, preventing unmap while the view is usable.
- **All slot bytes remain initialized for the channel lifetime.** New shm is
  zeroed; C/C++ peers must not copy indeterminate storage/padding or leave an
  uninitialized tail after reserve/cancel. Rust `send_with` exposes the whole
  slot as `&mut [u8]`, which may contain stale initialized bytes.
- Rust `send_with` takes `FnOnce(&mut [u8]) -> (usize, T)` with `T` independent
  of the buffer borrow (HRTB), so that borrow cannot escape. Zero publishes an
  empty message; an oversized length or panic attempts recycle, otherwise leaks
  rather than publishing partial data or releasing twice.
- C tickets carry handle and slot; messages carry `owner`, `slot`, `len`, and
  non-NULL `data` even for empty messages. `release` clears `owner`/`data`.
  `NULL/0` send does not construct a slice from null.
- Exactly-once token disposition, initialized slots, and no concurrent close
  with use of the same handle are C preconditions. A stale in-range token cannot
  be authenticated, and double release can break the partition. Closing with an
  outstanding C token abandons it and leaks its slot; never use it again.
- A C++ message references the stable `mpmc_shm*`, not the movable wrapper; no
  C++ object lives in shared memory. RAII cancels when `send_with` throws;
  recycle failure leaks. The wrapper's outstanding-message count aborts on close
  with a live message; using a view after close is a lifetime violation.
- Rust `mem::forget(message)` can end the borrow without releasing the slot;
  closing the channel is then legal and leaks the slot for that generation. The
  close path tolerates abandoned tokens.
- A truncated or shrunken object can SIGBUS. A conforming peer can also
  encounter SIGBUS on macOS through sparse backing-store exhaustion.

### Fork and exec

`pthread_atfork` bumps a process-global epoch; handles and their tokens are bound
to it. Child operations on inherited handles/tokens return `Forked` or leak;
inherited views must not be used, and `Deref` cannot revoke a slice already
borrowed.

After multithreaded `fork`, the child must `exec`/`_exit`; inherited fds pin
locks until then. A single-threaded child can close the inherited handle and
connect again; stale-epoch close performs only fd close/unmap. Raw
`clone`/`syscall(fork)` and `dlclose` are unsupported.

## Verification plan and boundary

See [the proof scope and TCB](proof.md) and
[source-level checks and bounds](../operations/verify.md).

Lean checks the kernel and abstract channel protocol under sequential
consistency (SC); CBMC checks selected C code under its stated bounds and
assumptions. Neither proves the end-to-end IPC layer.

### Lean and CBMC

- Reuse the finite SC kernel-event theorems (`initial_fifo`,
  `initial_linearizable`) with open operations at schedule end when reasoning
  about a crash at any kernel event. These theorems do not prove the printer,
  generated C, or progress.
- `Mpmc/ShmLayout.lean` checks alignment, non-overlap, bounds, arithmetic, and
  that a valid descriptor in validated geometry places the payload within the
  extent. CBMC checks production C layout arithmetic over the full 64-bit
  geometry input domain; equality of the model and C arithmetic and the
  connection to actual header validation are separate obligations.
- `Mpmc/Shm.lean` checks the abstract SC slot partition, duplicate-free IDs,
  descriptor validity, ticket linearity, immutable published payload, data FIFO,
  impossibility of `FULL` for a valid token before the horizon, and each
  cancel/release disposition (recycle or leak once).
- The slot model assumes push/pop effects and per-queue horizons; it does not
  prove that the generated C kernel implements them. It models successful
  abstract effects, not kernel failure return codes or whole operations with
  crashes between kernel events.
- The abstract free queue prepends recycled IDs and starts its push count at
  zero; C appends recycled IDs and spends `slots` pushes seeding. Free-slot
  selection, seed prefixes, and concrete horizon refinement are not proved.
- A two-queue composition proof would project a product interleaving onto two
  `GPath`s and compose the kernel effects with client/payload state machines,
  including claimed-but-unobserved tokens, crashes at kernel-event granularity,
  exhaustion, and independent horizons. The abstract model is not that proof.
- CBMC checks the public-name validator over its length domain and the in-place
  initializer and one FIFO schedule at capacity 2 (unwind 3 and 5,
  respectively). The bounded checks assume SC atomic-hook contracts and a
  successful platform capability probe; they do not check the shipped atomics.

### Atomics and weak memory

Generated `kernel.inc` calls hand-written 16-byte cell load/CAS and 64-bit hint
load/CAS hooks. The in-process selection uses `__atomic` wrappers where
applicable; IPC uses audited inline hooks with a compiler `memory` clobber.

Keep the generated kernel, CI drift check, kernel-ABI fingerprint, and proof TCB
aligned. Link/disassembly checks rule out fallback to in-process helpers or
libatomic; they do not establish memory-model correctness.

| Backend        | IPC primitives                                                                                                                                                                                                                                                   |
| -------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| x86-64         | `lock cmpxchg16b` for strong whole-pair CAS and 16-byte load; the load is an RMW and requires a writable mapping.                                                                                                                                                |
| arm64 LSE      | `caspal` provides acquire-release pair CAS, with the required SC `dmb ish` barrier; `atomic_abi` identifies the backend sequence.                                                                                                                                |
| arm64 baseline | `ldaxp`/`stlxp` retry loop for 16-byte loads and strong CAS. A bare `ldaxp` is not a validated load; accept it (or a CAS mismatch) only after successfully writing back the observed pair. 64-bit hints use `ldaxr`/`stlxr`, with `clrex` on comparison failure. |

- Gate CX16/LSE before create/attach as applicable and keep mappings writable.
  Audit initialization, 64-bit atomics, compiler operands/barriers, and final
  linked C/C++/Rust paths. Reject lock-based libatomic and unaudited runtime
  dispatch, including GCC aarch64 outlined atomics unless disabled and audited.
- `atomic_abi` admits compatible single-copy-atomic backends; allow mixed
  backends only within tested classes and test shipped mixes. Atomic-backend
  compatibility does not establish progress.
- Lean assumes SC. GenMC 0.20 incorrectly models pair CAS as mixed-size
  accesses, so no result is claimed for the shipped 16-byte operation. A reduced
  packed 64-bit GenMC model or AArch64 herd litmus (or a 128-bit single-event
  abstraction) must disclose what it models: non-wrapping markers, CAS/RMW,
  both handoffs, cancel-to-reuse, and stale-hint failure observations. Payload
  litmus alone does not establish wrapper statuses.
- C/compiler lowering, weak-memory refinement, 16-byte atomicity, and
  cross-process coherence remain TCB, as do POSIX mappings, `flock`, init races,
  fork/exec, `SIGBUS`, and name/recovery behavior. The C channel and OS
  lifecycle are audited and tested, not proved.

### Non-LSE progress

The hot path is designed to be lock-free in the sense of the queue kernel; there
is no machine-checked lock-freedom, wait-freedom, or liveness theorem.
**Non-LSE is experimental and not claimed lock-free:** its 16-byte LL/SC load
writes back, so two producers on one cell can invalidate each other's pending
`stlxp`.

- A marker-only pre-check by itself would not eliminate the full load on
  CAS-needed paths. A proof must show the marker fits in one aligned 64-bit
  half, its 64-bit acquire load sees an untorn old or new marker against each
  pair primitive (`cmpxchg16b`, `casp`, `ldaxp`/`stlxp`), and stale-marker
  EMPTY/FULL/help decisions are linearizable inside the call.
- On a CAS-needed path the split read loads the 64-bit payload after the marker;
  it relies on the 16-byte CAS revalidating the pair and published payload
  immutability. Without the lemma, use the full 16-byte load and keep the
  experimental qualification.
- An ERG can be as large as 2 KiB. Hints, adjacent cells, and plain stores in it
  can make `stlxp` fail; split reads remove polling writebacks, and the page
  layout's 2 KiB guards isolate payload writes from queue metadata.
- Lifting the qualification requires the unproved split-read lemma, a progress
  argument covering ERG interference, and passing cross-process 4P4C tests on
  real ARMv8.0 hardware (e.g. Cortex-A72/Pi 4), including its ERG behavior. QEMU
  TCG is functional only; a passing stress test does not rule out the livelock
  schedule. If hardware is unavailable, report the gap.

### Corroboration and regression tests

| Area                             | Status                                                                                                                                                                                                                                                                                                     |
| -------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| API and geometry                 | Implemented: trust opt-in, invalid names/configs, min/max geometry, empty/oversized payloads, permission/umask, versioned config, status mapping, ABI mismatch, truncated headers, malformed descriptors.                                                                                                  |
| Single process                   | Implemented: FIFO, wraparound, full/empty, recycle, cancel, remove/drain, threads/`Arc`, panic/HRTB and zero-copy lifetimes, including forgotten messages.                                                                                                                                                 |
| Cross-process and cross-language | Implemented: separate C, C++, and Rust API tests; N producers/M consumers; per-producer order; exactly-once observation in no-loss tests; body checks over 64 B/4 KiB/1 MiB; layout golden, ABI gate, C++ exception cleanup. Proposed: mixed C/C++/Rust process matrix and shared hash/ABI golden vectors. |
| Kill/stop and exhaustion         | Implemented: targeted lifecycle and held-token fault tests, 2-slot exhaustion, leak bounds, last-close unlink, crash reclaim. Proposed: SIGKILL/SIGSTOP at every hot-path CAS and hint site.                                                                                                               |
| Creation and recovery            | Implemented: test-hook crash points before/after the witness and prefix, exact-match recovery, forged/missing witness, ENOSPC injection; this is not a full `/dev/shm` fill.                                                                                                                               |
| Namespace and retirement         | Implemented: concurrent connects, stress iterations, retirement before unlink, held/free `.live`, sidecar/anchor replacement with live holders, foreign magic, collisions, `O_EXCL`/`EEXIST`, last close during attach.                                                                                    |
| Fork and exec                    | Implemented: epoch and inherited-token rejection, stale close, exec releasing inherited locks.                                                                                                                                                                                                             |
| Replay and exploration           | Implemented: C kernel-trace replay. Proposed: Rust replay of Lean histories and bounded wrapper exploration. Namespace/anchor/`.live` kill schedules remain TCB.                                                                                                                                           |
| Fuzzing and tooling              | Implemented: malformed header/descriptor tests, ASan/UBSan, in-process TSan, Rust debug/release, linked atomic artifact audits. Proposed: continuous fuzzing.                                                                                                                                              |
| Platforms                        | Implemented locally/CI where available: Linux x86-64 GCC/Clang, Linux arm64 Clang, macOS arm64; QEMU Cortex-A72 functional non-LSE checks. Real non-LSE hardware remains a gap.                                                                                                                            |

## Performance design

- A complete message cycle uses two queues and four ownership transfers at
  successful cell CAS operations. Packed descriptors, handle-local geometry, and
  a read-mostly `removed` flag keep metadata access small.
- 128-byte slot stride and 64 KiB data alignment keep a 64 B receive payload
  within one cache line. FIFO reuse cycles the whole pool, which can make payload
  cache lines cold; working-set size matters even at low in-flight depth.
- Compare copy send with reservation send at matched pool sizes, in-flight depth,
  and payload touches. Descriptor-only rate is not delivered byte throughput. See
  the [benchmark protocol](../../bench/shm/PROTOCOL.md).

## See also

- [Shared-memory channel](../concepts/shared-memory.md)
- [Proof](proof.md)
- [Verification boundary](../concepts/verification-boundary.md)
- [Fluent consumers](fluent-api.md)
- [Cooperative disposition](disposition.md)
- [Benchmark protocol](../../bench/shm/PROTOCOL.md)
