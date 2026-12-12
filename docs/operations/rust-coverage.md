<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Rust branch coverage

This page records the pinned nightly lane that measures Rust line and branch
coverage for `bindings/rust/src`.

## Why a separate lane

Stable `rustc`, including the CI-pinned 1.74.0 and 1.89.0 toolchains, does not
emit `BRDA` branch records. `llvm-cov` therefore reports lines only. Branch
regions need `-Zcoverage-options=branch`, which is nightly-only, so the branch
lane installs an exact nightly instead of changing the line-coverage lane.

The stable line lane in [`coverage.md`](coverage.md) remains the source of the
committed line baseline. This lane adds branch measurement on top of the same
unit and API tests.

## Run the lane

Install the pinned toolchain and measure the crate:

```sh
tools/coverage/rust_branch.sh
```

The first run downloads the pinned components into
`.quality-tools/rust-nightly/<date>/prefix/` and verifies every tarball against
the SHA-256 recorded in `tools/coverage/rust_branch.sh`. Later runs reuse the
install only when `rustc` and `cargo` report the pinned version and commit.

Artifacts are written under `.coverage/rust-branch/`:

| Artifact          | Contents                                       |
| ----------------- | ---------------------------------------------- |
| `summary.txt`     | Per-file lines and branches with the 100% gate |
| `summary.json`    | The same totals in machine-readable form       |
| `lcov/*.info`     | Raw lcov traces, including real `BRDA` records |
| `merged.profdata` | Merged profile from every test executable      |

Set `COVERAGE_OUT` to move the artifact root and `QUALITY_TOOLS_DIR` to reuse a
different tool directory. The lane does not use `rustup`, so it cannot fall back
to an unpinned nightly.

## Pins

The pins live in [`tools/quality/toolchains.env`](../../tools/quality/toolchains.env)
and the lane rejects a version mismatch after installation.

| Item          | Pin                                                   |
| ------------- | ----------------------------------------------------- |
| Dist date     | `2026-12-05`                                          |
| `rustc`       | `1.102.0-nightly (61893d563 2026-12-04)`              |
| `cargo`       | `1.102.0-nightly (39eba940b 2026-11-27)`              |
| `llvm-tools`  | `23.1.7-rust-1.102.0-nightly`                         |
| Branch flag   | `-Zcoverage-options=branch`                           |
| Coverage gate | 100% lines and 100% branches for `bindings/rust/src/` |

The lane supports `aarch64-apple-darwin` locally and
`x86_64-unknown-linux-gnu` in CI. Each download is retried a bounded number of
times, checked against the recorded SHA-256, and installed with
`install.sh --prefix=... --disable-ldconfig`.

| Component    | `aarch64-apple-darwin`                                             | `x86_64-unknown-linux-gnu`                                         |
| ------------ | ------------------------------------------------------------------ | ------------------------------------------------------------------ |
| `rust`       | `cf2b80879f62ba8b09d9ad06d2e7f72e909bd6c31064c0c8d1c0599b3ad8ea41` | `33dcfab5ff7b5512c9910269f1e5e464f78694318321500e391df8732d851009` |
| `cargo`      | `d7d0f52a39ff12f9dc7ef3ffdc23328fed9e5c292307ca412f49ec89f41460db` | `48965b4bfb7739a62d407b77e601351a22d0e6d2513cf9460bf6249ac039463e` |
| `rust-std`   | `2b9a351af0ae02030ced72a3eac5861157181ffa2eda5ecb76425a4f6c7f4bcd` | `c8306158313f4545ed0801afa9dd2375c815747f02c806756f5602a1cae1c0a2` |
| `llvm-tools` | `9e5db6df4e32bc17376b8e39479f60930b49ed3162b84f93054f55371a0d17c7` | `8b3a22e0cf3cd4e310f499ab785bbfb4f663889f1ae4e7c3ad9a66ab270ef3e7` |

These values are the `hash` fields from the signed
`2026-12-05/channel-rust-nightly.toml` manifest. Update the date, version,
commit, and all four checksums in the same change; a partial update fails the
checksum or version check.

## Result and policy

At the pinned nightly the crate reports:

| File                       | Lines               | Branches          |
| -------------------------- | ------------------- | ----------------- |
| `bindings/rust/src/lib.rs` | 100.00% (87/87)     | 100.00% (8/8)     |
| `bindings/rust/src/shm.rs` | 100.00% (1507/1507) | 100.00% (96/96)   |
| Total                      | 100.00% (1594/1594) | 100.00% (104/104) |

There are no Rust suppressions, and the no-suppression policy in
[`coverage.md`](coverage.md) prohibits them. A future unreachable edge means
the code is dead or its shape blocks a test: delete it or refactor for
testability and cover it with a real test. Never lower the 100% gate or
exclude a file to hide a missed branch.

The lane runs the same `cargo test --all-targets --locked -- --skip
cross_process` selection as the unit line measurement. The dedicated
cross-process test remains in the process row in [`coverage.md`](coverage.md);
it is not part of this unit gate. Examples, benchmarks, and comparator crates
remain out of scope.

## CI

The `Rust branch coverage` job in
[`ci.yml`](../../.github/workflows/ci.yml) runs the lane on `ubuntu-24.04` for
every push and pull request. The job downloads the same pinned components and
fails when any file under `bindings/rust/src/` drops below 100% lines or
branches, or when the lcov trace no longer contains `BRDA` records.
