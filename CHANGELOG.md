<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Changelog

## 0.3.1

- Fix the Linux/GCC source-archive link of the Rust examples: re-link libc
  after the C archive so glibc's merged pthread symbols resolve, and add a
  GCC 13 CI lane that builds and tests the Rust examples.
- Prohibit C coverage suppressions: a line or branch no test can reach is
  deleted as dead code or made reachable by a testability refactor and covered
  by a real test. The coverage lane fails closed while
  `tools/coverage/suppressions.txt` exists, so a suppression cannot silently
  hide a missing test or shrink the covered set.

## 0.3.0

- Add `mpmc_shm_requeue`: a zero-copy, single-use disposition that appends a
  received message's descriptor to the data-queue tail as a new publication
  event. It never copies the payload, never falls back to release, and is
  allowed after retirement for a token already issued. Requeue is a cooperative
  retry, not crash recovery or exactly-once delivery.
- Add fluent disposition terminals in C++20, Rust, and C#
  (`for_each_disposition`/`try_for_each_disposition` equivalents). `Ack`
  releases and continues; `AckAndStop` releases and stops; `Requeue` requeues
  and stops with a normal `Requeued` status. Failed requeues are cleanup faults
  with a separate native status and counters. C++ uses a distinct
  `disposition_borrow` with no public pointer accessor and no `pin()`.
- Add cooperative monotonic deadlines to the fluent recipes (C++
  `deadline`/`timeout`, Rust `deadline`/`timeout`, C# `WithTimeout`). They are
  checked at attempt boundaries, never preempt an in-flight callback, and
  produce a normal `TimedOut` status. Existing terminals remain unchanged when
  no deadline is set.
- Add `mpmc_shm_remove_if_generation` and binding wrappers. The authenticated
  generation is checked inside the existing namespace lock before any mark or
  unlink; a stale supervisor gets `MISMATCH` and leaves a replacement
  untouched.
- Add `mpmc_shm_atomic_backend_class()` and binding observations for the
  compiled atomic backend after the runtime CPU gate. This is a capability
  observation, not a lock-freedom proof.
- Extend `Mpmc/Shm.lean` with an abstract requeue transition: one token
  consumed, payload and length preserved, one descriptor appended, queue
  partition preserved, and horizon failure modeled as a leak. The C path and
  wrappers remain audited/tested, not proved end to end.
- Add C/C++/Rust/C# tests for requeue ordering, empty payloads, wrong-owner
  rejection, retired channels, generation fencing, deadlines, callback
  cleanup, C# disposal during a disposition callback, and abrupt death
  immediately after a successful requeue push.
- No crash recovery, at-least-once delivery, exactly-once delivery, paused-peer
  reclamation, or end-to-end lock-freedom claim is added.
- Mark the Rust `Config` as `Clone` but not `Copy`: `Channel::connect` takes it
  by value, so callers clone it to reuse the same configuration.
- Fix C++ `timeout` and backoff tick conversion for huge integral durations:
  integral periods now use exact checked conversion and saturate at the clock
  maximum instead of rounding through `long double`.
- Strengthen C# requeue-failure coverage with a test-only native
  release-attempt counter, proving a failed requeue does not fall back to
  release.
- Correct Rust requeue docs: a definite slot leak is limited to accepted
  `Exhausted`/`Corrupt`; rejected or unknown outcomes do not claim one.

## 0.2.0

- Add zero-copy fluent consumers for the shared-memory channel in C++20,
  Rust, and C#. C++ provides a pointer-free `borrow_ref`/`pinned_borrow`
  surface and conjunctive destructive `keep_if_*` conditions; Rust provides a
  higher-ranked `Consume` callback over `&[u8]`; C# provides a `ref struct`
  `ShmBorrow` with `scoped` delegates. Terminals share take/attempt-budget,
  `Empty`/`Removed`, exact-disposition, and cleanup-observability semantics.
  C keeps the trusted raw token API. Add the additive
  `mpmc_shm_fork_epoch()` getter, C++20 `mpmc::mpmc_fluent` install target,
  compile-fail coverage, and fork/stop/pin/recipe-snapshot tests. C++
  `for_each_byte` passes bytes by value and refuses `pin()` during the visit;
  `pinned_borrow` has no visitor. C# and Rust expose recycle-failure counters,
  including failures observed during callback unwind.
- Restructure the repository around `bindings/{c,cpp,rust,csharp}`, replace
  the CMake build with Bazel, add six runnable examples per language, and
  rewrite the usage/API documentation as a structured set of concepts,
  bindings, operations, and design pages. Cargo and `dotnet pack` remain the
  crates.io/NuGet packaging paths; Lake remains the proof build. The C# test
  suite now runs through Bazel with NUnitLite.
- Add the safe C# 15 / .NET 11 `Mpmc.Lean` package for the in-process queue
  and the shared-memory channel. It exposes scoped zero-copy callbacks,
  copy-out receive, retained reservation/receive sessions, strict UTF-8
  names, and a closed native-asset resolver. The package supports macOS arm64,
  Linux x64, and Linux arm64.
- Replace the C# striped admission gate and session finalizers with
  per-operation `SafeHandle.DangerousAddRef`/`DangerousRelease` leases.
  Sessions have no finalizers; an abandoned session may leak its token, but
  finalizer ordering can no longer unmap memory still reachable by an
  operation. The ready-to-use `MpmcQueue`/`ShmChannel` API is unchanged.
- Add source-level CBMC checks for `mpmc_queue_bytes`, the production
  shared-memory layout arithmetic over the full 64-bit input domain, the
  in-place initializer at fixed capacity, and one small printed-kernel FIFO
  schedule. The bounded harnesses use a verification-only atomic-hook profile;
  `docs/operations/verify.md` records the exact bounds and the remaining trusted
  computing base. GenMC 0.20 was evaluated and does not model the
  16-byte pair CAS faithfully, so no weak-memory verification result is
  claimed.
- Add the C# test suite, process harness, production package consumer, and
  CI matrix. Tests cover queue MPMC behavior, shared-memory semantics,
  exactly-once multi-process delivery, callback lifetime, disposal races,
  status mapping, and zero-allocation hot paths.
- Add a real runtime LSE check to the in-process arm64 queue path. An
  LSE-compiled build now refuses a CPU without `HWCAP_ATOMICS` before
  executing `caspal`/`casal`, and a test-only seam (`MPMC_TEST_LSE_UNAVAILABLE`)
  exercises both in-process and shared-memory refusal paths on ordinary arm64
  CI runners.
- Add named same-machine shared-memory channels: a bounded MPMC FIFO of
  fixed-size slots shared by ordinary processes, with zero-copy receive,
  optional zero-copy send, and no broker, daemon, or helper thread.
- Add the C API in `include/mpmc/shm.h`: `mpmc_shm_connect`,
  `mpmc_shm_close`, `mpmc_shm_remove`, `mpmc_shm_recover`, `mpmc_shm_send`,
  `mpmc_shm_try_reserve`/`publish`/`cancel`, `mpmc_shm_try_recv`/`release`,
  versioned `mpmc_shm_config`, single-use tickets/messages,
  `mpmc_shm_strerror`, and informational getters and ABI fingerprints.
- Add the header-only C++17 `mpmc::shm` wrapper in `include/mpmc/shm.hpp`:
  move-only `channel`/`message`, `send_with`, status-returning non-blocking
  operations, and an always-on close-with-live-message check.
- Add the safe `mpmc_lean::shm` Rust module: `Config::new`,
  `trust_peers(Peers::SameUid)`, `Channel::connect`, `try_send`, `send_with`
  with an HRTB closure, borrowing `Message` with release on `Drop`,
  `Channel::remove`, and `Channel::recover`.
- Add the shared-memory implementation in `bindings/c/src/mpmc_shm.c` and the audited
  inline IPC atomic backend: x86-64 `lock cmpxchg16b`/`lock cmpxchgq`, arm64
  LSE `caspal`/`casal`, and baseline arm64 `ldaxp`/`stlxp` plus an
  `ldaxr`/`stlxr` hint loop. The shared-memory path does not use libatomic;
  GCC arm64 is rejected.
- Add `Mpmc/ShmLayout.lean` (layout constants, offsets, non-overlap,
  alignment, no signed-64-bit overflow, payload/descriptor containment) and
  `Mpmc/Shm.lean` (abstract slot-ownership/FIFO model, F/R/D/M/L partition,
  ticket linearity, crash/leak semantics) under sequential consistency.
  `docs/design/proof.md` section 9 records the exact claims and the remaining gaps.
- Add the crash-safe lifecycle: persistent per-user anchor, namespace and
  `.live` sidecars, frozen ownership prefix, bounded last-close cleanup,
  reclaim after an authenticated prefix, explicit post-witness pre-prefix
  recovery with an object-bound nonce, and fail-closed handling of
  anchor/sidecar replacement.
- Add shared-memory tests: C API/lifecycle, C++ wrapper, single-process core,
  two-process fork/attach, geometry/limits, Rust single-process and
  multi-process exactly-once tests, and the IPC atomics audit
  (`tools/check_shm_atomics.sh`).
- Add streamed large-object examples in C, C++, Rust, and C# for logical
  4 GiB/8 GiB objects over a dedicated channel. The default `document` kind is
  a fixed-layout synthetic record with string, map, tree, graph, and blob
  sections; `array` and 32-byte `records` remain sensitivity rows. The wire
  format uses a 64-byte header, checked chunk geometry, and a cumulative
  word-wise FNV-1a-style hash. The four examples and
  `tools/document_reference.py` share golden conformance vectors. Add the
  comparative `bench/large_compare` harness with mpmc, iceoryx2, Redis, and
  NATS adapters, plus the matrix runner and summarizer
  (`tools/bench_large_compare.py`, `tools/summarize_large_compare.py`) with a
  plan, unpaired summary, paired deltas, and synchronized four-stream mode.
  The runner holds a per-user lock so overlapping matrices are refused.
  Clean macOS 1P1C, as-written, four-stream, 4/8 GiB, short-tail, and 8/16 MiB
  runs are recorded in `bench/large_compare/README.md`; pinned-Linux
  publication and the 4P4C competing pilot remain outstanding. Add the checked C++
  `mpmc::shm::message::release()`, which consumes the token, returns the C
  status, and invalidates the message and its views even when recycling fails;
  the Rust `Message::release()` mirrors it with `ReleaseError`.
  Add `bench/shm/large_object_bench.cpp` and
  `tools/bench_large_objects.sh` for chunk/object-size throughput, tail
  latency, copy-vs-zero-copy, and peak RSS measurements.
- Add the multi-process shared-memory benchmark harness
  (`bench/shm/shm_bench.cpp`) and its run and reporting rules in
  `docs/operations/benchmark.md`. The page describes the measurements; it does
  not contain a clean-commit comparison table. It is not a preregistered
  statistical verdict; the protocol is in
  `docs/design/shared-memory-design.md`.
- Add `docs/concepts/shared-memory.md` and a shared-memory section in `docs/bindings/index.md`.
- Baseline (non-LSE) arm64 shared memory is explicitly experimental and makes
  no lock-freedom claim until the marker/split-read lemma and real-hardware
  evidence are in place. Functional QEMU Cortex-A72 (ARMv8.0, no LSE) runs
  cover the CTest suite and Rust tests; they are not bare-metal or progress
  evidence.

## 0.1.1

- Add the safe `mpmc-lean` Rust crate at the repository root. It compiles the
  same generated C kernel, exposes `Queue` with non-blocking `push`/`pop`, and
  is `Send + Sync` without requiring callers to use `unsafe`.
- Support baseline Linux arm64, including non-LSE hardware, with Clang 18.
  Clang's baseline lowering uses LDXP/STXP; GCC arm64 is rejected because
  its libatomic lock-freedom depends on the runtime version.
- Add Rust FIFO, edge-value, randomized sequential, mixed-role, and concurrent
  exactly-once tests, including optimized (`--release`) coverage and Linux
  x86-64 Clang, a Linux arm64 Clang CI job, a GCC arm64 rejection check, and
  macOS CI jobs.
- Add Rust source-archive verification, Cargo dependency updates, and release
  version/lockfile documentation.

## 0.1.0 - 2026-11-18

- First public release of `mpmc-lean`.
- Bounded MPMC queue with a power-of-two capacity from 2 to 2^24, one 64-bit
  payload per entry, FIFO ordering, and a cell/marker design built to be lock-free.
- Lean 4.36 proof of the sequentially consistent kernel-event core: safety,
  FIFO, the cell protocol, stage simulation, finite global runs, and
  linearizable histories with real invocation, linearization, and response
  positions.
- Generated C kernel, C11/C++17 header API, static and shared libraries,
  CMake and pkg-config packages, FFI and installed consumers.
- CI on Linux x86-64 (GCC and Clang), Linux arm64, and macOS arm64, including
  Debug, ASan/UBSan, and TSan jobs. Annotated tag releases rebuild and verify
  the source, headers, checksums, and installed package before publishing.
- Documented trusted computing base: the C printer, compiler and 16-byte
  atomic lowering, allocation/initialization wrapper, C11/C++ lowering, and
  kernel-level progress. The C library is not proved end to end.
- Licensed under CPAL-1.0; see `LICENSE` and `NOTICE`.
