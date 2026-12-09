<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Portability

Which hosts, compilers, package targets, and filesystem classes this project supports.

## At a glance

- Linux x86-64, Linux arm64, and macOS arm64 support the queue, channel, Rust, and C#.
- Windows and MSVC are unsupported.
- The queue needs lock-free 16-byte atomics; x86-64 uses `cmpxchg16b`.
- Rust requires 1.74 and edition 2021; C# requires .NET 11 / C# 15.
- The shared-memory channel needs a local filesystem with coherent `mmap` and `flock`.

## Supported hosts

| Host                               | Queue | Channel | Rust | C#  | Notes                                                                  |
| ---------------------------------- | ----- | ------- | ---- | --- | ---------------------------------------------------------------------- |
| Linux x86-64, GCC 13+ or Clang 18+ | yes   | yes     | yes  | yes | Needs CX16; GCC may need `-latomic`.                                   |
| Linux arm64, Clang 18+             | yes   | yes     | yes  | yes | LSE and baseline non-LSE builds. GCC is not supported for the channel. |
| macOS arm64, Apple Clang           | yes   | yes     | yes  | yes | No `libatomic`.                                                        |
| Windows / MSVC                     | no    | no      | no   | no  | Unsupported.                                                           |

### 16-byte atomics

The queue needs lock-free 16-byte atomics. On x86-64 the cell uses
`cmpxchg16b`.

- Header-only builds need `-mcx16`; Bazel consumers of the compiled target do
  not.
- Linux links `-latomic` when the compiler asks.

### Linux arm64

On Linux arm64, use Clang.

- An LSE build (`-march=armv8.1-a+lse`) requires an LSE-capable CPU.
- The baseline build uses LL/SC and runs on non-LSE hardware, with no
  lock-freedom claim.

## Rust

- MSRV 1.74, edition 2021.
- The crate compiles the same production C sources as the C library.
- Cargo uses `bindings/rust/build.rs`; Bazel uses
  `link_deps = ["//bindings/c:mpmc"]` and does not run `build.rs`.
- Linux x86-64 supports GCC or Clang; Linux arm64 requires Clang; macOS uses
  Apple Clang.

## C# / .NET

- .NET 11, C# 15, `net11.0`.
- Package RIDs: `linux-x64`, `linux-arm64`, `osx-arm64`.
- Native assets live under `runtimes/<rid>/native/libmpmc.{so,dylib}`.
  `MPMC_LIBRARY_PATH` overrides the search and must be absolute.
- The Linux arm64 asset uses LSE and refuses non-LSE CPUs at first native use.
- Test-only seams are excluded from production packages.

## Shared-memory filesystem

The anchor, lock, and live sidecars need a local filesystem with coherent
`mmap` and `flock`.

- Common local filesystem classes are recognized.
- Network, cluster, FUSE, and unknown classes fail closed.
- This is a local-filesystem gate, not a general mount or remote-block-device
  detector.

## See also

- [Queue](queue.md)
- [Shared-memory channel](shared-memory.md)
- [Verification boundary](verification-boundary.md)
- [Build](../operations/build.md)
