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
`Quality`, and `CodeQL` on `main` at the tagged commit. It records that CodeQL
run id and attempt, downloads only the `codeql-provenance-<attempt>-<language>`
artifacts from it, and requires the same exact SARIF provenance and zero open
alerts as the CodeQL workflow. It never selects an older successful run or a
newer same-commit upload. It then builds and verifies the archives, runs the
source archive's Bazel suite and install/consumer checks, stages and tests the
Rust crate, creates a draft, verifies the draft bytes, and publishes.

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
and downloads the five provenance artifacts whose names carry that attempt. It
then runs `tools/check_codeql_alerts.py` with
`--ref refs/heads/main --sha <tagged commit> --provenance-dir <artifacts>
--run-id <id> --run-attempt <attempt>`, the same checker and category list as
`codeql.yml`.

For each expected language (`c-cpp`, `csharp`, `python`, `actions`, and `rust`)
the checker requires exactly one provenance record from that run and attempt,
with the independently expected analysis key `.github/workflows/codeql.yml:analyze`
and category `<key>/language:<language>`. It re-queries the recorded SARIF
upload, requires `processing_status: complete` with no errors, and requires
exactly one filtered analysis for the tagged commit with the reviewed CodeQL
CLI version, zero results, a positive rule count, and no error. Missing,
duplicate, extra, stale, failed, or unprepared records fail. It then fails on
every open CodeQL alert at the ref, including an alert whose most recent
instance has moved to a later commit. A missing or failed run, a failed API
call, or unusable JSON also fails, so a zero-alert result is accepted only after
the exact run and attempt's evidence exists. CodeQL analyzes `c-cpp` (manual
Bazel build of the bindings, C/C++ examples, consumers, and bench targets),
`csharp` (manual build of the .NET solution including the packaging project,
then a separate build of the negative fixture's positive-control branch),
`python` (no build), `actions` (no build), and `rust` (no build).

### Re-dispatching an older tag

The gate is bound to the tagged commit's exact successful push runs and their
provenance artifacts; it never substitutes the newest analysis for another
commit. Re-dispatching an older tag after `main` has advanced is therefore not
a snapshot release. The four original push runs and the CodeQL provenance
artifacts must still be retained, and the final open-alert query is against the
current `refs/heads/main`. A later `main` analysis that introduces an open
alert, or artifact expiry, blocks the older tag even though its own analysis
was clean. If the old tag cannot pass, tag a new patch release from current
`main`; never move or reuse the tag.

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
If the source needs a change, update `main`, wait for `CI`, `macOS CI`,
`Quality`, and `CodeQL`, confirm each workflow has one completed successful push
run for the exact `main` commit and that the CodeQL provenance artifacts for
that run and attempt are clean, then delete and recreate the unpublished tag.

A failed `publish` job does not prove the release is unpublished; check
`gh release view` first. Once published, do not move or reuse the tag; publish a
new patch version.

## See also

- [Build](build.md)
- [Tests](test.md)
- [Verification](verify.md)
