# Source quality

One source/config job and two C/C++ static-analysis lanes (Linux x86_64 and
native Linux arm64) cover the non-build checks. Build, sanitizer, CBMC, Lean,
Rust, and .NET checks remain in their existing language jobs.

## Run locally

```sh
tools/quality/install_tools.sh
tools/quality.sh
tools/clang_format.sh
python3 tools/clang_tidy.py
```

`install_tools.sh` installs the pinned tools into `.quality-tools/` and verifies
each release download against its SHA-256. It requires Node 22 or newer for the
Markdown toolchain. `quality.sh` checks shell, Actions, YAML, Starlark,
Markdown, text, Python, TOML, CMake, JSON, and MSBuild XML.

## Prerequisites

| Check | Requirement |
|---|---|
| Source/config | Node 22 or newer (CI tracks the Node 24 major); Python 3 with `venv` |
| C/C++ format | `clang-format` 18.1.8 |
| C/C++ analysis | `clang-tidy` 18 and `clang-18`/`clang++-18`; Bazelisk 1.31.0 with Bazel 9.3.3 |
| C/C++ host toolchain | `gcc` and `g++` remain installed for Bazel host tools; Clang is the selected compiler |
| arm64 lane | GitHub-hosted `ubuntu-24.04-arm`; the apt `clang-18`, `clang-tidy-18`, `gcc`, `g++`, and `python3-venv` packages provide the native toolchain |

The C/C++ scripts use the installed binaries. Set `CC`, `CXX`, `CLANG_TIDY`,
or `CLANG_FORMAT` to select a different toolchain. A local run analyzes the
host architecture; the native Linux arm64 lane exists only in CI, so exercise
architecture-specific changes through that lane or a matching host.

## Profiles

| Scope | Tool | Profile |
|---|---|---|
| Shell | ShellCheck, shfmt | Tracked shell entry points; 2-space, case-indented |
| Actions | actionlint, zizmor | Workflows and composite actions; offline |
| YAML | yamllint | Syntax, duplicate keys, indentation, whitespace |
| Starlark | buildifier | Formatting and lint warnings |
| Markdown | markdownlint-cli2 | Default rules with four style exclusions |
| Links | Lychee | Offline, tracked Markdown |
| Text | typos | Repository dictionary with documented exceptions |
| Hygiene | editorconfig-checker | Charset, EOL, final newline, trailing whitespace |
| Python | Ruff, mypy | Stable Ruff rules; typed JSON/CLI boundaries |
| TOML | Taplo | Format and schema-free lint |
| CMake | gersemi | Safe formatting check |
| JSON/XML | `tools/check_config.py` | Strict JSON, TOML, and MSBuild XML parsing |
| C/C++ format | clang-format | LLVM base, 2-space, 80 columns |
| C/C++ analysis | clang-tidy | Full analyzer/bugprone/cert/concurrency/misc/performance/portability families with named exclusions |
| C# | .NET analyzers | `11.0-recommended`, IDE0005, code style in build |
| Lean | Lake | Warnings as errors, built-in linters, no file-wide linter disables |
| Rust | rustfmt, Clippy | All targets, warnings as errors, unsafe docs |

The clang-tidy profile enables `clang-diagnostic` and every check in the
`clang-analyzer`, `bugprone`, `cert`, `concurrency`, `misc`, `performance`, and
`portability` families. `readability-*` is not enabled: a broad trial was not
clean enough to adopt. `WarningsAsErrors` is `*`, and the header filter covers
first-party headers.

The profile's named exclusions are:

- `clang-analyzer`
  - `clang-analyzer-deadcode.DeadStores`: generated kernel IR keeps final
    fixed-register stores for trace symmetry.
  - `clang-analyzer-optin.performance.Padding`: shared-memory and JSON layout
    follow ABI/wire stability, not density.
  - `clang-analyzer-optin.taint.TaintedAlloc` and
    `clang-analyzer-optin.taint.TaintedDiv`: argv-driven test and benchmark
    inputs are range-checked; the taint model misses the guards.
  - `clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling`:
    C11 Annex-K `_s` variants do not exist on Linux or macOS.
- `bugprone`
  - `bugprone-easily-swappable-parameters`: adjacent same-typed parameters are
    the C ABI's shape.
  - `bugprone-exception-escape`: CLI and benchmark entry points intentionally
    let allocation failure terminate.
  - `bugprone-multi-level-implicit-pointer-conversion`: C fixtures pass
    `pthread_t` and typed pointers to `free()`; C defines the conversion.
  - `bugprone-reserved-identifier`: POSIX and Darwin feature-test macros must
    be defined before libc headers.
  - `bugprone-signed-bitwise`: deliberate two's-complement mask and shift
    style on bounded kernel values.
  - `bugprone-unchecked-optional-access`: fixture `CHECK` records failure
    without aborting before optional access.
  - `bugprone-unchecked-string-to-number-conversion`: checked `sscanf` on
    fixed benchmark and trace grammars.
- `cert`
  - `cert-dcl37-c` and `cert-dcl51-cpp`: POSIX and Darwin feature-test macros
    must be defined before libc headers.
  - `cert-dcl50-cpp`: benchmark diagnostics use a printf-style variadic
    helper.
  - `cert-err33-c`: harnesses intentionally ignore `snprintf` and diagnostic
    I/O returns.
  - `cert-err34-c`: the same checked `sscanf` grammars as
    `bugprone-unchecked-string-to-number-conversion`.
- `concurrency`
  - `concurrency-mt-unsafe`: `getenv` runs once in single-threaded test setup
    before any worker exists.
- `misc`
  - `misc-const-correctness`: mechanical `const` insertion would churn hundreds
    of C fixtures.
  - `misc-include-cleaner`: include policy is tracked by the Bazel graph, not
    this profile.
  - `misc-non-private-member-variables-in-classes`: diagnostic, options, and
    plan structs are intentionally public aggregates.
  - `misc-unused-parameters`: callbacks and test seams must keep their fixed
    signatures.
  - `misc-use-anonymous-namespace` and `misc-use-internal-linkage`: test and
    ABI helpers keep external linkage where a caller needs them.
- `performance`
  - `performance-enum-size`: public enum widths are part of the compiled C++
    ABI.
- `portability`
  - `portability-no-assembler`: inline asm implements the atomic backends and
    spin loops.

The Lean gate runs `lake --wfail build`, `lake --wfail lint --builtin-lint`,
and `lean -DwarningAsError=true`. File-wide `set_option linter.* false`
disables were removed; remaining suppressions must be local and justified.

The Rust job runs `cargo fmt` and Clippy for `bindings/rust`, the
`examples/rust` manifest, and both comparator crates:
`bench/comparators/iceoryx2` (standalone comparator) and
`bench/large_compare/iceoryx2` (large-object comparator adapter). The binding
crate and the comparator crates also run Cargo tests; the examples run as
Bazel tests. The comparator crates pin `iceoryx2` 0.10.1, which requires Rust
1.89, so their commands run on the stable lane only. The examples manifest
declares 1.74 and Bazel builds it with the pinned 1.74 toolchain.

```sh
cargo fmt --manifest-path examples/rust/Cargo.toml -- --check
cargo clippy --manifest-path examples/rust/Cargo.toml --all-targets --locked \
  -- -D warnings
cargo fmt --manifest-path bench/comparators/iceoryx2/Cargo.toml -- --check
cargo clippy --manifest-path bench/comparators/iceoryx2/Cargo.toml \
  --all-targets --locked -- -D warnings
cargo test --manifest-path bench/comparators/iceoryx2/Cargo.toml \
  --all-targets --locked
```

The C# solution `bindings/csharp/Mpmc.Lean.slnx` includes
`bench/csharp/Mpmc.Lean.Benchmarks.csproj`, so the existing C# build and
`dotnet format` commands cover the benchmark project.

## Coverage

The C/C++ static-analysis matrix runs on hosted Linux x86_64 and native Linux
arm64 runners. Both lanes select Clang with
`CC=clang-18 CXX=clang++-18 CLANG_TIDY=clang-tidy-18`, so Bazel's compile
actions never emit GCC-only flags such as `-fno-canonical-system-headers` that
clang-tidy rejects. The arm64 lane analyzes arm64-only translation units with
their native Bazel actions. The x86_64 lane still parses the arm64-only
`bindings/c/tests/test_lse_gate.c` through the explicit
`MPMC_TEST_LSE_UNAVAILABLE` profile.

Compiler and architecture branches remain covered by the existing C/C++
matrix; clang-tidy does not prove concurrency or memory-ordering properties.
clang-tidy analyzes only the default Bazel configuration: it does not build
`-c opt`/`NDEBUG`, the strict-warning define, or sanitizer configurations, so
those preprocessor paths are not checked. It also does not analyze
`__APPLE__`-only branches; the macOS CI lane compiles and tests them. The
profile is validated against LLVM/clang-tidy 18 in CI; a pin bump may introduce
new checks that need review.
`tools/clang_tidy.py` covers Bazel compile actions plus explicit
profiles for the installed consumers and comparison benchmarks. CBMC harnesses
are checked by `tools/verify_cbmc.sh`, not clang-tidy, because they use CBMC's
nondeterministic input model. The historical `bench/compare.cpp` requires an
external reference checkout and is explicitly excluded. The C/C++ build matrix
in `ci.yml` passes `--define=mpmc_strict_warnings=1`, so repository builds
treat the selected warnings as errors without exporting `-Werror` to downstream
Bazel consumers.

## Pinning and compatibility lanes

Release tools are pinned to an exact version and verified against a SHA-256:
ShellCheck, shfmt, actionlint, zizmor, buildifier, Lychee, typos, Taplo, and
editorconfig-checker. Python tools (gersemi, mypy, Ruff, yamllint) and
`clang-format` are pinned to exact versions, but pip's transitive dependencies
are resolved at install time and are not hashed. Markdown tooling uses a
committed `package-lock.json` and `npm ci`. Bazelisk 1.31.0 and Bazel 9.3.3 are
pinned exactly.

Compatibility lanes intentionally follow a moving major or feature band: Node
24 in Actions, the Ubuntu 24.04 apt patch revisions of `clang-18`,
`clang-tidy-18`, GCC, and `python3-venv`, the Rust `stable` matrix lane (the
comparator crates need it because `iceoryx2` 0.10.1 requires Rust 1.89), and
the .NET `11.0.x` feature band. They detect regressions against current
upstream releases and are not reproducible tool hashes.

## Deferred checks

These checks are deliberately not quality gates:

- Dependency advisories: `cargo audit`/`cargo deny` and NuGet audit.
- REUSE or per-file licence-header linting.
- Commit-message linting.
- Online external-link checking; Lychee runs offline against tracked Markdown.
- clang-tidy over non-default Bazel configurations (`-c opt`/`NDEBUG`,
  strict-warning, and sanitizer builds) and `__APPLE__`-only branches; the
  macOS CI lane compiles and tests those branches.
- Lean formatting and Markdown formatting; Markdown linting checks structure
  and does not reformat prose.

## Documented exceptions

Suppressions are narrow and carry a reason. They cover lexical false
positives, GitHub Actions syntax that actionlint cannot yet parse, and
intentional interop/API choices. They do not cover a real finding in the queue,
channel, ABI, or proof.

- `_typos.toml` accepts Lean hypothesis names, benchmark labels, test vectors,
  and the verbatim `declatory` spelling in CPAL-1.0.
- `.yamllint` disables document-start and line-length policy, and checks
  `truthy` keys as strings because GitHub's `on:` is a trigger, not a boolean.
- zizmor's `self-repository` inline ignores remain until actionlint supports
  GitHub's `$/...` syntax; `github-env` in the Bazelisk action uses only
  `RUNNER_TEMP`.
- `editorconfig-checker` disables its indentation-size rule; the language
  formatters own indentation.
- Markdown linting enables all rules except line length, inline HTML,
  first-line heading, and table column style.
- C# keeps only the `NoWarn` entries that the recommended SDK profile cannot
  satisfy without changing the public API or a test fixture.

## CI gates

The source/config job is `Quality (source and config)`. The C/C++ analysis
lanes are `C/C++ static analysis (x86_64)` and `C/C++ static analysis (arm64)`.
Existing `Lean proofs and generated files`, `Rust ...`, and `C# static checks`
jobs run the language-specific additions. Add the three quality names above to
the branch ruleset's required checks after the first PR run creates those
contexts and before that PR is merged.
