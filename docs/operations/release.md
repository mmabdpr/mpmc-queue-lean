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
reachable from `origin/main`, that all version sources agree, that `CI`,
`macOS CI`, `Quality`, and `CodeQL` passed for the tagged commit, that the exact
commit has one successful analysis per CodeQL category, and that no open
code-scanning alert's most recent instance is that exact commit at
`refs/heads/main`. It then builds and verifies
the archives, runs the source archive's Bazel suite and install/consumer checks,
stages and tests the Rust crate, creates a draft, verifies the draft bytes, and
publishes.

## Dependency and licence gates

The `Quality` workflow runs the pinned Rust advisory audit and the REUSE licence
lint, and every C# restore path applies the NuGet audit settings with
`NU1901`--`NU1904` as errors. These checks are part of the `Quality` result the
release workflow requires, so a release cannot bypass a vulnerability, a
missing SPDX header, or a NuGet advisory. See
[Source quality](quality.md#dependency-and-licence-audits).

## CodeQL gate

The release check runs `tools/check_codeql_alerts.py` with
`--ref refs/heads/main --sha <tagged commit>`, the same checker and category
list as `codeql.yml`. It first requires one successful code-scanning analysis
for each category (`c-cpp`, `csharp`, `python`, `actions`, and `rust`) at that
ref and commit, then fails on every open CodeQL alert whose most recent
instance is the tagged commit. A missing or failed analysis, a failed API call,
or unusable JSON also fails, so a zero-alert result is accepted only after the
exact run's evidence exists. An alert left open by an older commit does not
fail the release, while an alert introduced by the release commit does. CodeQL
analyzes `c-cpp` (manual Bazel build of the bindings, C/C++ examples,
consumers, and bench targets), `csharp` (manual build of the .NET solution),
`python` (no build), `actions` (no build), and `rust` (no build).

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
`Quality`, and `CodeQL`, confirm the exact `main` commit has one successful
analysis per category and no open code-scanning alert's most recent instance,
then delete and recreate the unpublished tag.

A failed `publish` job does not prove the release is unpublished; check
`gh release view` first. Once published, do not move or reuse the tag; publish a
new patch version.

## See also

- [Build](build.md)
- [Tests](test.md)
- [Verification](verify.md)
