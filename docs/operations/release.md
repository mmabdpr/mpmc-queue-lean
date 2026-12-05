<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Release

Releases are built and published by `.github/workflows/release.yml` from
annotated tags on `main`. Do not create a GitHub release by hand.

## Repository setting

Enable immutable releases once:

```sh
gh api --method PUT repos/mmabdpr/mpmc-queue-lean/immutable-releases
gh api repos/mmabdpr/mpmc-queue-lean/immutable-releases --jq .enabled
```

The release workflow cannot enable this setting.

## Prepare

1. On a `dev/<topic>` branch, update the version in `MODULE.bazel`,
   `lakefile.toml`, `bindings/rust/Cargo.toml`,
   `bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj`,
   `bindings/csharp/BUILD.bazel`, `bindings/c/BUILD.bazel`, and
   `CHANGELOG.md`.
2. Run `cargo check --manifest-path bindings/rust/Cargo.toml --all-targets` to
   refresh `Cargo.lock`, then commit manifests and lockfile together.
3. Push the branch and open a pull request. Wait for the push runs of `CI`,
   `macOS CI`, `Quality`, and `CodeQL` on the exact branch head, and for the
   pull request runs that validate the merge result.
4. Squash-merge into `main` as one commit.
5. Wait for all four push workflows (`CI`, `macOS CI`, `Quality`, and `CodeQL`)
   on that exact `main` commit.
6. Confirm the tree is clean and `main` matches `origin/main`.

If any required push workflow must be rerun, use **Re-run all jobs**, not
**Re-run failed jobs**. The release gate records the run's current attempt and
verifies that exact attempt through the Actions API. A partial rerun leaves the
jobs that already succeeded in the earlier attempt, so the recorded attempt
cannot contain the complete analyze matrix even when the run as a whole is
green.

## Tag and publish

```sh
version=X.Y.Z
git switch main
git pull --ff-only
test "$(git rev-parse HEAD)" = "$(git rev-parse origin/main)"
test -z "$(git status --porcelain)"
git tag -a "v$version" -m "mpmc-lean $version"
git push origin "v$version"
```

The tag starts the release workflow. It checks the tag is annotated and
reachable from `origin/main`, that all version sources agree, and that exactly
one completed successful push run exists for each of `CI`, `macOS CI`,
`Quality`, and `CodeQL` on `main` at the tagged commit. It verifies that
CodeQL run id and attempt through the Actions API and requires one clean
analysis per expected language at the tagged commit and zero open alerts at the
ref, without downloading artifacts. It never selects an older successful run
or an analysis from another commit. It then builds and verifies the archives,
runs the source archive's Bazel suite and install/consumer checks, stages and
tests the Rust crate, creates a draft, verifies the draft bytes, and publishes.

## Runner tool versions

Every runner tool whose version is part of a release or gate claim is asserted
exactly:

- The release job requires the Go runtime to report `go1.27.3`, the installed
  Bazelisk module to be `v1.31.0`, and `git cat-file -t refs/tags/vX.Y.Z` to
  return `tag` for an annotated tag whose peeled commit is the checkout.
- The `CI` compiler lanes source `tools/quality/toolchains.env` and require
  `gcc-13` to report `13.3.0` and `clang-18`/`clang++-18` to report `18.1.3`.
  The `Quality` Linux lane downloads its own pinned LLVM archive and requires
  `clang`/`clang++`/`clang-tidy` `18.1.8`. The .NET jobs require SDK `11.0.100`;
  the Rust lanes require `rustc` and `cargo` to equal the matrix toolchain
  (`1.74.0` or `1.89.0`); the CodeQL workflow requires `CodeQL` `2.27.4`, .NET
  `11.0.100`, and `clang-18` `18.1.3`.

The following are deliberate exceptions, not missing assertions:

- The release job installs Rust `1.74.0` (the crate's MSRV) but only prints
  `rustc --version`. The published artifacts are source archives and the Rust
  crate, so a specific compiler build is not a release claim; MSRV
  compatibility is exercised by the `CI` Rust lane, which does assert both
  `rustc` and `cargo`.
- The release job does not assert a C/C++ compiler version. It builds and
  tests source with the runner compiler and does not publish C/C++ binaries;
  compiler-sensitive verification belongs to the `CI` lanes above.
- The comparative broker smoke installs the runner distribution's
  `redis-server` and prints its version, but makes no claim about a particular
  Redis release. NATS is pinned to `nats-server` `v2.15.3` by the versioned
  download URL plus a SHA-256 check, so an additional version string assertion
  would duplicate the pin.
- Release and `CI` run Redis and NATS as local processes; no broker container
  image is used, so there is no image tag to assert.

## Dependency and licence gates

The `CI` workflow's `C# Linux x64`, `C# Linux arm64 LSE`,
`C# Linux arm64 baseline`, and `C# static checks` jobs, and the `macOS CI`
workflow's `C# macOS arm64` job, run the C# restore and build paths. Every one
of them applies the shared fail-closed NuGet audit from
`bindings/csharp/Directory.Build.props` and the explicit `auditSources` in
`bindings/csharp/NuGet.config`, with `NU1900` and `NU1901`--`NU1905` as errors;
`bench/csharp` and `examples/csharp` import that props file and restore through
the same config explicitly because they sit outside the binding directory. The
`Quality` workflow runs the pinned Rust advisory audit and the REUSE licence
lint. These checks are part of the `CI`, `macOS CI`, and `Quality` results the
release workflow requires, so a release cannot bypass a vulnerability, a
missing SPDX header, or a NuGet advisory. See
[Source quality](quality.md#dependency-and-licence-audits).

## CodeQL gate

The release check first identifies the single completed successful push run of
`codeql.yml` for the tagged commit on `main`, records its run id and attempt,
and verifies that attempt through the Actions API. It then runs
`tools/check_codeql_alerts.py` with
`--release --ref refs/heads/main --sha <tagged commit> --run-id <id>
--run-attempt <attempt>`, the same checker and category list as `codeql.yml`.

The checker requires the run attempt's `head_branch` to be `main`, its
`head_sha` to be the tagged commit, and its event to be `push`, status
`completed`, conclusion `success`, and path `.github/workflows/codeql.yml`. It
also lists every job in that attempt and requires exactly one completed
successful `Analyze <language>` job for each expected language, rejecting any
other `Analyze` job. For each language (`c-cpp`, `csharp`, `python`, and
`actions`) it queries the analyses at the ref, keeps those at the exact tagged
commit created at or after the attempt's `run_started_at`, and requires exactly
one analysis for the independently expected category. A duplicate analysis for
a language fails closed rather than selecting a newest record. The analysis
must carry analysis key `.github/workflows/codeql.yml:analyze` and category
`/language:<language>`, the reviewed CodeQL CLI version, zero results, a
positive rule count, and no error. Missing, stale, duplicate, failed, or unclean
analyses fail. It then fails on every open CodeQL alert at the ref, including
an alert whose most recent instance has moved to a later commit. A missing or
failed run, a failed API call, or unusable JSON also fails, so a zero-alert
result is accepted only after the exact run attempt's evidence exists. CodeQL
analyzes `c-cpp` (manual Bazel build of the bindings, C/C++ examples,
consumers, and bench targets), `csharp` (manual build of the .NET solution
including the packaging project, then a separate build of the negative
fixture's positive-control branch), `python` (no build), and `actions` (no
build).

The `codeql.yml` aggregate job separately downloads the attempt-named
provenance artifacts uploaded by its own analyze jobs, requires one provenance
document per expected language from that run and attempt, and re-queries each
recorded SARIF upload before querying open alerts. Those artifacts are a
same-run handoff and use seven-day retention, which covers delayed diagnosis and
a same-run rerun; the release gate does not read them and instead repeats the
identity checks through the Actions and code-scanning APIs.

### Re-dispatching an older tag

The gate is bound to the tagged commit's exact successful push runs and the
analyses for that commit; it never substitutes a run or an analysis for another
commit. Re-dispatching an older tag after `main` has advanced is therefore not
a snapshot release. The four original push runs must still be available, and
the final open-alert query is against the current `refs/heads/main`. A later
`main` analysis that introduces an open alert, or a missing analysis for the
tagged commit, blocks the older tag even though its own analysis was clean. If
the old tag cannot pass, tag a new patch release from current `main`; never move
or reuse the tag.

## Assets

- `mpmc-lean-X.Y.Z.tar.gz`: complete tagged source tree.
- `mpmc-lean-X.Y.Z-headers.tar.gz`: merged C/C++ include tree, docs, and
  licenses.
- `SHA256SUMS`: checksums for both archives.

## Rust crate

Publish only after the GitHub release for the same tagged commit is green.
Never publish from a development branch.

```sh
git fetch --force --tags origin main
git checkout "v$version"
python3 tools/release.py publish-check "v$version"
MPMC_RUST_KEEP_STAGE=1 MPMC_RUST_STAGE=/tmp/mpmc-rust-package \
  tools/package_rust.sh
cargo publish --manifest-path /tmp/mpmc-rust-package/crate/Cargo.toml --locked
```

Do not publish a crate version that differs from the tagged C/Lean version.

## Recovery

If verification fails before publication, check for a draft or published
release. A draft may be replaced by re-running the workflow with the same tag.
If a required push run must be repeated, use **Re-run all jobs** so every
analyze job records evidence for a single complete attempt. If the source needs
a change, update `main`, wait for `CI`, `macOS CI`, `Quality`, and `CodeQL`,
confirm each workflow has one completed successful push run for the exact
`main` commit and that the CodeQL run attempt has one successful analyze job and
one clean analysis per language, then delete and recreate the unpublished tag.

A failed `publish` job does not prove the release is unpublished; check
`gh release view` first. Once published, do not move or reuse the tag; publish a
new patch version.

## See also

- [Build](build.md)
- [Tests](test.md)
- [Verification](verify.md)
