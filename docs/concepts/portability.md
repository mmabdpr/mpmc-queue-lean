# Portability

## Supported hosts

| Host | C/C++ | Rust | C# | Shared memory |
|---|---|---|---|---|
| Linux x86-64, GCC 13+ or Clang 18+ | yes | yes | yes | yes |
| Linux arm64, Clang 18+ | yes | yes | yes | yes, LSE and baseline |
| macOS arm64, Apple Clang | yes | yes | yes | yes |
| Windows / MSVC | no | no | no | no |

The queue needs lock-free 16-byte atomics. On x86-64 the cell uses
`cmpxchg16b`; pass `-mcx16` when compiling header-only consumers. GCC may also
need `-latomic`. Clang's supported inline path does not need libatomic.

On Linux arm64, Clang is the supported compiler. The baseline build uses the
LL/SC path and works on non-LSE hardware. An LSE build (`-march=armv8.1-a+lse`)
must run on LSE-capable hardware. GCC arm64 is rejected by the Rust crate
because its `libatomic` lock-freedom depends on the runtime version; the Bazel
C/C++ matrix uses Clang on arm64.

Apple silicon is native. The 16-byte cell must be 16-byte aligned; the headers
assert the layout and `mpmc_create` returns `NULL` if the platform atomics are
not lock-free.

## Rust

- MSRV: Rust 1.74.
- The crate compiles the same production C sources as the C library.
- `cargo` builds use `bindings/rust/build.rs`; Bazel uses
  `link_deps = ["//bindings/c:mpmc"]` and does not run `build.rs`.
- Linux x86-64 supports GCC or Clang; Linux arm64 requires Clang; macOS uses
  Apple Clang.

## C# / .NET

- .NET 11, C# 15, `net11.0`.
- Supported package RIDs: `linux-x64`, `linux-arm64`, `osx-arm64`.
- Native assets live under `runtimes/<rid>/native/libmpmc.{so,dylib}` and are
  resolved by the package loader. `MPMC_LIBRARY_PATH` overrides the search for
  local development and must be absolute; the Bazel examples resolve their
  runfile path before first use.
- The library is marked AOT-compatible; the state machine and P/Invoke
  marshalling remain audited rather than proved.
- Test-only native hooks and managed seams are compiled only for the test
  profile and are excluded from production packages.

## Shared-memory filesystem requirements

The anchor, lock, and live sidecars require a local filesystem with coherent
`mmap` and `flock`. The implementation recognizes common local filesystem
classes and fails closed on network, cluster, FUSE, and unknown classes. This
is a local-filesystem gate, not a general bind-mount or remote-block-device
detector.

## Related

- [Queue concepts](queue.md)
- [Shared-memory concepts](shared-memory.md)
- [Verification boundary](verification-boundary.md)
- [Build operations](../operations/build.md)
