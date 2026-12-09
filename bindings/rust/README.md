<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# mpmc-lean

This crate is the safe Rust wrapper for the bounded MPMC queue and the named
shared-memory channel.

## Quick start

```rust
use mpmc_lean::Queue;

let queue = Queue::new(1024)?;
queue.push(42)?;
assert_eq!(queue.pop(), Some(42));
# Ok::<(), Box<dyn std::error::Error>>(())
```

## What the crate provides

- Bounded, non-blocking MPMC queue of `u64` values.
- Named same-machine shared-memory channel with fixed slots and zero-copy
  receive. The channel requires protocol-conforming same-UID peers.
- MSRV 1.74; Linux x86-64 (GCC or Clang), Linux arm64 (Clang), macOS arm64.
- The crate compiles the production C sources; no separate native build.

## Documentation

Full documentation:
<https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/bindings/rust.md>

The Lean proof covers the sequentially-consistent kernel-event core. The
printer, compiler/atomic lowering, POSIX lifecycle, weak memory, and this FFI
wrapper are tested and audited, not proved. See the
[verification boundary](https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/concepts/verification-boundary.md).

## Fluent consumers

`Channel::consume()` builds a lazy destructive consumer recipe. A terminal
reads each message in place through a callback-scoped `&[u8]`; rejected
messages are released, `take` counts matches, and `attempt_budget` bounds
scans.

```rust,no_run
use std::ops::ControlFlow;
# use mpmc_lean::shm::{Channel, Config, Peers};
# let config = Config::new(8, 1024)?.trust_peers(Peers::SameUid);
# let channel = Channel::connect("rust-readme", config)?;
# fn consume(_: &[u8]) {}

let outcome = channel
    .consume()
    .keep_if(|bytes: &[u8]| !bytes.is_empty())
    .take(10)
    .try_for_each(|bytes: &[u8]| {
        consume(bytes);
        ControlFlow::<()>::Continue(())
    })?;
# Ok::<(), Box<dyn std::error::Error>>(())
```

See `docs/design/fluent-api.md` for the lifetime bound and residual limits.

## License

CPAL-1.0.
