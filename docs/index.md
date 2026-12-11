<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Documentation

Start with [Getting started](getting-started.md), then use the tables below to
find a language, an operation, or a design topic. The [documentation
style](style.md) explains how these pages are written.

## Choose a path

| I want to...                                   | Start with                                                                |
| ---------------------------------------------- | ------------------------------------------------------------------------- |
| Build the repository and run a first queue     | [Getting started](getting-started.md)                                     |
| Run the runnable examples                      | [Examples](../examples/README.md)                                         |
| Use the queue or channel from C                | [C binding](bindings/c.md)                                                |
| Use C++                                        | [C++ binding](bindings/cpp.md)                                            |
| Use Rust                                       | [Rust binding](bindings/rust.md)                                          |
| Use C# / .NET                                  | [C# binding](bindings/csharp.md)                                          |
| Understand the queue and channel semantics     | [Queue](concepts/queue.md) and [shared memory](concepts/shared-memory.md) |
| Check platform and compiler support            | [Portability](concepts/portability.md)                                    |
| Know what is proved and what is not            | [Verification boundary](concepts/verification-boundary.md)                |
| Benchmark the queue, channel, or large objects | [Benchmarks](operations/benchmark.md)                                     |
| Build, test, verify, or release                | [Operations](#operations)                                                 |
| See why the design works                       | [Proof](design/proof.md) and [algorithm](design/algorithm.md)             |
| Contribute, release, or report a vulnerability | [Project and reference](#project-and-reference)                           |

## Start here

| Guide                                                       | What it covers                                                       |
| ----------------------------------------------------------- | -------------------------------------------------------------------- |
| [Getting started](getting-started.md)                       | Build, first queue, first channel, SDK install, next steps.          |
| [Examples](../examples/README.md)                           | Six scenarios with the same names in every binding.                  |
| [Cross-language demo](../examples/cross_language/README.md) | C++, C#, and Rust processes sharing named channels.                  |
| [Large-object stream](../examples/large_object/README.md)   | Wire format and chunked transfer used by the large-object benchmark. |

## Concepts

| Page                                                       | What it explains                                           |
| ---------------------------------------------------------- | ---------------------------------------------------------- |
| [Queue](concepts/queue.md)                                 | Guarantees, limits, and rules for the in-process FIFO.     |
| [Shared-memory channel](concepts/shared-memory.md)         | Guarantees, progress, trust, lifecycle, and large objects. |
| [Portability](concepts/portability.md)                     | Supported hosts, compilers, atomics, and package targets.  |
| [Verification boundary](concepts/verification-boundary.md) | The three evidence kinds and what each one covers.         |

## Bindings

Every language exposes the same operations under different names. Start with the
[bindings overview](bindings/index.md) for the operation matrix, then open a
language page.

| Page                                                               | What it covers                                     |
| ------------------------------------------------------------------ | -------------------------------------------------- |
| [Bindings overview](bindings/index.md)                             | Operation matrix across C, C++, Rust, and C#.      |
| [C](bindings/c.md)                                                 | Canonical native API and implementation.           |
| [C++](bindings/cpp.md)                                             | RAII wrappers and exceptions.                      |
| [Rust](bindings/rust.md)                                           | Safe ownership and typed `Result` errors.          |
| [C#](bindings/csharp.md)                                           | `SafeHandle` lifetime, scoped spans, and sessions. |
| [Rust crate README](../bindings/rust/README.md)                    | Crate usage and fluent-consumer example.           |
| [C# source and packaging](../bindings/csharp/README.md)            | Build, test, and package the .NET binding.         |
| [Mpmc.Lean package README](../bindings/csharp/Mpmc.Lean/README.md) | NuGet package overview and public API.             |

## Operations

| Guide                                               | What it covers                                                    |
| --------------------------------------------------- | ----------------------------------------------------------------- |
| [Build](operations/build.md)                        | Toolchain, commands, SDK install, and package staging.            |
| [Tests](operations/test.md)                         | Full suite, per-binding tests, sanitizers, and proof checks.      |
| [Coverage](operations/coverage.md)                  | Unit line and branch baseline, runner, exclusions, and tool pins. |
| [Rust branch coverage](operations/rust-coverage.md) | Pinned nightly lane, checksums, and the 100% branch gate.         |
| [Benchmarks](operations/benchmark.md)               | Queue, channel, fluent, large-object, and C# lease measurements.  |
| [Source-level verification](operations/verify.md)   | CBMC checks, labels, and what is not source-verified.             |
| [Source quality](operations/quality.md)             | Local and hosted gates, analyzers, audits, and CodeQL.            |
| [Release](operations/release.md)                    | Tagging, publishing, assets, and recovery.                        |

### Benchmark harness reference

| Page                                                        | What it covers                                             |
| ----------------------------------------------------------- | ---------------------------------------------------------- |
| [Shared-memory harness](../bench/shm/README.md)             | Multi-process benchmark, ablation, and validity rules.     |
| [Shared-memory protocol](../bench/shm/PROTOCOL.md)          | Preregistered endpoints, parameters, and decision rule.    |
| [C# lease benchmark](../bench/csharp/README.md)             | `SafeHandle` lease measurement details.                    |
| [Large-object comparison](../bench/large_compare/README.md) | Matrix, adapters, metrics, artifacts, and claims boundary. |

### Verification harness reference

| Page                                        | What it covers                                        |
| ------------------------------------------- | ----------------------------------------------------- |
| [CBMC harnesses](../verification/README.md) | Source-level harnesses consumed by the verify script. |

## Design

| Page                                                   | What it covers                                                 |
| ------------------------------------------------------ | -------------------------------------------------------------- |
| [Algorithm](design/algorithm.md)                       | Layout, slot invariant, push, pop, hints, and memory ordering. |
| [Proof](design/proof.md)                               | Theorem inventory, model scope, and trusted base.              |
| [Shared-memory design](design/shared-memory-design.md) | Layout, ABI, lifecycle, crash semantics, and performance.      |
| [Cooperative disposition](design/disposition.md)       | Deadlines, retry, and fenced retirement semantics.             |
| [Fluent consumers](design/fluent-api.md)               | Zero-copy consumer contract for C++, C#, Rust, and C.          |
| [C# design](design/csharp-design.md)                   | .NET projection, lifetime, interop, and performance.           |

## Project and reference

| Page                                              | What it covers                                            |
| ------------------------------------------------- | --------------------------------------------------------- |
| [Contributing](../CONTRIBUTING.md)                | Checks, branch rules, generated files, and scope.         |
| [Documentation style](style.md)                   | Rules used for every page in this documentation set.      |
| [Agent workflow](../AGENTS.md)                    | Branch, merge-gate, review, and release rules for agents. |
| [Releasing](../RELEASING.md)                      | Release policy and the full checklist pointer.            |
| [Security policy](../SECURITY.md)                 | Reporting a vulnerability and supported versions.         |
| [Changelog](../CHANGELOG.md)                      | Release history.                                          |
| [Repository README](../README.md)                 | Project overview and quick start.                         |
| [`LICENSE`](../LICENSE) and [`NOTICE`](../NOTICE) | CPAL-1.0 licensing.                                       |

## All docs

Every tracked Markdown page, grouped by directory. The top-level `README.md` is
the repository entry point; this page is the documentation hub.

| Area         | Pages                                                                                                                                                                                                                                                                                               |
| ------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Start here   | [Getting started](getting-started.md), [Examples](../examples/README.md), [Cross-language demo](../examples/cross_language/README.md), [Large-object stream](../examples/large_object/README.md)                                                                                                    |
| Concepts     | [Queue](concepts/queue.md), [Shared-memory channel](concepts/shared-memory.md), [Portability](concepts/portability.md), [Verification boundary](concepts/verification-boundary.md)                                                                                                                  |
| Bindings     | [Overview](bindings/index.md), [C](bindings/c.md), [C++](bindings/cpp.md), [Rust](bindings/rust.md), [C#](bindings/csharp.md), [Rust crate](../bindings/rust/README.md), [C# source](../bindings/csharp/README.md), [Mpmc.Lean package](../bindings/csharp/Mpmc.Lean/README.md)                     |
| Operations   | [Build](operations/build.md), [Tests](operations/test.md), [Coverage](operations/coverage.md), [Rust branch coverage](operations/rust-coverage.md), [Benchmarks](operations/benchmark.md), [Verification](operations/verify.md), [Quality](operations/quality.md), [Release](operations/release.md) |
| Benchmarks   | [Shared-memory harness](../bench/shm/README.md), [Protocol](../bench/shm/PROTOCOL.md), [C# lease](../bench/csharp/README.md), [Large-object comparison](../bench/large_compare/README.md)                                                                                                           |
| Design       | [Algorithm](design/algorithm.md), [Proof](design/proof.md), [Shared-memory design](design/shared-memory-design.md), [Disposition](design/disposition.md), [Fluent API](design/fluent-api.md), [C# design](design/csharp-design.md)                                                                  |
| Project      | [Contributing](../CONTRIBUTING.md), [Style](style.md), [Agent workflow](../AGENTS.md), [Releasing](../RELEASING.md), [Security](../SECURITY.md), [Changelog](../CHANGELOG.md), [README](../README.md)                                                                                               |
| Verification | [CBMC harnesses](../verification/README.md)                                                                                                                                                                                                                                                         |

## Status

- Lean checks the sequentially-consistent kernel-event core.
- CBMC checks selected C functions.
- The compiler, 16-byte atomic lowering, POSIX lifecycle, weak memory, the Rust
  FFI layer, the C# state machine, and progress are trusted or tested.
- Read the [verification boundary](concepts/verification-boundary.md) before
  relying on a proof claim.

## License

CPAL-1.0. See [`LICENSE`](../LICENSE) and [`NOTICE`](../NOTICE).
