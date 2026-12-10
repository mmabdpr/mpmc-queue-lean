<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Bindings

Every language exposes the same operations under different names. Use this
matrix to find the name, then open the language page for behavior.

## Operation matrix

| Operation            | C                                    | C++                    | Rust                            | C#                                       |
| -------------------- | ------------------------------------ | ---------------------- | ------------------------------- | ---------------------------------------- |
| Create/destroy queue | `mpmc_create` / `mpmc_destroy`       | `mpmc::queue`          | `Queue::new` / `Drop`           | `new MpmcQueue` / `Dispose`              |
| Push/pop             | `mpmc_push` / `mpmc_pop`             | `push` / `pop`         | `push` / `pop`                  | `TryPush` / `TryPop`                     |
| Connect channel      | `mpmc_shm_connect`                   | `mpmc::shm::channel`   | `Channel::connect`              | `ShmChannel.Connect`                     |
| Copy send            | `mpmc_shm_send`                      | `try_send`             | `try_send`                      | `TrySend`                                |
| Zero-copy send       | `try_reserve` / `publish` / `cancel` | `send_with`            | `send_with`                     | `TrySendWith` / `ReservationSession`     |
| Zero-copy receive    | `try_recv` / `release`               | `try_recv` / `message` | `try_recv` / `Message`          | `TryReceive` callback / `ReceiveSession` |
| Zero-copy retry      | `try_recv` / `requeue`               | `requeue`              | `Message::requeue`              | `ShmDisposition.Requeue`                 |
| Fluent disposition   | not added                            | `for_each_disposition` | `for_each_disposition`          | `ForEachDisposition`                     |
| Remove/recover       | `mpmc_shm_remove` / `recover`        | `remove` / `recover`   | `Channel::remove` / `recover`   | `ShmChannel.Remove` / `Recover`          |
| Fenced remove        | `mpmc_shm_remove_if_generation`      | `remove_if_generation` | `Channel::remove_if_generation` | `ShmChannel.RemoveIfGeneration`          |
| Atomic backend       | `mpmc_shm_atomic_backend_class`      | `atomic_backend_class` | `atomic_backend`                | `AtomicBackend`                          |
| Generation           | `mpmc_shm_generation`                | `generation`           | `generation`                    | `Generation`                             |

## Language pages

| Language        | What it adds                                       |
| --------------- | -------------------------------------------------- |
| [C](c.md)       | Canonical native API and implementation.           |
| [C++](cpp.md)   | RAII wrappers and exceptions.                      |
| [Rust](rust.md) | Safe ownership and typed `Result` errors.          |
| [C#](csharp.md) | `SafeHandle` lifetime, scoped spans, and sessions. |

## Shared material

These are the canonical pages for shared rules. Binding pages summarize the
language-specific behavior and link here for full detail:

- [Queue concepts](../concepts/queue.md)
- [Shared-memory concepts](../concepts/shared-memory.md)
- [Portability](../concepts/portability.md)
- [Verification boundary](../concepts/verification-boundary.md)

## Examples

Six scenarios per language are in
[`examples/`](https://github.com/mmabdpr/mpmc-queue-lean/tree/main/examples).
Run all of them with:

```sh
bazel test -c opt //examples/...
```
