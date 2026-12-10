<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Security policy

`mpmc-lean` ships a bounded MPMC queue and a same-machine shared-memory channel
for critical software; the C/C++ library is small and allocation-free on the hot
path, but it is not verified end to end.

See the trusted computing base in [`docs/design/proof.md`](docs/design/proof.md).

## Reporting a vulnerability

Report suspected memory-safety, undefined-behavior, data-race, or API-contract
issues privately to <git@mohammadmahdi.com>.

Include the platform, compiler, sanitizer output if available, and a minimal
reproducer. Do not open a public issue before a fix is available.

## Supported versions

Only the latest tagged release receives security fixes. Include the release tag
or commit in the report. We aim to acknowledge reports within seven days.

## Scope

### In scope

- The public C API in `bindings/c/include/mpmc.h`,
  `bindings/c/include/mpmc/shm.h`, and the C++ wrapper in
  `bindings/cpp/include/mpmc/shm.hpp`.
- The hand-written allocation/initialization and channel implementation in
  `bindings/c/src/mpmc.c`, `bindings/c/src/mpmc_shm.c`, and
  `bindings/c/include/mpmc/detail/impl.h`.
- The safe Rust wrappers in `bindings/rust/src/lib.rs` and
  `bindings/rust/src/shm.rs`, and their build script.
- The safe C# binding in `bindings/csharp/Mpmc.Lean/`.
- The generated kernel in `bindings/c/include/mpmc/detail/kernel.inc`.
- Build, install, and packaging files.

### Out of scope

- Correctness of the C compiler or its 16-byte atomic lowering.
- Documented unmechanized obligations: lock-freedom, liveness, and full
  C11/C++ refinement.
- Misuse such as destroying a queue in use or passing a non-NULL pointer not
  returned by `mpmc_create`.
- A malicious or protocol-breaking same-UID peer. The channel contract assumes
  protocol-conforming peers; see
  [`docs/concepts/shared-memory.md`](docs/concepts/shared-memory.md#trust-contract).

Implementation defects in the advertised API remain in scope even when the
corresponding refinement theorem is unproved.
