# Release

Releases are built and published by `.github/workflows/release.yml` from
annotated tags on `main`. Do not create a GitHub release by hand.

## Repository settings

Enable immutable releases before the first release. This is a one-time
repository setting:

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
   refresh `bindings/rust/Cargo.lock`, then commit the manifests and lockfile
   together.
3. Push the development branch, address review findings, and wait for the
   complete `CI` matrix to pass on its head.
4. Squash-merge the reviewed branch into `main` as one commit, as required by
   `AGENTS.md`.
5. Wait for `CI` to pass on that exact `main` commit.
6. Confirm the working tree is clean and `main` matches `origin/main`.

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

The tag starts the release workflow. It checks that:

- the tag is annotated and its commit is reachable from `origin/main`;
- the module, Lake, crate, C# package, and changelog versions agree;
- `CI` passed for the tagged commit.

It then builds the source and headers archives, runs the source archive's Bazel
suite and install/consumer checks, stages and tests the Rust crate, verifies
both archives and checksums, creates a draft release, downloads the draft
assets to verify their bytes, and publishes the release.

## Assets

- `mpmc-lean-X.Y.Z.tar.gz`: complete tagged source tree.
- `mpmc-lean-X.Y.Z-headers.tar.gz`: merged C/C++ `include/` tree, docs, and
  licenses.
- `SHA256SUMS`: checksums for both archives.

## Rust crate

Publish the crate only after the GitHub release for the same tagged commit is
green. Do not publish to crates.io from a development branch or before the
release workflow has verified the tag.

The source archive contains the crate under `bindings/rust/`, plus the shared C
sources under `bindings/c/`. Use the staging script; plain `cargo package` in
the checkout would omit the shared C inputs:

```sh
git fetch --force --tags origin main
git checkout "v$version"
python3 tools/release.py publish-check "v$version"
MPMC_RUST_KEEP_STAGE=1 MPMC_RUST_STAGE=/tmp/mpmc-rust-package \
  tools/package_rust.sh
cargo publish --manifest-path /tmp/mpmc-rust-package/crate/Cargo.toml --locked
```

Do not publish a crate version that differs from the tagged C/Lean version.
`tools/release.py` validates the module, Lake, crate, and changelog versions.

## Recovery

If verification fails before publication, check whether a draft or published
release exists. If only a draft exists, fix a transient problem and re-run the
workflow with the same tag; the workflow replaces the draft. If the source
needs a change, update `main`, wait for the new `CI` run, then delete and
recreate the unpublished tag.

A failed `publish` job does not prove the release is unpublished; check
`gh release view` first. Once a release is published, do not move or reuse its
tag; publish a new patch version instead.

## Related

- [Build](build.md)
- [Tests](test.md)
- [Verification](verify.md)
