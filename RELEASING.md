<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Releasing

Releases are built and published by `.github/workflows/release.yml` from
annotated tags on `main`; do not create a GitHub release by hand.

The full checklist, version sources, archive checks, Rust staging, and recovery
steps are in [`docs/operations/release.md`](docs/operations/release.md).

## Rules

| Rule             | Requirement                                                                                                                                      |
| ---------------- | ------------------------------------------------------------------------------------------------------------------------------------------------ |
| Version sources  | Update `MODULE.bazel`, `lakefile.toml`, `bindings/rust/Cargo.toml`, `bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj`, and `CHANGELOG.md` together.   |
| Integration      | Integrate through a reviewed `dev/<topic>` branch and a green CI run on the exact `main` commit; never tag a development branch.                 |
| Published tags   | Do not move, delete, or reuse a published release tag. Publish a new patch version instead.                                                      |
| Workflow success | The release workflow must pass before publishing. A failed publish job does not prove the release is unpublished; check `gh release view` first. |

## Full checklist

Follow [`docs/operations/release.md`](docs/operations/release.md) for the
complete sequence and recovery steps.
