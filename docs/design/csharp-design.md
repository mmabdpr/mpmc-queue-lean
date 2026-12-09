<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# C# bindings design

How the .NET 11 / C# 15 projection wraps the C ABI safely: API shape, lifetime,
native loading, packaging, and tests.

## At a glance

| Item                | Design                                                                                                                                                                   |
| ------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Scope               | .NET 11 / C# 15 projection of the C ABI: the in-process bounded MPMC queue and the same-machine shared-memory channel. User guide: [`csharp.md`](../bindings/csharp.md). |
| Safety model        | Safe public C#: no `unsafe`, pointer, or `nint` member. Shared memory requires same-UID, protocol-conforming peers, declared with `ShmPeers.SameUid`.                    |
| Zero-copy mechanism | `scoped` `Span<byte>` / `ReadOnlySpan<byte>` callback parameters over the real mapped slot; `TState` is an ordinary generic.                                             |
| Lifetime mechanism  | Per-operation `SafeHandle.DangerousAddRef`/`DangerousRelease` lease, a one-way logical-disposed flag, `GC.KeepAlive`, no session finalizers.                             |
| Platforms           | macOS arm64, Linux x86-64, Linux arm64 (LSE). Other RIDs fail at first native use with a clear diagnostic.                                                               |
| Verification        | Managed, native, and process tests plus audits. No Lean theorem is claimed for C#; the session state machine is tested and audited, not formally verified.               |

The binding is a projection of the C ABI, not a second implementation. The C
kernel, the shared-memory protocol, its proofs, and its trusted computing base
remain the ones described in [`proof.md`](proof.md) and
[`shared-memory-design.md`](shared-memory-design.md).

## Goals and non-goals

### Goals

- Safe, idiomatic C# (`Span<byte>`, `scoped` callbacks, `Try` methods,
  `IDisposable`, `SafeHandle`, nullable references, source-generated
  `LibraryImport`): callers never write `unsafe`, use pointers, or marshal
  native structures.
- No hidden per-message allocation or payload copy on the zero-copy paths.
- A simple default API for the common case, plus a complete low-level path for a
  reservation or received message that must outlive one method call.
- Correct concurrent disposal and use-after-dispose behavior.
- Native assets built from the repository's own Bazel target; no copied kernel
  sources.

### Non-goals

- Replacing the Lean proof, proving the C# runtime, P/Invoke marshalling, or the
  native shared-memory protocol, or providing a managed replacement for the C
  queue or protocol.
- Network IPC, a broker, a daemon, or cross-machine operation.
- A `Memory<T>`/`ReadOnlyMemory<T>` zero-copy message type. A safe managed owner
  cannot revoke spans that were already copied out; this cannot be made sound
  without unsafe code or a copy.
- Automatic crash recovery across a replaced anchor or missing recovery witness.
  The C fail-closed rules remain in force.
- Forking a managed process and continuing managed execution in the child.
- A blocking/async receive primitive. The native hot path is non-blocking;
  callers that need to wait spin with backoff around `TryReceive`, or use a
  copy-out buffer. No hidden helper thread is created.
- Single-file self-extracting native payloads. Use an external native sidecar.

## Compatibility

| Item                | Value                                                                                                                    |
| ------------------- | ------------------------------------------------------------------------------------------------------------------------ |
| Target framework    | `net11.0`                                                                                                                |
| Language version    | `15.0`, explicit, so `union`/`closed` stay available for future result types without silently changing the language mode |
| SDK                 | .NET 11.0.100, `rollForward: disable`                                                                                    |
| Package / namespace | `Mpmc.Lean`; version aligned with the native release version                                                             |
| Native library      | `mpmc` (`libmpmc.dylib` or `libmpmc.so`)                                                                                 |
| Unsupported RIDs    | Windows and others fail at first native use; the managed assembly can still be loaded                                    |

The native and managed artifacts are released together. A caller-supplied
native library through `MPMC_LIBRARY_PATH` is supported for development and
testing, but is not a promise that arbitrary other ABI versions are compatible.

## Public API shape

Every public type is in `Mpmc.Lean`; no public member uses `unsafe`, `nint`, or
a pointer. Signatures are in the [binding page](../bindings/csharp.md).

| Type                                                                                                           | Role                                                                                                                                                            |
| -------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `MpmcQueue`                                                                                                    | In-process queue of `ulong`: `TryPush`, `TryPop`.                                                                                                               |
| `ShmChannel`                                                                                                   | `Connect`/`TryConnect`, `Remove`/`RemoveIfGeneration`, `Recover`, `AtomicBackend`; copy `TrySend`; zero-copy `TrySendWith`/`TryReceive`; copy-out `TryReceive`. |
| `ReservationSession`, `ReceiveSession`                                                                         | Advanced retained reservation / received message; payload access only through scoped callbacks.                                                                 |
| `ShmOptions`, `ShmPeers`, `ShmStatus`, `ShmSendStatus`, `ShmReceiveStatus`                                     | Geometry, trust declaration, native status, and the hot-path subsets.                                                                                           |
| `ShmSendResult`, `ShmReceiveResult`, `ShmCleanupOutcome`, `ShmWriteDecision`, `ShmDisposition`                 | Disposition, status, cleanup reporting, and publish/cancel/requeue decisions.                                                                                   |
| `ShmSpanWriter<TState>`, `ShmMessageReader<TState>`, `ShmBufferWriter<TState>`, `ShmDispositionReader<TState>` | Scoped callbacks.                                                                                                                                               |
| `ShmException`, `ShmNative`, `ShmGeneration`                                                                   | Diagnostics, ABI getters, channel generation.                                                                                                                   |

### Queue contract

- `capacity` must be a power of two in `[2, 1 << 24]`; otherwise
  `ArgumentOutOfRangeException`.
- A valid capacity for which the native constructor returns `NULL` throws
  `InvalidOperationException` naming allocation and 16-byte atomic support; on a
  Linux arm64 LSE package a null result can also mean an unsupported CPU, and the
  message says so.
- `TryPush` returns `false` when the queue is full or its publication horizon is
  exhausted; the C ABI does not distinguish those cases and the wrapper does not
  invent a distinction.
- `TryPop` returns `false` when the queue is empty or its consumption horizon is
  exhausted, and sets `value` to zero on failure.
- Operations after disposal throw `ObjectDisposedException`. The type is
  thread-safe, and `Dispose` is idempotent and safe against concurrent producers
  and consumers.
- No `Count`, `IsEmpty`, or `IsFull` is exposed: the native ABI has no exact
  snapshot and a derived one would be misleading.

### Status and result contract

- `ShmOptions.Capacity` is a power-of-two slot count in `[2, 2^24]`; `SlotSize`
  is in `[1, 2^30]`.
- `ShmPeers.None` is the default so a caller cannot accidentally claim a trusted
  peer. `Connect` with `None` returns the native `TrustNotDeclared` failure; the
  same-UID contract is documented at the call site, not hidden by a default.
- `ShmStatus` preserves every native numeric value, unknown future values remain
  representable, and no unallocated numeric value is reserved for a managed-only
  outcome.
- `ShmSendStatus` and `ShmReceiveStatus` are fixed, nonallocating subsets for the
  hot paths. `CleanupStatus` remains the full native `ShmStatus` because a failed
  recycle can report a status outside the operation's primary subset.
- `ShmCleanupOutcome` distinguishes a cleanup call the wrapper performed
  (`Succeeded`/`Failed`), no separate cleanup call (`NotAttempted`), and a native
  internal recycle whose result the ABI does not expose (`Unknown`).
  `CleanupStatus == Ok` is never used to imply an unobservable recycle succeeded.
- `ShmReceiveResult.Status == Ok` means a message was delivered.
  `ShmSendResult.IsPublished` means `Disposition == Published && Status == Ok`.
  The `Canceled` disposition always carries `Status == Ok`, and its `Cleanup`
  describes the cancel attempt.
- `None` is zero in both status enums, so `default(ShmSendResult)` and
  `default(ShmReceiveResult)` are never mistaken for success.
- An unknown/impossible primary status from a library call is a binding/native
  version failure and throws `InvalidOperationException`; it is not silently
  collapsed. A token is never retried after a disposition, because a valid token
  may already have been consumed.
- A status is not an exception on the hot path: `Try*` methods return a result
  structure, and a callback exception is propagated separately. `TryReceive`
  `out length` is zero on every non-delivered result.

### Channel contract

- `Connect` validates the name and options, then throws `ShmException` on any
  non-OK native result; `TryConnect` returns `false` and the status instead.
  Neither leaks a handle on failure.
  - A null name is `ArgumentNullException`; an invalid UTF-8 name or geometry is
    `InvalidName`/`InvalidConfig` from `TryConnect` and a `ShmException` from
    `Connect`.
- `Remove` and `Recover` return the native status and preserve `NotFound`; a
  missing object is not silently converted to success. An invalid name is
  returned as `InvalidName` without touching native state.
- `TrySend` copies exactly once, never allocates, and calls the native send
  directly, so the native precedence (`Removed` before `TooLarge`) is preserved.
  A native `Invalid` status is a wrapper bug and throws `InvalidOperationException`.
- `TrySendWith` reserves a slot, invokes the writer with the actual slot buffer,
  then publishes or cancels per the returned `ShmWriteDecision`.
  - A writer exception cancels the reservation and is rethrown.
  - `default(ShmWriteDecision)` is `Cancel`; `Publish(0)` publishes an empty
    message; `Publish` throws `ArgumentOutOfRangeException` for a negative length.
- A length returned to `TrySendWith` outside `[0, SlotSize]` is a programming
  error before publication: negative throws `ArgumentOutOfRangeException`, and
  too large returns a `Failed` result with `TooLarge` and the explicit cancel
  outcome in `Cleanup`, with the reservation cancelled exactly once.
  - The one-shot callback returns `TooLarge` so a writer can decline publication
    without an exception.
  - The retained-session API throws because the caller can correct the length
    and keep the reservation.
- `TryReceive<TState>` invokes the reader on the published bytes, then releases
  the slot; the callback is the only way to obtain a `ReadOnlySpan<byte>` for
  zero-copy receive.
  - The internal disposition terminal path additionally holds the same lease
    from the native pop through the callback and the single requeue/release, so a
    callback that disposes the channel cannot unmap the token underneath it.
  - A reader exception releases the slot and is rethrown.
- If the reader succeeds but release fails, the result still has `Status == Ok`,
  `IsDelivered == true`, `Cleanup == Failed`, and the release failure in
  `CleanupStatus`. A caller must not process the message twice merely because
  cleanup failed.
- `TryReceive(Span<byte>, out int)` receives, copies into the caller's buffer,
  and releases.
  - It requires `destination.Length >= SlotSize`, otherwise it throws
    `ArgumentException` before receiving so a valid message is never dropped.
  - `Cleanup` is `Succeeded`/`Failed` for the explicit release, never `Unknown`.
  - It is the async-friendly path; for a large `SlotSize`, prefer the callback
    path rather than allocating a slot-sized destination for a small message.
- `ObjectDisposedException` is checked before native status; a disposed channel
  never returns a stale native status.
- Callbacks must not block forever. A blocked callback holds a slot and keeps the
  mapping open, exactly as a blocked C consumer would.

| Path                                             | Cleanup outcome                                                                                                                                        |
| ------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `TrySend` copy                                   | `NotAttempted` for pre-reserve failures (`NoBuffer`, `Removed`, `TooLarge`, `Forked`) and success; `Unknown` for `Exhausted`/`Corrupt` after a reserve |
| `TrySendWith` writer cancel / oversized decision | `Succeeded`/`Failed` for the explicit cancel call                                                                                                      |
| `TrySendWith` publish success                    | `NotAttempted`                                                                                                                                         |
| `TrySendWith` publish                            | `Unknown` if `publish` may have attempted an internal recycle; `Succeeded`/`Failed` only for a separately observed cancel                              |
| `TryReceive` callback/copy                       | `Succeeded`/`Failed` for the explicit release; `NotAttempted` if no message was delivered                                                              |
| Session `Publish`/`Cancel`/`Release`             | as the corresponding explicit native disposition; `Unknown` if the C path may recycle internally                                                       |

### Diagnostics and ABI

- `KernelAbi`, `KernelAbi64`, and `AtomicAbi` are the C getters, not
  reimplemented constants. `StatusText` calls `mpmc_shm_strerror` for every
  native status and assigns no managed-only meaning to native numeric values.
- At first shared-memory use the binding checks that the loaded library exports
  the complete required symbol set, that `(KernelAbi >> 28) == 1`, and that
  `AtomicAbi` is nonzero with exactly one bit set. Failure throws
  `DllNotFoundException` or `PlatformNotSupportedException` with the searched RID
  and path.
- `ShmException` is one class carrying `Status` and `NativeStatusCode`. A closed
  hierarchy would multiply cases without changing what a caller can do; status is
  the actionable datum.

## Zero-copy and lifetime

### Why scoped callbacks

The C API uses single-use tokens. C++ uses move-only RAII and Rust uses borrowing
plus move-only ownership; C# has neither.

- A `ref struct` is copyable, so two copies of a message lease could call
  `Dispose` twice, and the C layer cannot authenticate an already-consumed
  in-range token.
- A `Span<byte>` from a lease can be copied to a local and used after disposal,
  so the public fast path exposes neither an owning span nor a token.

`TrySendWith<TState>` and `TryReceive<TState>` use `scoped` span parameters.

- The compiler prevents the span from being returned or captured by a ref-struct
  local, so code that does not use `unsafe`,
  `System.Runtime.CompilerServices.Unsafe`, or `MemoryMarshal` escape hatches
  cannot retain it after the callback returns.
- This depends on the `scoped` delegate parameter and on `TState` being an
  ordinary generic (no `allows ref struct`).

Each operation:

1. checks the logical-disposed flag and acquires the lease;
2. reserves or receives the native slot;
3. verifies the native output and length;
4. invokes the callback with the real mapped memory;
5. publishes/cancels/releases exactly once;
6. releases the lease in `finally`.

The callback may copy to managed memory, process in place, or hand the bytes to
another API that copies synchronously; it cannot safely cross `await`, so callers
that need asynchronous retention use the copy-out receive.

A retained native span used after release while the mapping is alive is a logical
race: the slot may be overwritten. After the channel is unmapped it is a native
fault that .NET cannot catch; the callback API makes this unreachable through
safe code.

### Per-operation lease

`MpmcQueue` and `ShmChannel` each own a private `SafeHandle` subclass, which
supplies native destruction. Every native access holds a
`SafeHandle.DangerousAddRef`/`DangerousRelease` lease for that access only, and
the CLR defers `ReleaseHandle` until the last lease is released. A `SafeHandle`
is never passed through P/Invoke; the raw `nint` is used under the lease.

- **Logical-disposed flag.** A one-way flag is set before the owning `SafeHandle`
  is disposed, and every native operation checks it before and after acquiring
  the lease. A lease keeps the mapping alive; it does not by itself admit a new
  operation after logical disposal.
- **`GC.KeepAlive`.** Every public method calls `GC.KeepAlive` on the handle in
  its `finally`. A field reference is not a GC root while a raw `nint` is inside
  a P/Invoke, so the explicit keep-alive is part of the lifetime argument, not an
  optimization.
- **No session finalizers.** Sessions have no finalizer, and
  `GC.SuppressFinalize` is not used. An abandoned session can leak its token, but
  it cannot run native cleanup against a mapping that may already be gone.
- **Callback cleanup.** Session callback cleanup reuses the lease already held by
  the callback, so it can cancel/release without a new admission.
- **Disposal.** New operations after `Dispose` throw. An admitted operation
  finishes under its lease, and `Dispose` does not wait for it, so disposing from
  inside a callback cannot deadlock.
- **Native close.** The close is a cold operation. It must swallow failures if it
  runs on the thread that released the last lease, and must not run under
  `SuppressGCTransition`, which the design does not use.

What remains trusted: the CLR, JIT, GC, and P/Invoke marshalling, through the
documented `SafeHandle` lease contract.

### Dispose semantics

- `MpmcQueue.Dispose`: logical close immediately; native `mpmc_destroy` after all
  in-flight leases. Idempotent.
- `ShmChannel.Dispose`: logical close immediately; native `mpmc_shm_close` after
  all in-flight leases.
  - It releases this holder and, if it is the last clean holder, performs the
    normal last-close cleanup.
  - It does **not** retire surviving holders: another process can continue to
    send and receive.
- A channel is not removed by `Dispose`; explicit retirement is
  `ShmChannel.Remove`.
  - If a callback or lease is still admitted, `Remove` observes a live holder and
    marks retirement without unlinking immediately.
  - If it is the last holder, last-close cleanup may still unlink the object
    without a separate `Remove`.

## Retained sessions

The native API allows a reservation or received message to outlive one method
call, and the C++/Rust wrappers expose that capability. To cover it without
making span lifetime unsound, v1 adds two reusable reference types,
`ReservationSession` and `ReceiveSession`.

They are created by `CreateReservationSession`/`CreateReceiveSession`, allocated
once per session (not per message), and expose payload access only through scoped
callbacks (`WithBuffer`, `WithPayload`). A channel can have more than one session,
each with its own token. The common path is two callbacks and does not allocate a
session.

### State word

- A successful token is held in session state but does not keep the mapping alive
  between calls.
- If the channel is disposed while a token is held, the next operation fails with
  `ObjectDisposedException` before touching native memory, and the token may
  leak. A reserve/receive already admitted finishes under its lease.
- A lease is acquired only for the operation or callback that touches native
  memory and released exactly once in `finally`; none spans the token's `Held`
  lifetime.
  - This removes any finalizer-order dependency, and every session method keeps
    the session and channel alive through the operation.
  - A retained token still cannot expose a span outside a callback.
- States are `Idle`, `Reserving`, `Receiving`, `Held`, `InCallback`,
  `Publishing`, `Cancelling`, `Releasing`, `Disposing`, and `Disposed`, packed
  with a `DisposeRequested` bit in one `int`. A token is held only in `Held`,
  `InCallback`, or a disposition-in-progress state.
- Every transition CASes the complete word, never separate state and flag
  variables. A concurrent `Dispose` only sets the bit; the state owner's final
  CAS chooses `Idle` when the bit is clear and `Disposed` when it is set.
  - A failed final CAS means another actor changed the word, so the owner
    re-reads it and retries the appropriate terminal transition.
  - This prevents a request from being lost between a reusable cleanup and a
    concurrent `Dispose`.
- `Held` is published only after the token and payload metadata are fully
  initialized. `Idle` is published only after disposition and a final
  `DisposeRequested` recheck.
  - An exception callback may publish `Idle` just before its lease `finally`
    exits; the token is already cleaned up and is never accessible.

### Operations

- Acquisition and disposition are exclusive. A conflicting call throws
  `InvalidOperationException` before touching native state.
- A request observed in `Idle` or `Held` throws `ObjectDisposedException`; the
  owner of a busy state completes cleanup.
- An acquisition that succeeds while the request is set cancels or releases under
  its lease and throws; it never returns `Ok`.
- `WithBuffer`/`WithPayload` require `Held` and move to `InCallback`. Conflicting
  calls throw, so a live view is never cancelled.
- `Publish(length)` validates before the state CAS. A negative or oversized
  length throws and leaves the reservation in `Held`, so the caller may retry or
  cancel.
- An accepted native disposition consumes the token and is never retried.
  `Invalid`/`Forked` is a wrapper bug; it leaks rather than double-consuming.
- Cleanup failure is a slot leak and never replaces a callback exception.

### State table

| Current                         | Operation                                     | Next                            | Native call                                                          |
| ------------------------------- | --------------------------------------------- | ------------------------------- | -------------------------------------------------------------------- |
| Idle                            | TryReserve/TryReceive starts                  | Reserving/Receiving             | lease acquire                                                        |
| Reserving/Receiving             | lease acquire throws                          | Disposed                        | none; `ObjectDisposedException`                                      |
| Reserving/Receiving             | succeeds, no request                          | Held                            | reserve/receive                                                      |
| Reserving/Receiving             | succeeds, request set                         | Disposed                        | reserve/receive then cancel/release                                  |
| Reserving/Receiving             | fails, no request                             | Idle                            | lease released; no token                                             |
| Reserving/Receiving             | fails, request set                            | Disposed                        | lease released; no token                                             |
| Held                            | WithBuffer/WithPayload                        | InCallback                      | none                                                                 |
| InCallback                      | request observed before callback              | Disposed                        | attempt cancel/release; may abandon; throw `ObjectDisposedException` |
| InCallback                      | lease acquire throws                          | Disposed                        | throw; token leaks                                                   |
| Held                            | Publish/Cancel/Release starts                 | Publishing/Cancelling/Releasing | none                                                                 |
| Publishing/Cancelling/Releasing | request observed before native                | Disposed                        | attempt cancel/release; may abandon; throw `ObjectDisposedException` |
| Publishing/Cancelling/Releasing | lease acquire throws                          | Disposed                        | throw; token leaks                                                   |
| InCallback                      | returns, no request                           | Held                            | none                                                                 |
| InCallback                      | returns, request set                          | Disposing then Disposed         | cancel/release                                                       |
| InCallback                      | throws, no request                            | Idle                            | cancel/release; lease exits in caller                                |
| InCallback                      | throws, request set                           | Disposing then Disposed         | cancel/release                                                       |
| InCallback                      | Dispose                                       | unchanged + request             | none; cleanup after callback                                         |
| Held                            | Publish/Cancel/Release returns Invalid/Forked | Disposed                        | throw; lease released; slot leaks                                    |
| Held                            | Publish/Cancel/Release consumes token         | Idle or Disposed                | native call; request rechecked                                       |
| Held                            | Dispose                                       | Disposing                       | attempt cancel/release; may abandon                                  |
| Publishing/Cancelling/Releasing | completes, no request                         | Idle                            | native call; lease released                                          |
| Publishing/Cancelling/Releasing | completes, request set                        | Disposed                        | native call; lease released                                          |
| Disposing                       | cleanup completes                             | Disposed                        | attempt cancel/release; abandon on lease failure                     |
| Idle                            | Dispose                                       | Disposed                        | none; no finalizer                                                   |
| any busy state                  | Dispose                                       | unchanged + request             | none; deferred                                                       |
| any busy state except Dispose   | conflicting operation                         | unchanged                       | throw before native                                                  |
| Disposed                        | acquire/operation                             | unchanged                       | throw `ObjectDisposedException`                                      |
| Disposed                        | Dispose                                       | unchanged                       | no-op                                                                |

## Trust and process lifetime

The safe shared-memory API depends on the same-UID, protocol-conforming peer
contract stated by the C API and Rust wrapper:

> Every process that can attach is protocol-conforming. It uses this library's
> API, never writes a published payload or a live reservation, never forges a
> token, and never mutates channel metadata. In practice, peers run as the same
> user.

- The C object is created `0600`, and attach verifies owner and mode, so other
  users cannot join. A malicious or buggy same-UID process is outside the managed
  safety guarantee: it can corrupt the queue, return wrong data, or fault the
  process (`SIGBUS`/`SIGSEGV`), and safe C# cannot detect that.
- The trust declaration is explicit at the call site, for example
  `new ShmOptions(4096, 64, ShmPeers.SameUid)`. `ShmPeers.None` is the default and
  fails with `TrustNotDeclared`; a wrapper must never default to trusted.
- `Process.Start` and exec are supported; each process connects independently.
  Forking a .NET process and continuing managed execution in the child is not
  supported: at the C level an inherited handle would report `Forked`, and
  managed callers must `exec` or `_exit` instead of attempting to use it.
- Do not unload the native library: the C implementation registers a
  `pthread_atfork` callback whose code would be invalidated by unload. The
  resolver never frees the handle.
- .NET does not run finalizers at process exit. The OS releases descriptors and
  flocks, and the next `Connect` reclaims an authenticated crashed object under
  the native rules.

## Interop and native loading

### P/Invoke

Internal source-generated `LibraryImport` declarations live in the binding
project. `AllowUnsafeBlocks` is enabled for the implementation only; the public
assembly surface is safe.

- Library name `"mpmc"`; explicit `Cdecl` and `EntryPoint`; no `SetLastError`,
  because the API returns statuses, not an errno contract.
- C `bool` returns are declared as `byte` and interpreted as nonzero; `uint64_t`
  → `ulong`, `uint32_t` → `uint`, statuses → 32-bit integer.
- Blittable layouts: config 24 bytes (`uint size`, `uint peers`, `ulong slots`,
  `ulong slot_size`); ticket 16 bytes (`nint owner`, `ulong slot`); message
  32 bytes (`nint owner`, `ulong slot`, `ulong len`, `nint data`); nonce 16 bytes
  (`ulong lo`, `ulong hi`).
- Copy send pins the span only for the duration of `mpmc_shm_send`. Zero-copy
  callbacks use the raw handle under a lease.
- `mpmc_create`, `mpmc_push`, `mpmc_pop`, `mpmc_destroy` are the in-process ABI;
  the shm functions are the 17 `mpmc_shm_*` exports used by the C/C++ wrappers.
- `SuppressGCTransition` is not used in v1. A later benchmark may justify it only
  for constant-time calls; it must never cover callbacks, `send` copying up to
  1 GiB, connect/close/remove/recover, or deferred close.

### Names and configuration

- Names are encoded with
  `new UTF8Encoding(encoderShouldEmitUTF8Identifier: false, throwOnInvalidBytes: true)`
  and validated as 1..200 UTF-8 bytes, no `/`, no NUL, and not `.` or `..`. A
  name is copied to a stack buffer with a terminating NUL for the cold native
  call.
- Invalid UTF-16 is `InvalidName`, not silently replaced, because silent
  replacement could alias two different names; `StringMarshalling.Utf8` is not
  used for that reason.
- Managed code validates only the public geometry limits (slots power of two in
  `[2, 2^24]`, slot size in `[1, 2^30]`). C returns `InvalidConfig` for complete
  mapping-size and platform checks; the Rust layout constants are not copied.

### Native loading

`NativeLibrary.SetDllImportResolver` is registered once, from a module
initializer, for the `Mpmc.Lean` assembly. Resolution is deliberately closed:

1. `MPMC_LIBRARY_PATH`, an explicit absolute path (development/test override); if
   set and it cannot be loaded, fail; never fall back silently;
2. `AppContext.BaseDirectory/runtimes/<rid>/native/libmpmc.dylib` or `.so`;
3. `AppContext.BaseDirectory/libmpmc.dylib` or `.so`;
4. for plugin/AssemblyLoadContext hosts, the managed assembly's own directory
   when `Assembly.Location` is non-empty.

- There is no platform-default-loader or current-directory fallback, so an
  unrelated system `libmpmc` is never picked up. The loader runs on first native
  use, not at assembly load, so an unsupported platform can still load the
  managed assembly.
- The RID is derived from `OperatingSystem` and
  `RuntimeInformation.ProcessArchitecture`, not the distro-specific
  `RuntimeInformation.RuntimeIdentifier`. `AppContext.BaseDirectory`, not
  `Assembly.Location`, is used for ordinary deployments.
- Single-file publish is supported only with an external native sidecar; the
  self-extracting `IncludeNativeLibrariesForSelfExtract` layout is not supported
  by this closed resolver. The resolver never frees the returned handle and never
  unloads the library.
- A failure throws `DllNotFoundException` naming the RID and every searched path.
  The required export set is checked per feature: the four queue symbols before
  `MpmcQueue`, and the seventeen shm symbols before any `ShmChannel` operation,
  plus the kernel ABI scheme and a single-bit atomic backend at first
  shared-memory use.
- These are sanity and packaging checks, not a complete exported-ABI version
  guarantee; a caller-supplied library must match the managed package's protocol
  version.

## Native build and package

The C# project never compiles or copies `bindings/c/src/mpmc.c` or
`bindings/c/src/mpmc_shm.c`. A script builds the existing Bazel shared target
(`bazel build -c opt //bindings/c:mpmc_shared`); the managed test target uses the
test-only `//bindings/c:mpmc_testing`.

The package layout is:

- `lib/net11.0/Mpmc.Lean.dll`;
- `runtimes/<rid>/native/libmpmc.{dylib,so}` (one host RID per local pack);
- `LICENSE`, `NOTICE`, and `README.md`.

- Each native artifact is built and tested on its target OS/architecture in CI.
  `tools/pack_csharp.sh` stages the current host RID into a local package. CI does
  not upload those packages, and no multi-RID package is currently assembled or
  published. The tag workflow publishes source/header archives, not NuGet; do not
  use `dotnet add package` unless a package has been published separately.
- `MPMC_ARCH_FLAGS` is exactly `-march=armv8.1-a+lse` for the Linux arm64 release
  RID and empty for x86-64/macOS. `cp -L` copies the resolved real shared object
  to the plain asset name, not a versioned symlink chain, and retains its
  `@rpath` install name, which is harmless for load-by-path.
- Linux glibc floors are derived from the binary
  (`objdump -T`/`readelf --version-info` maximum `GLIBC_*` symbol version), not
  assumed from the build host. `tools/package_smoke.sh` prints the detected floor
  and `ldd` dependencies; a release audit must compare them against the
  documented baseline. musl is unsupported.
- `Mpmc.Lean.csproj` sets `Nullable=enable`, `AllowUnsafeBlocks=true`, and
  `TreatWarningsAsErrors=true` alongside the framework and language version. No
  binaries are committed.
- The .NET 11 CI job runs on macOS arm64, Linux x64, and Linux arm64. It builds
  the shared native library, runs the managed tests and the production-asset
  smoke test, checks formatting/warnings, and packs the current RID. A clean
  NuGet consumer restores the packed package, checks RID asset selection and the
  expected `AtomicAbi` bit for the RID, and runs a send/receive smoke test.
  Single-file publish is not exercised by CI; it requires the external native
  sidecar.
- Windows, musl, macOS x64, and other RIDs are unsupported.

### Linux arm64 backend policy

- The single `linux-arm64` asset is built with LSE (`-march=armv8.1-a+lse`) and
  is the performant backend. Before entering LSE-compiled in-process queue code,
  `mpmc_cell_lock_free` performs a real runtime LSE feature check
  (`HWCAP_ATOMICS` on Linux, the `hw.optional.armv8_1_atomics` sysctl on macOS)
  rather than relying on `__atomic_is_lock_free`, which can constant-fold to true
  for an LSE target. The check is compiled only for
  `__aarch64__ && __ARM_FEATURE_ATOMICS`, so baseline builds and x86-64
  public-header compilation are unaffected.
- If the CPU lacks LSE, `mpmc_create` returns `NULL` before any unsupported
  instruction executes, and `MpmcQueue` reports a native constructor failure. The
  shared-memory path has the same gate and returns `Unsupported`.
- A baseline ARMv8-A build is available only as a documented source build
  (`MPMC_ARCH_FLAGS=-march=armv8-a`, selected explicitly by the caller, never
  packaged) and retains the experimental progress qualification from
  [`proof.md`](proof.md).
- Every process on a channel must use the same atomic backend, because each
  backend sets one `atomic_abi` bit; a peer whose bit is not present in the
  channel's header fails closed. The packaged LSE asset reports
  `AtomicAbi == 1<<2`, x86-64 reports `1<<1`, and a baseline arm64 source build
  reports `1<<3`.

### Fail-closed coverage

- The atomics header accepts a test-only compile-time `MPMC_TEST_LSE_UNAVAILABLE`
  seam that makes the runtime query return false for **both**
  `mpmc_cell_lock_free` implementations (in-process and shared-memory). It can
  only make the library refuse, never accept, so it cannot weaken the safety gate
  even though it lives in an installed header.
- A dedicated native test compiles `bindings/c/src/mpmc.c` and
  `bindings/c/src/mpmc_shm.c` with the LSE target flags and this seam, then
  asserts `mpmc_create(...) == NULL` and `mpmc_shm_connect(...)` returns
  `Unsupported` without executing an LSE instruction. `mpmc_shm_connect` checks
  the gate before touching the filesystem, so the test needs no anchor and leaves
  no sidecars; it runs on ordinary arm64 runners.
- Non-LSE CI runners are unavailable, so end-to-end real feature detection is a
  **documented release-time check**, not a GitHub CI job:
  - build a native C test with `-march=armv8.1-a+lse`;
  - run it under `qemu-aarch64 -cpu cortex-a72`;
  - confirm `getauxval(AT_HWCAP)` omits `HWCAP_ATOMICS`;
  - assert `mpmc_create` returns `NULL`/`mpmc_shm_connect` returns `Unsupported`
    without SIGILL.
    The .NET runtime is not run under TCG. This is a functional fail-closed test,
    not a lock-free progress test; a separate baseline CI build verifies the
    documented source flavor.
- `Forked` and `Exhausted` cannot be provoked from managed code and are covered
  by status-mapping tests only.

## Tests and verification

The Bazel `csharp_nunit_test` target (NUnitLite) runs with
`TreatWarningsAsErrors` and CS8509 as an error. The MSBuild project keeps
NUnit/`Microsoft.NET.Test.Sdk` references only for IDE use.

| Area                      | Coverage                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| ------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Queue                     | Capacity validation (0, 1, 3, `2^24`, `2^24 + 1`); FIFO, edge `ulong` values, full/empty; multi-threaded exactly-once and per-producer order; dispose races and post-dispose `ObjectDisposedException`.                                                                                                                                                                                                                                                                                                             |
| Channel                   | Connect/attach, copy and zero-copy send, copy-out and zero-copy receive, empty messages, `TooLarge`; `TrustNotDeclared`, `Removed` (nonterminal), `Remove`/`Recover` `NotFound`, `Recover` success/`Busy`/`Mismatch` via `MPMC_SHM_TESTING` crash points, `Corrupt` via `mpmc_shm_test_corrupt_prefix`.                                                                                                                                                                                                             |
| Names and geometry        | 200-byte name boundary, Unicode, slash, NUL, `.`, `..`, lone surrogate; invalid geometry and slot size; native mapping-size rejection; every status numeric value and text, including unknown values.                                                                                                                                                                                                                                                                                                               |
| Holders and cleanup       | Generation changes after all holders exit and the channel is recreated; live-holder removal marks retirement and the last close cleans up; close releases only this holder; a reservation admitted before removal publishing after a receive observes `Removed`; delivered-with-failed-cleanup and cancelled-with-failed-cleanup are distinguishable and the message is not processed twice.                                                                                                                        |
| Callback lifetime         | Callback blocked on a barrier while another thread disposes the channel (payload stays valid, then cleanup completes); dispose from inside a callback; forced GC while a callback is blocked must not finalize the channel handle; a mid-callback exception releases/cancels and rethrows, preserving the callback exception over a cleanup exception.                                                                                                                                                              |
| Session misuse            | Double dispose; misuse from `Idle`, `InCallback`, and `Disposed`; duplicate publish/cancel/release; `Publish`/`Cancel`/`Release` during `InCallback` throw before native state changes.                                                                                                                                                                                                                                                                                                                             |
| Session disposal races    | `Dispose` during `InCallback` is deferred and completes after the callback, including at the exact completion race. `Dispose` during `Reserving`, `Receiving`, `Publishing`, `Cancelling`, and `Releasing`, with successful and failed native outcomes, still ends in `Disposed` when it races the final packed-word CAS.                                                                                                                                                                                           |
| Dispose versus operations | `Dispose` racing `TryReserve`/`TryReceive`, `WithBuffer`/`WithPayload`, and `Publish` from `Idle` and `Held`. Operations that start after cleanup completes throw `ObjectDisposedException`, while operations that linearize before the request may succeed; the test asserts exactly-once acquisition/disposition and no double-consumed slot rather than a blanket “no success after request”. Lease acquisition failure while the channel is closing leaves the session terminal (`Disposed`), never stuck busy. |
| Abandonment and GC        | Session disposal with an outstanding token; an abandoned session has no finalizer and may leak its token; forced GC with the parent handle retained and with it collected, and with no external session reference during acquisition, callback, and disposition; a held token after parent disposal fails closed, as does new acquisition.                                                                                                                                                                          |
| Zero-copy and allocation  | Callback buffer addresses match the native reservation/message addresses via the test-only `mpmc_shm_test_mapping_base`/`mapping_bytes` and `mpmc_shm_test_compute_layout` hooks (not public API). `GC.GetAllocatedBytesForCurrentThread` is zero across successful `TrySend`, `TryReceive` callback, copy-out, reserve/publish, and session paths in a Release build after at least 30 warm-up iterations per path; tiered PGO/OSR is disabled or the loop reaches steady state, so the assertion is not flaky.    |
| API surface               | A negative-fixture project (`Mpmc.Lean.NegativeFixture`, excluded from the solution) built with `dotnet build` proves that returning a `scoped` span parameter fails with CS8352; a reflection test pins `ScopedRefAttribute` on both callback span parameters; an API-surface test proves no public member uses `unsafe`, a pointer, or `nint`. No Roslyn/Microsoft.CodeAnalysis package from the offline cache is required.                                                                                       |
| Processes                 | Helper `Mpmc.Lean.ProcessHarness` launched by `Process.Start` (`fork()` is never called from managed code): producer → consumer, multiple producers/consumers, tiny capacity, exactly-once `(producer, sequence)`; process death while holding a reservation/message leaks capacity while another holder survives, then a fresh generation follows after all holders exit. Shared-memory-namespace tests are serialized because the fork/exec window can temporarily leave a `.live` flock visible to another test. |

### Test-only native build

- A separate, non-installed Bazel target `mpmc_testing` compiles
  `bindings/c/src/mpmc.c` and `bindings/c/src/mpmc_shm.c` with
  `MPMC_SHM_TESTING`. It is never packaged.
- Under `MPMC_SHM_TESTING` only, an absolute anchor-directory override
  (`MPMC_SHM_TEST_ANCHOR_DIR`) is read. The production object must not read it,
  because the anchor is the authentication root.
- The fixture creates the directory mode 0700, owned by the effective uid, on a
  local filesystem, adds it to `.gitignore`, and passes the same absolute value
  to every child process (it changes the hashed scope). Test sidecars stay under
  the repository; POSIX shm objects still use OS backing, but tests remove their
  names.
- The CI test audit greps the packaged production library for
  `MPMC_SHM_TEST_ANCHOR_DIR`, crash-point symbols, and other test hooks, and fails
  if any are present. It also checks that the exported symbol list is exactly the
  21 public queue/shm symbols.
- A production-asset smoke test uses the packaged native library without test
  hooks and accepts the normal per-user anchor. It runs in a separate process
  (`Mpmc.Lean.PackageConsumer` or a second `dotnet test` invocation), because the
  resolver loads one library per process and never unloads it. It cleans its
  channel names; orphaned names after kill tests are reclaimed by `Connect`
  (which authenticates the crashed object) followed by `Remove(publicName)`,
  because hashed shm names are not enumerable.

The full CI matrix runs Lean proofs, Bazel tests, sanitizers, Rust, and the atomic
audits; the C# job builds the same native sources and runs the managed suite. No
Lean theorem is claimed for C#: P/Invoke marshalling, the packed session state
machine, the resolver, and native loading are tested and audited, not proved.
[`proof.md`](proof.md) records the C# trusted-computing-base entry and
[`verify.md`](../operations/verify.md) records the source-level checks.

## Performance

The managed wrapper must not turn the native hot path into an allocation path.

| Operation                  | Cost                                                                             |
| -------------------------- | -------------------------------------------------------------------------------- |
| `TryPush`/`TryPop`         | one lease plus one P/Invoke                                                      |
| `TrySend`                  | one lease, one pin, one native copy                                              |
| `TrySendWith`/`TryReceive` | one lease, one reserve/receive, one callback, one publish/release; no allocation |
| Session operations         | lease + native + callback; no allocation after the session is created            |

- One `DangerousAddRef`/`DangerousRelease` pair per native access; no
  `SuppressGCTransition`; no `Span`/array allocations in the wrapper.
- That pair was measured in a preliminary Apple M3 Max design spike at roughly
  5-6 ns uncontended, but about 286-296 ns per operation per thread with four
  threads on one handle. The design accepts that contended cost in exchange for a
  smaller trusted protocol built on the CLR's documented lease contract.
- The C++ benchmark remains the authoritative shared-memory benchmark. Wrapper
  throughput is measured with `tools/bench_csharp.sh` using a plain `Stopwatch`
  harness with a pinned warm-up/iteration protocol; BenchmarkDotNet is not
  required.

## Rejected alternatives

| Alternative                                                      | Why rejected                                                                                                                                                                                                                                                                                               |
| ---------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Public `ref struct Message : IDisposable` with a `Span` property | C# copies ref structs freely and allows a span to escape its disposing owner, so double-release and use-after-release are reachable in safe code. A slot-generation table could make double-release harmless but cannot revoke an escaped span; the callback API is the sound surface.                     |
| `Memory<byte>` / `ReadOnlyMemory<byte>` zero-copy messages       | A `MemoryManager<byte>` per message is a hidden allocation, and `Memory<T>.Span` can be retained after release. Users who need asynchronous retention use the copy-out receive.                                                                                                                            |
| C# 15 `union` for hot statuses                                   | A union stores its cases in an `object` field, which boxes value-type cases. An exhaustive enum plus `Try` methods is allocation-free and clearer; `closed` hierarchies are likewise unnecessary for a single status-carrying exception.                                                                   |
| Striped admission gate instead of the `SafeHandle` lease         | Measured 1.09x faster at one thread and 2.05x at four threads, but it was a bespoke concurrency protocol whose finalizer interaction created a safety reasoning burden. The CLR's documented `SafeHandle.DangerousAddRef`/`DangerousRelease` lease trades that performance for a smaller trusted protocol. |
| Defaulting to trusted peers                                      | The same-UID contract is a safety boundary, not an implementation detail; the call site must state `ShmPeers.SameUid`.                                                                                                                                                                                     |
| Baseline Linux arm64 asset as the default                        | The baseline backend has experimental progress and no lock-free claim yet. The default package ships LSE and fails closed on unsupported CPUs; a source-built baseline remains available and documented.                                                                                                   |

## See also

- [C# binding guide](../bindings/csharp.md)
- [Shared-memory design](shared-memory-design.md)
- [Proof design](proof.md)
- [Verification boundary](../concepts/verification-boundary.md)
- [Verification operations](../operations/verify.md)
