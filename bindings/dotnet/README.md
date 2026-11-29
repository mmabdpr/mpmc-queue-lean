# Mpmc.Lean .NET binding

Source and tests for the safe C# 15 / .NET 11 binding. User documentation is
[`docs/csharp.md`](../../docs/csharp.md); the design is
[`docs/csharp-design.md`](../../docs/csharp-design.md).

## Build and test

Requirements: .NET SDK 11.0.100, CMake, Clang, and the repository's C sources.

```sh
CC=clang tools/test_csharp.sh
```

The script builds `build-csharp/native/libmpmc_testing` with the test-only
native hooks, builds `Mpmc.Lean.slnx` with warnings as errors, and runs the
xUnit suite. Managed test anchors and sidecars are kept under the ignored
`.csharp-anchor/` directory. POSIX shared-memory objects still use OS backing;
the tests remove their channel names.

Direct commands after the native test library exists:

```sh
export MPMC_LIBRARY_PATH="$PWD/build-csharp/native/libmpmc_testing.dylib"
export MPMC_SHM_TEST_ANCHOR_DIR="$PWD/.csharp-anchor"
dotnet test bindings/dotnet/Mpmc.Lean.Tests/Mpmc.Lean.Tests.csproj -c Release
```

## Package

A local package uses an explicit native root:

```sh
mkdir -p .bench/csharp-pack/runtimes/osx-arm64/native
cp -L build-csharp/native/libmpmc.dylib \
  .bench/csharp-pack/runtimes/osx-arm64/native/libmpmc.dylib
dotnet pack bindings/dotnet/Mpmc.Lean/Mpmc.Lean.csproj -c Release \
  -p:MpmcNativeRoot="$PWD/.bench/csharp-pack" \
  -o .bench/csharp-pack/out
```

Release aggregation of the three supported RID assets is manual today: build
`tools/pack_csharp.sh` on each target host, merge the
`runtimes/<rid>/native` directories under one `MpmcNativeRoot`, then pack the
managed project. The release workflow does not yet automate that aggregation.
The packaged Linux arm64 asset is the LSE build; a baseline source build is not
packaged.

A source-tree native smoke can run in its own process because the resolver
never unloads a library:

```sh
MPMC_LIBRARY_PATH=/abs/path/to/production/libmpmc.dylib \
  dotnet run --project bindings/dotnet/Mpmc.Lean.PackageConsumer \
  -c Release
```

The packed-package smoke is `tools/package_smoke.sh`; it packs the host RID,
restores the `.nupkg` into a clean consumer with an isolated NuGet cache, and
runs without `MPMC_LIBRARY_PATH`.

## Layout

```text
Mpmc.Lean/                  public safe API and interop
Mpmc.Lean.Tests/            xUnit tests and process harness driver
Mpmc.Lean.ProcessHarness/   child-process producer/consumer
Mpmc.Lean.PackageConsumer/  source-tree native-asset smoke
```

No source file copies the C kernel; CMake remains the native build.
