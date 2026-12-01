# mpmc-lean

Safe Rust wrapper for the bounded MPMC queue and the named shared-memory
channel.

```rust
use mpmc_lean::Queue;

let queue = Queue::new(1024)?;
queue.push(42)?;
assert_eq!(queue.pop(), Some(42));
# Ok::<(), Box<dyn std::error::Error>>(())
```

- Bounded, non-blocking MPMC queue of `u64` values.
- Named same-machine shared-memory channel with fixed slots and zero-copy
  receive. The channel requires protocol-conforming same-UID peers.
- MSRV 1.74; Linux x86-64 (GCC or Clang), Linux arm64 (Clang), macOS arm64.
- The crate compiles the production C sources; no separate native build.

Documentation: <https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/bindings/rust.md>

The Lean proof covers the sequentially-consistent kernel-event core. The
printer, compiler/atomic lowering, POSIX lifecycle, weak memory, and this FFI
wrapper are tested and audited, not proved. See the
[verification boundary](https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/concepts/verification-boundary.md).

License: CPAL-1.0.
