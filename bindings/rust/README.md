# mpmc-lean

Safe Rust wrapper for the `mpmc-lean` bounded MPMC queue and named
shared-memory channel.

```rust
use mpmc_lean::Queue;

let queue = Queue::new(1024)?;
queue.push(42)?;
assert_eq!(queue.pop(), Some(42));
# Ok::<(), Box<dyn std::error::Error>>(())
```

- Non-blocking, bounded MPMC queue of `u64` values.
- Named same-machine shared-memory channel with fixed slots and zero-copy
  receive.
- MSRV 1.74; Linux x86-64 (GCC or Clang), Linux arm64 (Clang), macOS arm64.
- Linux arm64 baseline (non-LSE) is supported.

The crate compiles the same production C sources as the C library. The
repository keeps those sources in `bindings/c/`; the published crate stages
them under `native/`.

Documentation: <https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/bindings/rust.md>

The Lean proof covers the sequentially-consistent kernel-event core. The
printer, compiler/atomic lowering, POSIX lifecycle, weak-memory refinement, and
this FFI wrapper are tested and audited, not proved. See the verification
boundary in the repository docs.

License: CPAL-1.0.
