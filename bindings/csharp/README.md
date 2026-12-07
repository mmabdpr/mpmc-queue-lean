<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Mpmc.Lean .NET binding

Source, tests, and packaging for the safe C# 15 / .NET 11 binding. User
documentation is [`docs/bindings/csharp.md`](../../docs/bindings/csharp.md); the
design is [`docs/design/csharp-design.md`](../../docs/design/csharp-design.md).

## Build and test

Requirements: .NET SDK 11.0.100, Bazel, and Clang.

```sh
CC=clang tools/test_csharp.sh
```

The script runs the NUnit suite through Bazel with the test-only native
library, checks formatting, and rejects the scoped-span negative fixture.
Shared-memory anchors use the test's `TEST_TMPDIR`.

Direct Bazel command:

```sh
bazel test -c opt //bindings/csharp:Mpmc.Lean.Tests --test_output=errors
```

## Package

```sh
tools/pack_csharp.sh
```

This builds the production shared library with Bazel, places it under
`runtimes/<rid>/native`, and runs `dotnet pack`. `tools/package_smoke.sh`
restores the package in a clean consumer without a native path override.

The package is `Mpmc.Lean` for `net11.0`. Supported RIDs are `linux-x64`,
`linux-arm64`, and `osx-arm64`; a local pack contains the host RID, and CI
builds each on its own runner. Test-only seams are excluded.
