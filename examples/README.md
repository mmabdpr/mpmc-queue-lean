# Examples

Five runnable scenarios, implemented in every binding with the same names and
the same behavior. The examples use the public API only; they do not use test
hooks or private headers.

| # | Scenario | C | C++ | Rust | C# |
|---|---|---|---|---|---|
| 01 | Bounded FIFO job queue | `c/01_job_queue.c` | `cpp/01_job_queue.cpp` | `rust/01_job_queue.rs` | `csharp/01_job_queue.cs` |
| 02 | Multi-producer / multi-consumer worker pool | `c/02_worker_pool.c` | `cpp/02_worker_pool.cpp` | `rust/02_worker_pool.rs` | `csharp/02_worker_pool.cs` |
| 03 | Two-process shared-memory ping-pong | `c/03_ping_pong.c` | `cpp/03_ping_pong.cpp` | `rust/03_ping_pong.rs` | `csharp/03_ping_pong.cs` |
| 04 | Zero-copy send/receive frames | `c/04_zero_copy.c` | `cpp/04_zero_copy.cpp` | `rust/04_zero_copy.rs` | `csharp/04_zero_copy.cs` |
| 05 | Bounded backpressure and cleanup | `c/05_backpressure.c` | `cpp/05_backpressure.cpp` | `rust/05_backpressure.rs` | `csharp/05_backpressure.cs` |

## Run

```sh
bazel test -c opt //examples/...
```

The examples are Bazel test targets, so the same command compiles and runs
them. Shared-memory examples are POSIX-only and are tagged `no-sandbox` on
platforms where the test sandbox hides the host shared-memory namespace and the
per-user anchor directory.

## Notes

- Scenario 01 shows the queue's full/empty return convention.
- Scenario 02 uses exactly-once accounting; a duplicate or missing job fails
  the example.
- Scenario 03 uses a unique name per run, a bounded empty-retry loop, and a
  deadline. It closes and removes its names on every error path.
- Scenario 04 writes a small frame directly into a reserved slot and reads it
  in place; it never retains the scoped view.
- Scenario 05 treats `no_buffer` as backpressure, not as an error, and verifies
  orderly retirement.

See the binding pages for the API used by each language:
[C](../docs/bindings/c.md), [C++](../docs/bindings/cpp.md),
[Rust](../docs/bindings/rust.md), [C#](../docs/bindings/csharp.md).
