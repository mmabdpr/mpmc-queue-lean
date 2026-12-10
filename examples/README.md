<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Examples

These are six scenarios with the same names and intent in every binding, plus a
cross-language shared-memory demo and the wire format that scenario 06
implements.

Every runnable example uses only the public API; payload sizes and threading
details follow each binding's idioms.

## Scenarios

| #   | Scenario                             | C                                          | C++                                                | Rust                                               | C#                                                     |
| --- | ------------------------------------ | ------------------------------------------ | -------------------------------------------------- | -------------------------------------------------- | ------------------------------------------------------ |
| 01  | Bounded FIFO job queue               | [c/01_job_queue.c](c/01_job_queue.c)       | [cpp/01_job_queue.cpp](cpp/01_job_queue.cpp)       | [rust/01_job_queue.rs](rust/01_job_queue.rs)       | [csharp/01_job_queue.cs](csharp/01_job_queue.cs)       |
| 02  | Multi-producer / multi-consumer pool | [c/02_worker_pool.c](c/02_worker_pool.c)   | [cpp/02_worker_pool.cpp](cpp/02_worker_pool.cpp)   | [rust/02_worker_pool.rs](rust/02_worker_pool.rs)   | [csharp/02_worker_pool.cs](csharp/02_worker_pool.cs)   |
| 03  | Two-process ping-pong                | [c/03_ping_pong.c](c/03_ping_pong.c)       | [cpp/03_ping_pong.cpp](cpp/03_ping_pong.cpp)       | [rust/03_ping_pong.rs](rust/03_ping_pong.rs)       | [csharp/03_ping_pong.cs](csharp/03_ping_pong.cs)       |
| 04  | Zero-copy frames                     | [c/04_zero_copy.c](c/04_zero_copy.c)       | [cpp/04_zero_copy.cpp](cpp/04_zero_copy.cpp)       | [rust/04_zero_copy.rs](rust/04_zero_copy.rs)       | [csharp/04_zero_copy.cs](csharp/04_zero_copy.cs)       |
| 05  | Backpressure and cleanup             | [c/05_backpressure.c](c/05_backpressure.c) | [cpp/05_backpressure.cpp](cpp/05_backpressure.cpp) | [rust/05_backpressure.rs](rust/05_backpressure.rs) | [csharp/05_backpressure.cs](csharp/05_backpressure.cs) |
| 06  | Streamed 4/8 GiB object              | [c/06_large_object.c](c/06_large_object.c) | [cpp/06_large_object.cpp](cpp/06_large_object.cpp) | [rust/06_large_object.rs](rust/06_large_object.rs) | [csharp/06_large_object.cs](csharp/06_large_object.cs) |

## Run

```sh
bazel test -c opt //examples/...
```

Each C, C++, C#, and Rust scenario is a Bazel test, so one command compiles and
runs it. The Rust tests are named `<scenario>_test`; the other bindings use the
scenario name. Examples 03–06 use system shared memory and are tagged
`no-sandbox` where the sandbox hides the host namespace.

## What each one shows

| Example | Lesson                                                                                               |
| ------- | ---------------------------------------------------------------------------------------------------- |
| 01      | Full and empty return values; FIFO order.                                                            |
| 02      | Exactly-once jobs with several producers and consumers.                                              |
| 03      | Unique names, bounded retry, deadlines, and cleanup on error.                                        |
| 04      | Reserve, write in place, publish, and read in place.                                                 |
| 05      | Treat `no_buffer` as backpressure and retire a channel cleanly.                                      |
| 06      | Chunk a logical 4/8 GiB object over a dedicated channel; verify every byte without materializing it. |

## Cross-language demo

The [C++/C#/Rust shared-memory demo](cross_language/README.md) starts three
separate binaries that create and attach to the same named channels and
exchange a deterministic hello/echo sequence. Run it with:

```sh
bazel test -c opt //examples/cross_language:cross_language_test --test_output=all
```

## Wire-format reference

[`large_object/README.md`](large_object/README.md) specifies the chunked stream
used by scenario 06 in all four bindings and by the streamed-object benchmark.
It documents an on-the-wire protocol, not a runnable target.

## Layout

| Path                                                                                                       | Role                                                                                                |
| ---------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------- |
| `c/`, `cpp/`, `csharp/`, `rust/`                                                                           | The six scenarios, one source file per scenario and binding                                         |
| `cross_language/`                                                                                          | C++ creator plus C# and Rust participants, runner, and demo README                                  |
| `large_object/README.md`                                                                                   | Wire-format reference for scenario 06                                                               |
| `cpp/example_format.h`                                                                                     | C++17 formatting helper shared by the C++ scenarios                                                 |
| `csharp/NativePath.cs`                                                                                     | Resolves `MPMC_LIBRARY_PATH` before the first P/Invoke                                              |
| `csharp/Mpmc.Lean.Examples.csproj`                                                                         | Analyzer and format-coverage project; also compiles the cross-language C# participant               |
| `csharp/examples.bzl`, `rust/examples.bzl`                                                                 | Bazel macros that declare the C# tests and Rust binaries with shell tests                           |
| `rust/Cargo.toml`, `rust/Cargo.lock`                                                                       | Cargo lint/test manifest and pinned lock for the Rust scenarios and cross-language Rust participant |
| `rust/run.sh`, `cross_language/run.sh`                                                                     | Test runners for the Rust scenarios and the cross-language demo                                     |
| `c/BUILD.bazel`, `cpp/BUILD.bazel`, `csharp/BUILD.bazel`, `rust/BUILD.bazel`, `cross_language/BUILD.bazel` | Target declarations                                                                                 |

## See also

- [C](../docs/bindings/c.md), [C++](../docs/bindings/cpp.md),
  [Rust](../docs/bindings/rust.md), [C#](../docs/bindings/csharp.md)
- [Queue concepts](../docs/concepts/queue.md),
  [shared-memory concepts](../docs/concepts/shared-memory.md)
