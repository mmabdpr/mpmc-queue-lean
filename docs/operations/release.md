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

### Rerun policy

If any required push workflow must be rerun, use **Re-run all jobs**, not
**Re-run failed jobs**.

- The release gate records the run's current attempt, verifies that exact
  attempt through the Actions API, and downloads the attempt-named SARIF
  provenance artifacts uploaded by its analyze jobs.
- A partial rerun leaves the jobs that already succeeded in the earlier
  attempt, so the recorded attempt cannot contain the complete analyze matrix
  or the complete provenance set even when the run as a whole is green.

The automatic `Runner acquisition retry` workflow follows the same rule for
push runs: it only acts when a check run carries the exact hosted-runner
acquisition annotation, and it reruns every job of that push run so the release
gate still sees a complete attempt. See
[Source quality](quality.md#hosted-macos-runner-acquisition).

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
`Quality`, and `CodeQL` on `main` at the tagged commit. It then builds and
verifies the archives, runs the source archive's Bazel suite and
install/consumer checks, stages and tests the Rust crate, creates a draft,
verifies the draft bytes, and publishes.

### CodeQL provenance during publishing

The workflow verifies the CodeQL run id and attempt through the Actions API,
downloads the provenance artifacts named
`codeql-provenance-<attempt>-<language>` for that exact run and attempt, and
passes them to the checker.

- The checker requires one provenance record per expected language naming the
  selected run id and attempt, the exact `refs/heads/main` ref at the tagged
  commit, the expected language, category, analysis key, tool, CLI version, and
  a non-empty SARIF upload id.
- It re-queries each recorded SARIF upload and requires exactly one clean
  analysis at the tagged commit and zero open alerts at the ref.
- It never selects an older successful run, an analysis from another commit, or
  an analysis whose SARIF id the selected attempt did not record, even when
  that analysis shares the ref, commit, category, and attempt completion
  window.
- A missing, expired, duplicated, or unreadable provenance artifact fails
  closed; there is no API-only attribution fallback.

## Runner tool versions

Every runner tool whose version is part of a release or gate claim is asserted
exactly:

- The release job requires the Go runtime to report `go1.27.3`, the installed
  Bazelisk module to be `v1.31.0`, and `git cat-file -t refs/tags/vX.Y.Z` to
  return `tag` for an annotated tag whose peeled commit is the checkout.
- The `CI` compiler lanes source `tools/quality/toolchains.env` and require
  `gcc-13` to report `13.3.0` and `clang-18`/`clang++-18` to report `18.1.3`.
- The `Quality` Linux lane downloads its own pinned LLVM archive and requires
  `clang`/`clang++`/`clang-tidy` `18.1.8`.
- The .NET jobs require SDK `11.0.100`.
- The Rust lanes require `rustc` and `cargo` to equal the matrix toolchain
  (`1.74.0` or `1.89.0`).
- The CodeQL workflow requires `CodeQL` `2.27.6`, .NET `11.0.100`, and
  `clang-18` `18.1.3`.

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
workflow's `C# macOS arm64` job, run the C# restore and build paths.

- Every one of them applies the shared fail-closed NuGet audit from
  `bindings/csharp/Directory.Build.props` and the explicit `auditSources` in
  `bindings/csharp/NuGet.config`, with `NU1900` and `NU1901`--`NU1905` as
  errors.
- `bench/csharp` and `examples/csharp` import that props file and restore
  through the same config explicitly because they sit outside the binding
  directory.
- The `Quality` workflow runs the pinned Rust advisory audit and the REUSE
  licence lint.

These checks are part of the `CI`, `macOS CI`, and `Quality` results the
release workflow requires, so a release cannot bypass a vulnerability, a
missing SPDX header, or a NuGet advisory. See
[Source quality](quality.md#dependency-and-licence-audits).

## CodeQL gate

The release check first identifies the single completed successful push run of
`codeql.yml` for the tagged commit on `main`, records its run id and attempt,
verifies that attempt through the Actions API, and downloads that attempt's
SARIF provenance artifacts.

The Actions artifact API lists artifacts per workflow run and has no
attempt-scoped listing endpoint, so the attempt suffix in each artifact name is
what binds a download to the selected attempt: the workflow requires exactly
one unexpired artifact named `codeql-provenance-<attempt>-<language>` for each
expected language and rejects a missing, duplicate, expired, or unexpected
name. Artifacts from another attempt are never used as a fallback.

It then runs `tools/check_codeql_alerts.py` with
`--release --provenance-dir <downloaded artifacts> --repo <owner/repo>
--ref refs/heads/main --sha <tagged commit> --run-id <id>
--run-attempt <attempt>`, the same checker and category list as `codeql.yml`.
The verified ref is the `refs/heads/main` branch ref at the tagged commit, not
the tag ref (`refs/tags/<tag>`); the release workflow passes `--ref
refs/heads/main` explicitly. Each downloaded provenance document must also sit
in its own `codeql-provenance-<attempt>-<language>` artifact directory, and the
document's `language` must match that directory, so a c-cpp and csharp payload
cannot be swapped.

### Run and job checks

The checker requires the run attempt's `head_branch` to be `main`, its
`head_sha` to be the tagged commit, and its event to be `push`, status
`completed`, conclusion `success`, and path `.github/workflows/codeql.yml`.

- It lists every job in that attempt and requires exactly one completed
  successful `Analyze <language>` job for each expected language, rejecting any
  other `Analyze` job.
- It requires exactly one provenance document per expected language (`c-cpp`,
  `csharp`, `python`, and `actions`) and rejects missing, duplicate, or extra
  documents.

### Provenance and SARIF checks

Every document must carry:

- the selected run id and attempt;
- the exact `refs/heads/main` ref at the tagged commit;
- workflow `codeql.yml`, analysis key `.github/workflows/codeql.yml:analyze`,
  category `/language:<language>`, tool `CodeQL`, CLI `2.27.6`;
- a non-empty SARIF upload id.

For each language the checker re-queries that exact SARIF upload:

- processing must be `complete` with no errors;
- exactly one analysis must reference the recorded SARIF id;
- that analysis must carry the expected category, key, ref, commit, tool, CLI
  version, zero results, a positive rule count, no error, and a creation time
  inside the attempt's `run_started_at`..`updated_at` window.

The checker also examines the ref's analyses inside the same window and rejects
a same-category analysis whose SARIF id is missing or differs from the recorded
upload, so a lookalike analysis at the same ref, commit, category, and time
cannot substitute for the attempt's upload. A duplicate analysis for the
recorded upload fails closed rather than selecting one record. Finally it fails
on every open CodeQL alert at the ref, including an alert whose most recent
instance has moved to a later commit. A missing or failed run, a failed API
call, unusable JSON, a missing provenance document, or a substitute SARIF id
also fails, so a zero-alert result is accepted only after the selected
attempt's recorded SARIF evidence exists.

CodeQL analyzes `c-cpp` (manual Bazel build of the bindings, C/C++ examples,
consumers, and bench targets), `csharp` (manual build of the .NET solution
including the packaging project, then a separate build of the negative
fixture's positive-control branch), `python` (no build), and `actions` (no
build).

### Aggregate job and retention

The `codeql.yml` aggregate job separately downloads the attempt-named
provenance artifacts uploaded by its own analyze jobs, requires one provenance
document per expected language from that run and attempt, and re-queries each
recorded SARIF upload before querying open alerts. Those artifacts are also the
release evidence for the selected attempt.

They use 30-day retention: a release must run within that window, or all jobs
of the CodeQL push run must be rerun to produce a new complete attempt before
the release workflow is retried.

### Re-dispatching an older tag

The gate is bound to the tagged commit's exact successful push runs, the
selected CodeQL attempt, and its recorded SARIF uploads; it never substitutes a
run, an attempt, or an analysis for another commit.

- Re-dispatching an older tag after `main` has advanced is therefore not a
  snapshot release.
- The four original push runs and the selected attempt's provenance artifacts
  must still be retained, and the final open-alert query is against the current
  `refs/heads/main`.
- A later `main` analysis that introduces an open alert, a missing analysis for
  the tagged commit, or an expired provenance artifact blocks the older tag
  even though its own analysis was clean.
- If the old tag cannot pass, tag a new patch release from current `main`;
  never move or reuse the tag.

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
analyze job records provenance for a single complete attempt. If the source
needs a change:

1. Update `main`.
2. Wait for `CI`, `macOS CI`, `Quality`, and `CodeQL`.
3. Confirm each workflow has one completed successful push run for the exact
   `main` commit and that the CodeQL run attempt has one successful analyze
   job, one recorded SARIF upload, and one clean analysis per language.
4. Delete and recreate the unpublished tag.

A release must start within the provenance artifacts' 30-day retention; after
it expires, rerun all jobs of the CodeQL push run for the same commit to create
a new complete attempt before retrying.

A failed `publish` job does not prove the release is unpublished; check
`gh release view` first. Once published, do not move or reuse the tag; publish a
new patch version.

## See also

- [Build](build.md)
- [Tests](test.md)
- [Verification](verify.md)
