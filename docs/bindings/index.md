# Bindings

The same four surfaces exist in every language. The binding pages use the same
section order so that a reader can move between them without relearning the
document.

## Operation matrix

| Operation | C | C++ | Rust | C# |
|---|---|---|---|---|
| Create/destroy queue | `mpmc_create` / `mpmc_destroy` | `mpmc::queue` | `Queue::new` / `Drop` | `new MpmcQueue` / `Dispose` |
| Push/pop | `mpmc_push` / `mpmc_pop` | `push` / `pop` | `push` / `pop` | `TryPush` / `TryPop` |
| Connect channel | `mpmc_shm_connect` | `mpmc::shm::channel` | `Channel::connect` | `ShmChannel.Connect` |
| Copy send | `mpmc_shm_send` | `send` | `send` / `try_send` | `TrySend` |
| Zero-copy send | `try_reserve` / `publish` / `cancel` | `send_with` | `send_with` | `TrySendWith` / `ReservationSession` |
| Zero-copy receive | `try_recv` / `release` | `try_recv` / `message` | `try_recv` / `Message` | `TryReceive` callback / `ReceiveSession` |
| Remove/recover | `mpmc_shm_remove` / `recover` | `remove` / `recover` | `Channel::remove` / `recover` | `ShmChannel.Remove` / `Recover` |
| Generation | `mpmc_shm_generation` | `generation` | `generation` | `Generation` |

The exact names, return types, and error enums are on each page.

## Pages

- [C](c.md) — the canonical native API and implementation.
- [C++](cpp.md) — RAII wrapper, exceptions, `mpmc::shm`.
- [Rust](rust.md) — safe ownership, `Result`-based errors, zero-copy callbacks.
- [C#](csharp.md) — `SafeHandle` lifetime, scoped spans, sessions.

## Shared material

Binding pages link to the shared concepts instead of restating them:

- [Queue concepts](../concepts/queue.md)
- [Shared-memory concepts](../concepts/shared-memory.md)
- [Portability](../concepts/portability.md)
- [Verification boundary](../concepts/verification-boundary.md)

## Examples

Every language has the same five scenarios under
[`examples/`](../../examples/):

1. `01_job_queue` — FIFO queue with explicit full/empty edges.
2. `02_worker_pool` — multiple producers and consumers, exactly-once work.
3. `03_ping_pong` — two-process shared-memory round trip.
4. `04_zero_copy` — reserve/publish and in-place receive.
5. `05_backpressure` — bounded full/empty behavior and cleanup.

Run them with:

```sh
bazel test -c opt //examples/...
```
