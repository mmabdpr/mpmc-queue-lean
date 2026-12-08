<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Cross-language shared-memory demo

Three separate processes written in C++, C#, and Rust exchange messages over
the same named shared-memory channels. The C++ process creates the channels;
the C# and Rust processes attach by name. Each binary sends one `hello` and one
`echo` to every other language and receives one of each from both.

## Run

```sh
bazel test -c opt //examples/cross_language:cross_language_test --test_output=all
```

The C++ node is the creator. It prints `cross_language: ready` after creating
the channels, then the runner starts the C# and Rust nodes. Each node prints a
summary such as:

```text
cross_language: cpp sent=4 received=4 peers=cpp:0,csharp:2,rust:2
```

The test exits nonzero on a missing message, an unexpected payload, a native
failure, or a timeout. On platforms without POSIX shared memory, or on Linux
without a writable `/dev/shm`, the runner prints `SKIP` and exits zero.

## Protocol

The channel geometry is 16 slots of 128 bytes with the same-UID peer contract.
Each participant has one inbox named `<base>-to-cpp`, `<base>-to-csharp`, or
`<base>-to-rust`. The creator creates all three; every process attaches to all
three because it needs to send to its peers' inboxes.

A message is one UTF-8 string with six space-separated fields:

```text
mpmc-xlang/1 <source> <destination> <phase> <step> <value>
```

| Field         | Values                                                       |
| ------------- | ------------------------------------------------------------ |
| `source`      | `cpp`, `csharp`, or `rust`                                   |
| `destination` | The recipient, which is always the inbox owner               |
| `phase`       | `hello` or `echo`                                            |
| `step`        | `0` for `hello`, `1` for `echo`                              |
| `value`       | The sender id for `hello` (`1`, `2`, or `3`), `6` for `echo` |

Every process runs the same deterministic sequence:

1. Connect to the three named inboxes.
2. Send a `hello` with its language id to each peer's inbox.
3. Receive one `hello` from each peer in its own inbox and verify the exact
   bytes, including the source and destination fields.
4. Send an `echo` with value `6` (the sum of the three language ids) to each
   peer's inbox.
5. Receive one `echo` from each peer and verify the exact bytes.
6. Print the sent/received summary.

Because each receiver has a dedicated FIFO, the sequence does not depend on
which process runs first or how the operating system schedules the sends.

## Files

| File             | Role                                    |
| ---------------- | --------------------------------------- |
| `cpp_node.cpp`   | Creator and participant; also cleans up |
| `csharp_node.cs` | C# participant using `ShmChannel`       |
| `rust_node.rs`   | Rust participant using `mpmc_lean::shm` |
| `run.sh`         | Starts all three and validates the run  |
| `BUILD.bazel`    | Binary and test targets                 |

The C++ and Rust nodes link the compiled C library statically. The C# node
loads the shared library named by `MPMC_LIBRARY_PATH`, which the runner sets
from the Bazel runfiles.
