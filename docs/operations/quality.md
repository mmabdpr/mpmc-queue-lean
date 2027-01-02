<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Source quality

The source/config gate runs on Linux x86_64, native Linux arm64, and macOS 15.
Two Linux C/C++ static-analysis lanes (x86_64 and arm64) and a native macOS lane
cover clang-tidy in CI. A local lane reproduces the Linux header model in a
pinned container so a Darwin-only run cannot hide platform-specific findings.
A second pinned lane executes the C and C++ test binaries on linux/amd64, so
behavior, not only compilation, is checked locally. Build, sanitizer, CBMC,
Lean, Rust, and .NET checks remain in their existing language jobs.

## Run locally

Run the gate and its self-tests:

```sh
tools/quality/install_tools.sh
tools/quality.sh
python3 tools/check_analyzer_set.py --selftest
python3 tools/check_embedded_python.py --selftest
python3 tools/check_yaml_shell.py --selftest
python3 tools/check_config.py --selftest
python3 tools/check_codeql_alerts.py --selftest
python3 tools/check_ci_guards.py --selftest
python3 tools/check_docs.py --selftest
tools/clang_format.sh
python3 tools/clang_tidy.py
lake exe lean-fmt format --check
git ls-files -z '*.md' | xargs -0 prettier --check
```

To write formatter changes locally, run `lake exe lean-fmt format` and
`git ls-files -z '*.md' | xargs -0 prettier --write`.

## What quality.sh covers

- `install_tools.sh` installs the pinned tools into `.quality-tools/` and
  verifies each release download against its SHA-256.
- It requires Node 22 or newer for the Markdown toolchain and supports Linux
  x86_64, Linux arm64, and macOS arm64; on other hosts, provide the same pinned
  tools yourself.
- Python tool versions and their transitive dependencies are hash-locked in
  `tools/quality/requirements.txt` and installed with `--require-hashes`.
- `quality.sh` enumerates every tracked path once and fails if `git ls-files`
  fails or returns nothing; the Python checks run over exactly the tracked
  `*.py` paths from that inventory, and the closed analyzer manifest is
  validated against the same inventory before any language-specific gate.
- `tools/clang_format.sh` uses the same fail-closed pattern: it writes the
  tracked C/C++ and `.inc` inventory to a temporary file, fails on a Git error,
  rejects an empty inventory, and only then invokes clang-format.
- The inventory includes the generated
  `bindings/c/include/mpmc/detail/kernel.inc`; the generator emits the
  canonical 80-column layout itself, so the file has no formatter exception.
- The three container-backed lanes (`gcc_compile.sh`, `linux_clang_tidy.sh`,
  and `linux_run.sh`) share one podman/docker machine per host. They all exec
  `tools/quality/lane_lock.sh`, which takes an exclusive `flock` on one
  host-wide lockfile before the lane touches the runtime, so parallel
  worktrees queue instead of killing each other with daemon-level errors.
- The lockfile is `$MPMC_LANE_LOCK_FILE`, else `$QUALITY_TOOLS_DIR`, else
  `$XDG_RUNTIME_DIR`, else `$HOME/.cache/mpmc-quality`; it is never inside the
  worktree, so every worktree of the repository on this host contends on the
  same file. A lane that has to queue prints one line naming the peer (lane,
  pid, worktree) and waits up to `MPMC_LANE_LOCK_TIMEOUT` seconds (default
  1800). The lock is held on an inherited file descriptor for the lane's
  lifetime, so the kernel releases it on success, failure, `SKIP (77)`, and
  signals alike.
- A lane that cannot take the lock within the timeout reports an environment
  error and exits 75. That is distinct from a test failure (exit 1) and from a
  skip (exit 77): `tools/quality.sh` prints `quality: environment error: ...`
  and exits 75. The fix is to rerun the lane alone once the peer exits; the
  timeout is never evidence against the change.
- `tools/quality/lane_lock.sh --selftest` proves both directions without a
  container: two lanes contend so one waits and both pass, and a held lock
  times out with exit 75 and the environment-error message. `quality.sh` runs
  it before the container lanes.
- `tools/quality/gcc_compile.sh` compiles the tracked first-party C and C++
  sources and harnesses, excluding the CBMC proof harnesses owned by
  `tools/verify_cbmc.sh`, with
  `-Werror -Wall -Wextra -O2 -D_FORTIFY_SOURCE=1 -DNDEBUG`. It fails on any
  diagnostic, names the file, and catches `unknown-pragmas`,
  `format-truncation`, and `restrict` that a clang-only run misses. C++17 and
  C++20 translation units are grouped the way their Bazel targets select a
  standard.
- The image is pinned by its multi-arch index digest; the runtime selects the
  host architecture (amd64 or arm64), the per-arch config digest is checked
  against the pin, and the installed compiler must report GCC 13.x. On aarch64
  the lane skips the Clang-only shared-memory atomics (`mpmc_shm.c`,
  `test_lse_gate.c`, and `test_shm_internals.c`, which includes the production
  translation unit to reach its static helpers) and the `__yield()` benchmark
  TUs with a visible message.
- The lane approximates the hosted GCC 13 build rather than mirroring it: the
  image ships GCC 13.5.0 against the hosted 13.3.0 pin, it omits `-Wpedantic`
  and the Bazel strict warning set (`-Wshadow`, `-Wundef`, `-Wcast-qual`,
  `-Wformat=2`, `-Wimplicit-fallthrough`, `-Wdouble-promotion`), and it does
  not run the Bazel link or test steps. The linux/amd64 test lane below applies
  that strict warning set to the test translation units it builds.
- A host without a container runtime reports a visible skip and the final gate
  summary says so; the hosted build remains the backstop. Podman is the
  default runtime, and an explicit `MPMC_CONTAINER_RUNTIME` may name podman or
  docker (image IDs are compared with the `sha256:` prefix normalized).
- `tools/quality/linux_clang_tidy.sh` runs clang-tidy 18 with the Linux header
  models. The analysis binary is the official LLVM 18.1.8 Linux archive; its
  SHA-256 matches the Quality workflow pin, and it is extracted once into
  `${MPMC_QUALITY_CACHE:-$HOME/.cache/mpmc-quality}`. The cache is verified on
  every run, mounted read-only, and analysis runs with `--network=none`, so
  later runs are offline. The x86_64 archive needs the pinned jammy
  `libtinfo5` package; its data tarball is zstd-compressed, so an amd64 host
  needs `zstd` to extract it once.
- The primary header model is the pinned `gcc:13` image (Debian 12, glibc
  2.36, GCC 13.5 libstdc++). glibc headers, Linux uapi headers, and libstdc++
  come from the image, which is a header model rather than the analyzed
  compiler.
- The lane analyzes the GCC lane's translation-unit inventory plus the public
  header profiles and CBMC harnesses that `tools/clang_tidy.py` analyzes
  explicitly. Every tracked C/C++ source must be classified, and an empty
  group is a hard failure. The full-profile pass uses the reviewed
  `.clang-tidy` and child profiles, runs on the primary model, and fails on
  any diagnostic.
- The `misc-include-cleaner` audit copies the first-party tree, removes every
  `misc-include-cleaner` NOLINT, reruns only that check, and requires the
  result to equal the reviewed `LINUX_INCLUDE_CLEANER_ALLOWLIST` imported from
  `tools/clang_tidy.py`. A new diagnostic, a stale entry, unparsable output,
  or a lost job fails closed, so a baseline cannot drift between the hosted
  and local lanes.
- The audit runs against two header models: the primary Debian glibc 2.36
  model and the hosted `C/C++ static analysis` runner's Ubuntu 24.04 glibc
  2.39 model. libc versions move standard macros between headers (`AT_HWCAP`
  moved to `<elf.h>` in glibc 2.37), so provider drift can be invisible on one
  model and a diagnostic on the other.
- The Ubuntu model is the exact `libc6-dev` 2.39-0ubuntu8.13 and
  `linux-libc-dev` 6.8.0-90.91 packages for the host architecture, pinned by
  version and SHA-256, downloaded once from Launchpad into the same cache,
  and verified (including the `libc6` dependency and `__GLIBC_MINOR__` 39)
  before use. It is extracted into the cache and mounted read-only. Only the
  include-cleaner audit, not the full profile, is duplicated, which keeps the
  extra cost to one parse per translation unit. A model that cannot be
  prepared is a hard failure, never a skip.
- A **first** run needs outbound access to `launchpad.net`, just as the LLVM
  archive and the container image must be downloaded once. A machine with no
  network access and an unpopulated cache cannot fetch these packages, so it
  fails the gate hard rather than silently skipping the second model.
- A host without a container runtime prints a visible skip (exit 77) and the
  final gate summary names the skipped Linux clang-tidy lane. The hosted
  Linux static-analysis job remains the backstop. A changed image, header
  package, or tool digest, an unreviewed clang-tidy version, an unreachable
  engine, or any diagnostic is a hard failure.
- The lane approximates the hosted job: the primary model is Debian 12 glibc
  2.36, the Ubuntu model supplies only the hosted libc and Linux uapi headers
  while libstdc++ still comes from the `gcc:13` image, and on arm64 it
  analyzes the baseline actions only, not the separate `arm64-lse` Bazel
  configuration. The hosted `Quality (source and config, Linux arm64)` job
  remains authoritative for those differences.
- `tools/quality/linux_run.sh` builds and executes the C and C++ test
  targets in the same pinned `gcc:13` image under linux/amd64. It reuses the
  multi-arch index and per-arch config pins, runs with `--network=none`, and
  mounts the source tree read-only. On an arm64 host with amd64 emulation it
  executes the pinned amd64 manifest and verifies `uname -m` is `x86_64`
  before running any case. The lane requires a Git checkout on the host: the
  read-only container mount carries no Git metadata, so the host enumerates
  the tracked test translation units with `git ls-files` and passes them in.
- The inventory covers every tracked test translation unit in
  `bindings/c/tests` and `bindings/cpp/tests` with a first-party C/C++
  extension (`.c`, `.cc`, `.cpp`, `.cxx`), and requires each one to be
  classified by the case table. An unclassified or renamed source in those
  trees, an untracked C/C++ test source there, or an empty inventory fails
  closed. The `examples/c` and `bench` `cc_test` translation units are
  compiled by the hosted GCC 13 job and run by the Bazel test matrix, but
  this execution lane does not classify them.
- The test translation units compile with the hosted strict warning surface:
  `-Werror` plus the `STRICT_COPTS` set from `bindings/c/copts.bzl`
  (`-Wshadow`, `-Wundef`, `-Wcast-qual`, `-Wformat=2`,
  `-Wimplicit-fallthrough`, `-Wdouble-promotion`) on top of
  `-Wall -Wextra -Wpedantic`. A local that shadows a file-scope typedef is
  therefore a hard error locally, as it is in the hosted GCC 13 job.
- The one classification exception is the arm64-only LSE gate. On linux/amd64
  its Bazel target is incompatible: the fail-closed seam and the LSE
  instructions are arm64-only. On linux/arm64 GCC 13 rejects the
  shared-memory atomics at compile time by design (the header `#error`), so
  this GCC lane cannot compile the gate or the shared-memory translation unit
  it includes; the hosted Linux arm64 Clang job compiles and runs
  `//bindings/c/tests:lse_gate` and is the proof for that direction. The skip
  message names the target architecture and the matching reason.
- The gate wires only the linux/amd64 run. `MPMC_LINUX_RUN_ARCH=arm64` selects
  the pinned arm64 image on an arm64 host, but that path does not complete for
  two reasons. First, aarch64 GCC outlines the 16-byte atomics into libatomic
  `__atomic_*_16` helpers, while the lane links `-latomic` only when the
  machine is `x86_64`; the first in-process basic case therefore fails to link
  with undefined `__atomic_*_16` symbols before any shared-memory case runs.
  Second, the shared-memory atomics are still rejected at compile time by the
  header `#error`: aarch64 GCC is refused because its outlined atomics and
  runtime LSE dispatch are unsupported. The hosted arm64 Clang jobs remain
  authoritative for linux/arm64 test execution.
- On a host whose architecture differs from linux/amd64 and whose runtime has
  no amd64 emulation, the pinned image cannot start at all and the runtime
  reports an exec-format or platform-mismatch error. The lane then prints a
  loud, named `SKIP (77)` and the final gate summary names the skipped Linux
  amd64 test lane; the hosted `Quality (source and config, Linux x86_64)` job
  remains the proof that the tests execute on linux/amd64. The lane never
  falls back to running arm64.
- Emulation that is present but broken is a hard failure, never a skip: a
  probe that starts but reports an unexpected `uname -m`, a changed image or
  config, an unreachable engine, or any failing case fails the gate. Any probe
  failure on a host that is already the target architecture is also a hard
  failure.
- The lane mounts tmpfs at `/root` and `/tmp` so the shared-memory tests keep
  their anchor on a local filesystem even when the container runtime's root is
  FUSE-backed. The hosted Linux jobs provide ext4 or overlayfs and remain
  authoritative for filesystem behavior. A host without a container runtime
  reports a visible skip (exit 77) and the final gate summary names the
  skipped Linux amd64 test lane.
- It runs the Rust advisory and REUSE gates, then checks shell, Actions, YAML,
  Starlark, Markdown, text, Python (including `PY` heredocs and `python3 -c`
  arguments in tracked shell inputs and workflows), TOML, every tracked CMake
  input and install template, JSON (including `MODULE.bazel.lock`), JSONC, and
  MSBuild XML and `NuGet.config`.
- `tools/check_docs.py` walks every tracked Markdown page from `docs/index.md`,
  checks each relative link and image target, requires one H1 per page, and
  flags prose paragraphs that render beyond eight lines at the 120-column
  limit. Reviewed paragraph exceptions carry an exact prefix and a reason.

## Prerequisites

| Check                  | Requirement                                                                                                                                                                                                                                                                                    |
| ---------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Source/config          | Node 22 or newer (CI pins 24.23.0); Python 3.11 or newer with `venv` (`tools/check_config.py` needs `tomllib`), and every Quality matrix cell pins and asserts Python 3.12.3; the CI Lean job parses every `tools/*.py` with CPython 3.11 so the tools stay runnable on the documented minimum |
| Rust advisories        | `cargo-audit` 0.23.0, installed from the SHA-256-verified release asset; RustSec advisory database network access; no Rust compiler                                                                                                                                                            |
| npm advisories         | `npm` from the pinned Node 24.23.0; npm registry access; the committed `tools/quality/package-lock.json`                                                                                                                                                                                       |
| Python advisories      | `pip-audit` 2.10.1 from the hash-locked Python requirements; PyPI advisory data network access                                                                                                                                                                                                 |
| Licensing              | REUSE 6.3.0 from the hash-locked Python requirements                                                                                                                                                                                                                                           |
| NuGet audit            | .NET SDK 11.0.100; `NuGetAudit`, `NuGetAuditMode=all`, and `NU1900`/`NU1901`--`NU1904`/`NU1905` as errors in `bindings/csharp/Directory.Build.props`; explicit `nuget.org` `<auditSources>` in `bindings/csharp/NuGet.config` and the generated package-smoke consumer config                  |
| C/C++ format           | `clang-format` 18.1.8: the SHA-256-verified wheel on Linux, Homebrew `llvm@18` on macOS                                                                                                                                                                                                        |
| C/C++ analysis (Linux) | LLVM `clang`/`clang++`/`clang-tidy` 18.1.8 from the SHA-256-verified release archive; Python 3.12.3; Bazelisk 1.31.0 with Bazel 9.3.3 on Go 1.27.3                                                                                                                                             |
| C/C++ analysis (macOS) | Apple `clang`/`clang++` for Bazel compile actions and Homebrew `llvm@18` for `clang-tidy`; Python 3.12.3; Bazelisk 1.31.0 with Bazel 9.3.3 on Go 1.27.3                                                                                                                                        |
| C/C++ host toolchain   | `gcc` and `g++` remain installed for Bazel host tools on Linux; Clang is the selected compiler                                                                                                                                                                                                 |
| arm64 lanes            | GitHub-hosted `ubuntu-24.04-arm`; the same LLVM 18.1.8 release archive (native aarch64) plus apt `gcc`, `g++`, and `python3-venv`; exact versions are asserted against `tools/quality/toolchains.env`                                                                                          |

- The C/C++ scripts use the installed binaries. Set `CC`, `CXX`, `CLANG_TIDY`,
  or `CLANG_FORMAT` to select a different toolchain.
- The macOS lane runs Apple Clang for Bazel compile actions and sets
  `CLANG_TIDY` to `$(brew --prefix llvm@18)/bin/clang-tidy`, so the analyzer
  and parser stay separate.
- A local run analyzes the host architecture; the native Linux arm64 lane
  exists only in CI, so exercise architecture-specific changes through that
  lane or a matching host.

## Analyzer set

- `tools/quality/analyzer-set.toml` is the canonical closed analyzer set. It
  records one language entry per tracked source, configuration, documentation,
  and text class, the blocking tools for each class, and every deliberate
  exclusion with its policy reason.
- A path maps by exact path, then by directory prefix (so
  `.github/workflows/` and `.github/actions/` cover new files without
  enumeration), then by basename, then by suffix.
- `tools/check_analyzer_set.py` enumerates `git ls-files` fail-closed and
  requires every tracked path to map to exactly one manifest language.
- It rejects a code language without a blocking tool, an unknown tool, a
  duplicate language, a duplicate or empty selector claim, same-priority prefix
  or extension selectors that overlap, and an unreasoned or duplicate
  exclusion.
- It also compares the full CodeQL matrix, including rejecting matrix keys
  other than the single `include:` list, and the executable quality lanes with
  fixed, independent registries in both directions, so deleting a lane from
  both the `required` block and its invocation still fails, and an unknown
  executable command fails closed.
- The lane parser excludes the malformed-input audit probe region and requires
  the production `npm audit` from `tools/quality` against the committed
  lockfile and the production `pip-audit` against the hash-locked requirements,
  so a probe cannot stand in for a deleted real lane.
- `tools/quality.sh` runs the checker's self-test and the live coverage check
  before the language-specific gates, so a new tracked file class or a
  hand-edited manifest cannot silently narrow the set.
- A new analyzer, check family, or rule group requires a reviewed manifest
  revision, not an ad-hoc suppression.

## Profiles

| Scope                 | Tool                             | Profile                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| --------------------- | -------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Shell                 | ShellCheck, shfmt                | Every tracked `*.sh`/`*.bash` file, any non-`.sh` shell input whose first line is `# shellcheck shell=` (including `tools/quality/toolchains.env`), and every `run:` scalar in tracked workflows and composite actions extracted by `tools/check_yaml_shell.py`; 2-space, case-indented                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| Actions               | actionlint, zizmor               | Workflows and composite actions; offline                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| YAML                  | yamllint                         | Every tracked `*.yml`/`*.yaml` file plus the extensionless `.yamllint`, `.clang-format`, and `.clang-tidy` YAML files at any depth and `cmake/.gersemirc`: syntax, duplicate keys, document-start, 120-column line length, indentation, whitespace                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| Starlark              | buildifier                       | Every tracked `BUILD`, `WORKSPACE`, `MODULE.bazel`, arbitrary `*.bazel`, and `*.bzl` file; formatting and lint warnings                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| Markdown              | Prettier, markdownlint-cli2      | Prettier 3.10.3 (`proseWrap: preserve`, LF) checks every tracked Markdown file; markdownlint-cli2 runs with `default: true`; MD013 bounds prose and headings at 120 columns and skips tables/code blocks; MD060 uses `aligned` spacing; `tools/check_config.py` rejects a disabled rule or any style outside `any`, `aligned`, `compact`, and `tight`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| Links                 | Lychee                           | Offline tracked Markdown with anchor-only fragment checks; online external links are excluded because remote state is unbounded and transient                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               |
| Licensing             | REUSE                            | Every tracked file must resolve copyright and `CPAL-1.0` data, including generated files mapped in `REUSE.toml`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| Text                  | typos                            | Every tracked file, including hidden paths such as `.github`; repository dictionary with documented exceptions                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| Hygiene               | editorconfig-checker             | Charset, EOL, final newline, trailing whitespace, and indentation; indentation size is scoped to `unset` only for files whose indentation is owned by a pinned formatter, the generated lake manifest, and verbatim license texts                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| Python                | Ruff, mypy                       | Tracked `*.py` paths only; Ruff `select = ["ALL"]`; the only global ignores are the exact formatter-owned `COM812`/`ISC001` pair, recorded here and enforced by `tools/check_config.py` as explicitly approved tool-level exceptions rather than code suppressions; CLI output is suppressed by an exact line-local `# noqa: T201` with a stated reason; no complexity or argument-count suppression remains; mypy `strict` targeting Python 3.11                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| Embedded Python       | `tools/check_embedded_python.py` | Parses every `PY` heredoc and single-line `python3 -c` argument in tracked shell inputs (including both constructs on the same opener line), the `run:` blocks of tracked workflows, and composite-action `run:` steps (`.github/actions/**/action.yml` and `action.yaml`), including inline `- run:` list items, indentless `steps:` lists, quoted `jobs`/`steps` keys, quoted inline `run:` scalars decoded with YAML's doubled-quote and escape rules (malformed or ambiguous quoting fails closed instead of yielding an empty snippet), direct `shell: python` bodies, quoted or unquoted `shell` keys, `shell:` written as the first key of a `- ...` step item, and literal or folded block headers with explicit indentation indicators such as `2`, `-2`, or `>-2`; unsupported or inconsistent block headers fail instead of yielding no snippet; reports the file, job, step, line, and syntax error; lints the same snippets with the repository Ruff configuration (`select = ["ALL"]`, Python 3.11, 88 columns) and reports every Ruff diagnostic; the seven fragments whose host owns the module shape carry an exact first-line `# noqa: <codes> - <reason>` comment for only the codes they emit (`CPY001`, `D100`, and, where applicable, `INP001`), with the two shebang fragments placing the same exact comment immediately after the shebang so the shebang stays first; a bare `# noqa`, a file-wide `# ruff: noqa` or `# flake8: noqa`, `ALL`, the self-suppressing `RUF100` meta code, unknown or extra codes, a code Ruff does not emit for that fragment (including an unused allowed synthetic code), and a missing or empty reason are rejected, and synthetic-module codes are accepted only in the first-line form; there is no per-path, per-line, or digest suppression table, and a new fragment or code without the exact comment fails closed; never executes a snippet |
| TOML                  | Taplo                            | Format and schema-free lint                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| CMake                 | gersemi                          | Safe formatting and parse check for every tracked `CMakeLists.txt`, `CMakeLists.txt.in`, `*.cmake`, and `*.cmake.in` file, including the installed-package templates in `cmake/`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| JSON/XML              | `tools/check_config.py`          | Strict JSON (including `MODULE.bazel.lock`), JSONC with comments and trailing commas blanked before strict parsing, TOML, and MSBuild XML parsing; targeted checks require the Markdownlint `default: true` and a valid MD060 style, the exact `11.0.100`/`disable` SDK pin in every `global.json`, the Markdownlint and Prettier pins shared by `tools/quality/package.json` and its lockfile, the reviewed `Directory.Build.props` policy on every declaration (including `AnalysisLevel`, `EnforceCodeStyleInBuild`, and `NuGetAuditLevel`), project and package shape, and the `Project` or `Solution` root element of each tracked MSBuild file and the `configuration` root of each tracked `NuGet.config`; no general JSON, TOML, or XML schema is enforced                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| C/C++ format          | clang-format                     | LLVM base, 2-space, 80 columns; every tracked C/C++ source (`.c`, `.cc`, `.cpp`, `.cxx`), header (`.h`, `.hh`, `.hpp`, `.hxx`), and `.inc` file, including the generated `bindings/c/include/mpmc/detail/kernel.inc`; the selector inventory is self-tested with representative `.hh`/`.hxx` paths; the generator emits clang-format-canonical 80-column text, so no generated-file formatter exception is needed; clang-format does not enforce the column limit inside an explicit `// clang-format off`/`on` region, and the regions in `bindings/c/include/mpmc/detail/impl.h` exist only for line-local NOLINTs whose exact checks and C11 reason cannot fit in 80 columns                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| C/C++ analysis        | clang-tidy                       | Bazel `-c opt`/NDEBUG actions plus explicit profiles (public headers, consumers, CBMC harnesses, comparison stub); test/benchmark/example/consumer child profile inherits the root profile; on arm64 Linux a second `--config=arm64-lse` aquery pass; Linux and macOS lanes                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| Analyzer set          | `tools/check_analyzer_set.py`    | `tools/quality/analyzer-set.toml` is the canonical closed set: every tracked path maps to exactly one language by exact path, directory prefix, basename, or suffix; every code language has a blocking tool; the full configured CodeQL matrix must equal the exact `c-cpp: manual`, `csharp: manual`, `python: none`, `actions: none` `include:` list, with unexpected matrix keys, duplicate, extra, missing, and build-mode-mutated cells rejected; the fixed executable lane registry is compared with the `tools/quality.sh` required block and its real invocations in both directions (including both `ruff` and `taplo` subcommand lanes and every checker-script invocation), the malformed-input audit probes are excluded from lane matching and the real npm and pip audits are required, an unknown command fails, and every exclusion carries its policy reason; run before the language-specific gates                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| C#                    | .NET analyzers                   | all rules enabled by the SDK's `latest-all` analysis level plus IDE0005; code style in build and warnings as errors; the static checks probe analyzer, code-style, and audit properties in Debug and Release and build a seeded control that fails unless CA1031 and IDE0005 are enforced; the negative fixture keeps analyzers and code style enabled for every build and proves the exact CS diagnostic in each intentionally uncompilable negative region; restore-time NuGet audit over all direct and transitive packages, with `NU1900`, `NU1901`--`NU1904`, and `NU1905` as errors                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| Dependency advisories | cargo-audit                      | 0.23.0 over every tracked `Cargo.lock`; RustSec vulnerabilities and warnings fail                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| npm advisories        | npm audit                        | The committed `tools/quality/package-lock.json`; `--audit-level=low`, `--package-lock-only`; no install or lock rewrite                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| Python advisories     | pip-audit                        | 2.10.1 over the complete hash-locked `tools/quality/requirements.txt`; `--require-hashes --disable-pip --strict`; no resolution or lock rewrite                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| Lean                  | Lake, lean-fmt                   | Warnings as errors, built-in linters, no file-wide linter disables; lean-fmt `v4.36.0-fmt.2` checks every tracked `*.lean` file with `lake exe lean-fmt format --check`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| Rust                  | rustfmt, Clippy, rustdoc         | `clippy::all`, `clippy::pedantic`, and `clippy::cargo` on every crate and target, warnings as errors; rustdoc `-D warnings` for `bindings/rust`, `examples/rust`, and both comparator manifests                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |

## C/C++ analysis profile

### Root clang-tidy profile

- The root profile enables `clang-diagnostic` and every check in the
  `clang-analyzer`, `bugprone`, `cert`, `concurrency`, `google`, `hicpp`,
  `llvm`, `misc`, `modernize`, `performance`, `portability`, and `readability`
  families.
- The readability family is enabled as a whole through `readability-*`; no
  member is listed individually or disabled, and the family self-test proves
  every installed check is resolved as enabled.
- `WarningsAsErrors` is `*`, and the header filter covers first-party headers.
- POSIX and Darwin feature-test macros (`_GNU_SOURCE`, `_DEFAULT_SOURCE`,
  `_DARWIN_C_SOURCE`, `_POSIX_C_SOURCE`) are allowed by name in
  `bugprone-reserved-identifier`, `cert-dcl37-c`, and `cert-dcl51-cpp` instead
  of disabling those checks.
- `misc-non-private-member-variables-in-classes` enables
  `IgnoreClassesWithAllMemberVariablesBeingPublic`, so intentionally public
  aggregate structs are not reported while classes that mix public and
  non-public state still are.

### Concurrency family

The root and child profiles keep the whole `concurrency` family, so
thread-safety checks run on test, benchmark, example, and installed-consumer
sources as well.

Any `concurrency-mt-unsafe` suppression is line-local: the environment is read
before any worker starts, and the descriptor census uses a private `DIR` stream
that no other thread shares. The test-only anchor seam compiled into
`bindings/c/src/mpmc_shm.c` under `MPMC_SHM_TESTING` carries a line-local
`concurrency-mt-unsafe` NOLINT because tests fix that environment before any
thread exists.

### Header-only public surfaces

- Production translation units use the root `.clang-tidy`; the C public headers
  inherit it through `bindings/c/src/`.
- The header-only public surfaces are also analyzed directly as explicit
  root-profile translation units by `tools/clang_tidy.py`:
  `bindings/c/include/mpmc.h` as a C11 header and as a C++17 header, plus
  `bindings/cpp/include/mpmc/shm.hpp` and
  `bindings/cpp/include/mpmc/shm_fluent.hpp` as C++ header units.
- On x86-64 (`x86_64`/`amd64`) those profiles and the installed consumers that
  include the header-only implementation carry `-mcx16`; arm64 hosts do not
  receive the flag.
- The five `verification/cbmc` harnesses are explicit root-profile translation
  units parsed with the same include roots and `MPMC_SHM_TESTING`/`MPMC_CBMC`
  defines as `tools/verify_cbmc.sh`; `__CPROVER__` and a no-op
  `__CPROVER_assume` macro are supplied to the parser.
- `bench/compare.cpp` is analyzed against the analysis-only, un-linkable
  reference stub in `bench/reference/`. That stub refuses to compile unless
  `MPMC_REFERENCE_ANALYSIS_ONLY` is defined; only the clang-tidy profile and the
  manual `//bench:compare` library define it.
- The library exists only so the CodeQL extraction build compiles the source
  against the stub; it is not a runnable comparison. A real comparison requires
  the pinned external `mpmc-queue` checkout and its include directory, as
  documented in `bench/compare.cpp`.

### Coverage audit

- The coverage audit enumerates every tracked first-party C/C++ source and
  every tracked header.
- A source must have a Bazel compile action, an explicit profile, or a reasoned
  exclusion.
- A header must have an explicit header profile, a reasoned exclusion, or be
  observed by the C preprocessor while analyzing an actual unit with that
  unit's flags.
- `tools/clang_tidy.py` runs the real compiler with `-M` (after removing
  Bazel's depfile flags) and records the observed dependency paths.
- Bazel `input_headers` are deliberately not accepted: they include headers
  behind inactive branches that the translation unit never reaches.
- A self-test builds a live header and a header reachable only through `#if 0`,
  and fails if the dead header is counted.
- The installed public headers must additionally be observed from an explicit
  header profile, so a test translation unit cannot be their only coverage.
- Every successful run prints the source and header coverage counts.
- Test, benchmark, example, and installed-consumer translation units use
  `tools/quality/clang-tidy-tests.yaml`, which sets `InheritParentConfig: true`
  and adds no check disables, so the child profile is the root profile.
- `tools/clang_tidy.py` selects the child profile for `bindings/c/tests/`,
  `bindings/cpp/tests/`, `bench/`, `examples/`, and `tests/consumer/`; every
  clang-tidy invocation receives an absolute `--config-file=<path>`.

### macOS analyzer split

The macOS lane keeps the same split between producer and analyzer: Bazel
compile actions use Apple `clang`/`clang++`, and `CLANG_TIDY` points at the
Homebrew LLVM 18 `clang-tidy`.

That is why the lane can parse the Apple SDK headers with the compiler that
produces the objects while still enforcing the pinned LLVM 18 check set. The
LLVM 18 macOS SDK header model has known gaps; every gap is annotated at its
first-party use site with a reasoned NOLINT rather than by disabling the check.
The macOS lane therefore runs the same profile as the Linux lanes.

### DeprecatedOrUnsafeBufferHandling

- The production root profile enables
  `clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling` with
  the rest of the `clang-analyzer-*` family.
- Its only suggested replacement is a C11 Annex-K `_s` function, which does not
  exist on Linux or macOS.
- The check only diagnoses non-builtin C11 calls, so the audit removed 195
  stale annotations above calls where the check does not fire under the
  production profile. It also converted 63 literal-only `fprintf` calls to
  `fputs`.
- The 269 remaining line-local entries cover 93 direct `fprintf` diagnostics
  (including fixed-prefix writes), 9 `FAIL` macro invocations whose macro
  checks the return, two checked helper writes, and 165 glibc buffer-call
  entries.
- Six of those entries are exact `snprintf` sites in
  `bindings/c/src/mpmc_shm.c` that remain because the separate
  kernel-diagnostics audit compiles C11 without `_GNU_SOURCE`, where the check
  does fire; each is an exact line-local exception, not a family-wide disable.
- Each reason names the unavailable Annex-K alternative, and most also name the
  destination (not a caller buffer) and return-value handling.
- Unchecked `snprintf`/`vsnprintf` sites now use `mpmc_test_format`, which
  aborts on truncation, or an explicit return-value bound check.
- The tool's self-test compiles one probe that must report the check and one
  line-local suppression that must not, so the check cannot silently disappear.

### Easily swappable parameters

- `bugprone-easily-swappable-parameters` is enabled. LLVM 18's only options for
  the check are parameter-name and parameter-type filters; there is no
  function-scoped option, and `--verify-config` rejects `IgnoreFunctions` as an
  unknown option.
- Filtering the ABI parameter names would also suppress unrelated findings, so
  the profile keeps the default options.
- Every non-ABI site was refactored instead of annotated: benchmark, example,
  test, and internal helpers now pass parameter structs or named option objects
  where two adjacent arguments were role-specific, and the fnv and hash
  helpers use a distinct accumulator type.
- The CAS hooks in `bindings/c/include/mpmc/detail/atomics.h` take distinct
  typed operands: `mpmc_cas_u64` receives `mpmc_cas_u64_expected` and
  `mpmc_cas_u64_desired`; `mpmc_cas_cell` receives `mpmc_cas_cell_expected`,
  `mpmc_cas_cell_desired`, `mpmc_cas_cell_success_order`, and
  `mpmc_cas_cell_failure_order`.
- Transposing expected and desired values, or the cell CAS success and failure
  orders, is therefore a compile error, not a same-type argument-order
  mistake. No CAS swappable-parameter suppression remains.
- `mpmc_init_in_place` in `impl.h` takes an `mpmc_init_geometry` value whose
  named `capacity`, `mask`, and `limit` fields make a capacity/limit
  transposition impossible, and the public `mpmc_new` constructor takes an
  `mpmc_new_geometry` value whose named `capacity` and `limit` fields do the
  same. Neither carries a capacity/limit transposition suppression.
- The CAS hooks are internal `static inline` helpers, not exported entry
  points.
- `Mpmc/Codegen.lean` constructs the typed operands as `const` locals
  `_expected`, `_desired`, `_success_order`, and `_failure_order`, then renders
  every `casHint` call as `mpmc_cas_u64(pointer, _expected, _desired, order)`
  and passes the four typed locals to the 16-byte cell hook.
- Building the wrappers does not change the atomic instruction, the memory
  order, or the fixed-slot call sequence.
- The generator still puts a line-local
  `// NOLINTNEXTLINE(misc-use-anonymous-namespace, modernize-use-trailing-return-type)`
  annotation immediately before each kernel entry-point signature and a
  line-local `// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)`
  annotation before the packed ABI parameter line, because the wrapped
  parameter list puts the
  swappable-parameter finding on that continuation line.
- The four generated `casHint` stores whose result register is never read now
  discard the result with an explicit `(void)` cast, and the two generated
  `loadCell` locals are `const`, so the generator no longer needs dead-store or
  const-correctness suppressions.
- The generated body also spells the queue parameter `queue`, the virtual
  registers `reg0`..`reg8`, and each register initializer on its own line, and
  it renders a conditional branch as a state assignment with the fall-through
  target as the default and the taken target as the override; the generated
  entry points run a `for (;;)`/`switch` dispatch loop instead of `goto`, so
  `cppcoreguidelines-avoid-goto` has no remaining site.
- These changes satisfy `readability-identifier-length` and
  `readability-isolate-declaration` and reduce the measured cognitive
  complexity without changing the fixed-slot call sequence, the memory orders,
  or any branch target.
- Those line-local annotations are comments added while rendering, not part of
  `kernelText`; the formatted body itself is what the digest covers.
- The code-generation change updates that rendered-text digest but not the shm
  ABI hash, whose compatibility digest remains pinned to the reviewed base
  value; the `mpmc_cell`, `mpmc_slot`, and `mpmc_queue` sizes and offsets are
  unchanged.
- Those fixed-ABI declarations and the reviewed generated entry points are the
  only remaining suppressions for these checks. A deliberately swapped probe
  outside them is still reported, and the unsuppressed-diagnostic audit below
  fails if a generated site moves or a new diagnostic appears.

### Identifier length

`readability-identifier-length` is enabled. Its 580 findings were renamed to
role-bearing names (`queue`, `descriptor`, `channel`, `succeeded`, `wait_time`,
`consumer_index`, and so on) rather than deleted or filtered.

The generated kernel and the public C/C++ headers are included: the generator
emits `queue` and `regN`, `impl.h`/`mpmc.h` use `queue`, the atomics helpers
use `pointer`, `cell`, `expected`, `desired`, `success_order`, and the operand
wrapper fields `value`, `marker`, and `payload`, and the C++ façade uses
`left`/`right`, `generation`, `shm_config`, and `callback`. The check's options
keep the default three-character minimum and the default `^[ijk_]$`
loop-counter exception; no namespace or macro filter is relaxed.

### Isolate declarations

`readability-isolate-declaration` is enabled. The atomics assembly blocks
declare one register per statement, and the generator emits one
`uint64_t regN = 0;` declaration per line. The remaining multi-declarations
were split without changing initializer order or evaluation.

### Header guards

`llvm-header-guard` is enabled. Headers under `bindings/*/include` use the
LLVM-convention guard derived from their path, including
`MPMC_DETAIL_KERNEL_INC` for the generated kernel.

LLVM 18's check builds its preferred guard from the absolute checkout path for
headers outside an `include/` directory, which would make the guard
machine-specific. All 24 affected headers therefore keep a stable hand-written
guard and carry a line-local `NOLINT(llvm-header-guard)` naming the
path-embedding defect: 23 are benchmark, reference, and test-support headers,
and `examples/cpp/example_format.h` is the remaining example header outside
that category. The previously unguarded reference shim now has
`MPMC_REFERENCE_MPMC_MPMC_QUEUE_HPP`. These are proved false positives, not a
family disable, and a header without a guard is still reported.

### Include cleaner

- `misc-include-cleaner` is enabled. The tool runs a second audit over a copy
  of the first-party tree with every `misc-include-cleaner` annotation removed
  (`NOLINT`, `NOLINTNEXTLINE`, and `NOLINTBEGIN`/`NOLINTEND`), then runs each
  unit with `--checks=-*,misc-include-cleaner`.
- The audit must reproduce exactly the reviewed `path:line:column: message`
  baseline for the running platform and pinned clang-tidy version in
  `tools/clang_tidy.py`; a new diagnostic, a stale entry, or an unreviewed tool
  version fails.
- The Darwin baseline is 152 exact diagnostics compiled from the LLVM 18.1.8
  macOS 15 run. The Linux baseline is the 72 reviewed diagnostics measured with
  the pinned LLVM 18.1.8 toolchain after annotations were stripped; the audit
  fails if a host produces a different set.
- On both platforms even a direct `<sys/types.h>`, `<fcntl.h>`, `<sys/file.h>`,
  `<sys/stat.h>`, `<signal.h>`, `<poll.h>`, `<time.h>`, `<pthread.h>`,
  `<stdlib.h>`, or `<limits.h>` does not map the POSIX/BSD symbols it declares
  (for example `pid_t`, `O_RDONLY`, `flock`, `S_IFMT`, `sigset_t`, `pollfd`,
  `CLOCK_MONOTONIC`, `pthread_t`, `realpath`, and `PATH_MAX`), and the C++ model
  does not map the `UINT*_C` macros or placement `new`.
- The repository has 175 line-local `misc-include-cleaner` directives: 173
  `NOLINTNEXTLINE` comments and two trailing `NOLINT`s; no
  `NOLINTBEGIN`/`NOLINTEND` region remains in the audited first-party C and C++
  sources. They name the header and symbol the model misses.
- There is no global exception for the check. Remove a suppression only after
  the corresponding platform header model maps the named symbol and that
  platform's audit reports the diagnostic as stale; a pin bump alone is not the
  removal condition.
- A synthetic self-test proves the stripper, the exact-diagnostic parser,
  platform/toolchain selection, new-finding rejection, and stale-entry
  rejection on every host.

### Redundant declarations

`readability-redundant-declaration` is enabled. The macOS SDK `<sys/sysctl.h>`
redeclaration of `sysctlbyname` is suppressed by a check-specific
`NOLINTNEXTLINE(readability-redundant-declaration)` on the first-party
declaration at `bindings/c/include/mpmc/detail/atomics.h`; the declaration is
needed so strict C11 consumers need not include `<sys/sysctl.h>`, and the
reason names that constraint.

Other checks on the same line stay active: a self-test proves
`readability-identifier-length` still reports there while the
redundant-declaration finding is suppressed. `tools/clang_tidy.py` still passes
a repository-relative line filter, but it now contains full-file ranges for
every first-party C/C++/`.inc` file and excludes no line. The filter includes
the dotted spelling of quoted `..` includes because clang-tidy matches
diagnostic paths literally. First-party redundant declarations are therefore
still reported, including a deliberate probe.

### Static definitions in anonymous namespaces

`readability-static-definition-in-anonymous-namespace` is enabled. The 67
findings were redundant `static` specifiers in the anonymous namespaces of
`bindings/cpp/tests/test_shm_cpp.cpp` and `test_shm_fluent.cpp`; the specifiers
were removed because the anonymous namespace already gives the entities
internal linkage. No finding remains.

### Non-const parameters

`readability-non-const-parameter` is enabled. Its findings are false positives
on `mpmc_cas_u64` in `detail/atomics.h` and `control_store` in
`bench/large_compare/common/control.h`.

- The atomic-builtin sites pass the address to
  `__atomic_compare_exchange_n` or `__atomic_store_n`, whose address argument
  must be non-const, so adding `const` does not compile.
- The inline-asm `mpmc_cas_u64` sites on x86-64, arm64 LSE, and arm64 baseline
  write through the pointer, which the check cannot see, so the parameter
  cannot be `const`.
- Each site carries a line-local `readability-non-const-parameter` NOLINT
  naming that requirement; the rest of the check remains active.

### Implicit bool conversions

`readability-implicit-bool-conversion` is enabled. Its findings were fixed with
explicit comparisons (`== 0` for integer status helpers) and `? 1 : 0` returns
in the shared C headers.

The constant weak arguments of `__atomic_compare_exchange`/
`__atomic_compare_exchange_n` in `detail/atomics.h` are spelled `false`: the
shared header includes `<stdbool.h>` only for the C11 parse (C++ has the `bool`
keyword), so both `modernize-use-bool-literals` and the implicit-conversion
check are clean there and the lines carry no suppression.

`readability-make-member-function-const` is enabled; the seven methods it
reported are now `const`. `readability-convert-member-functions-to-static` is
enabled; the three adapter helpers that used no object state are now `static`.
`readability-avoid-nested-conditional-operator` is enabled; the nested unit and
kind ternaries became `if`/`else` chains or a `kind_name` helper without
changing their values. `readability-use-anyofallof` is enabled; the two needle
loops now use `std::ranges::all_of` with the same predicates.

The rest of the readability family is enabled through the same glob. Its only
finding was a duplicate `<sched.h>` include in `bench/shm/bench_common.h`,
visible only when the Linux branch of that header is compiled; the redundant
include was removed, so no site needed a suppression.

`tools/clang_tidy.py` compiles one deliberately flagged probe for each of the
47 reporting members. Two members are table-driven and stay silent until a
style policy is configured: `readability-identifier-naming` has no naming rules
in this profile, so it reports nothing until a case policy is configured, and
`readability-operators-representation` has no operator spelling preferences in
this profile, so it reports nothing until CheckOptions are configured. Both are
still enabled by the glob; the self-test requires `--explain-config` to resolve
every installed member, including these two, as enabled.

### Modernize family

The whole `modernize-*` family is enabled. The previous named removals
(`use-trailing-return-type`, `use-nodiscard`, `avoid-c-arrays`,
`macro-to-enum`, `raw-string-literal`, `use-using`,
`return-braced-init-list`, `use-nullptr`, `use-auto`, `deprecated-headers`,
`redundant-void-arg`, and `use-bool-literals`) are gone; there is no family-wide
disable and no check is removed for its finding count.

The actionable findings were fixed rather than suppressed: C++ declarations use
trailing return types, `[[nodiscard]]`, `auto` for cast initializers,
braced-init returns, raw string literals for JSON, `using` where the source is
C++-only, `std::array`/`std::vector` for C arrays, and the C++ spelling of
standard headers where the POSIX and SDK models still resolve the symbols.
`use-equals-default` was applied except for the deliberate user-provided
`disposition_borrow` destructor, whose body keeps the façade non-trivially
copyable so the compile-fail `std::bit_cast` contract stays enforced.

The remaining exceptions are proved false positives, not style choices:

- The shared C headers (`mpmc.h`, `mpmc/shm.h`, `detail/impl.h`, and
  `detail/atomics.h`) carry line-local NOLINTs for the C++-only rewrites
  (`using`, trailing return types, `nullptr`, `auto`, `(void)` parameter
  lists, C-style casts, and the `<stddef.h>`/`<stdint.h>` spellings required by
  C11) and for public constants that downstream C code may use in `#if`. There
  is no header-wide `NOLINTBEGIN`/`NOLINTEND` region: every directive is
  line-local and names its exact checks, and each C++-only rewrite site states
  the C11 constraint in the directive or an adjacent comment. The
  analyzer-suppression scan enforces only the line-local, non-block directive
  form: it rejects `NOLINTBEGIN`/`NOLINTEND`, bare `NOLINT`, and own-line
  `NOLINT(<checks>)`, but it does not verify that check names are real or that
  a reason is present; review enforces those. `require_no_c_suppressions` in
  `tools/coverage.sh` only fails when `tools/coverage/suppressions.txt` exists,
  so neither guard substitutes for review. The installed C consumer compiles
  the same tokens as C11, so those rewrites cannot be applied to the file.
- `MPMC_LIMIT_SHIFT`, `MPMC_SHM_DESCRIPTOR_SLOT_BITS`, and the example's
  `FLAG_LAST` stay macros: they participate in bitwise and shift expressions
  whose result type depends on the macro's unsigned type, and a C enum constant
  is `int`.
- POSIX and SDK symbols (`PATH_MAX`, `sigemptyset`, `kill`, `realpath`,
  `SIGKILL`) keep the C header spelling the include model resolves; each such
  include carries a line-local `modernize-deprecated-headers` NOLINT.
- Both public bounds-checked `at()` accessors carry a line-local
  `NOLINT(modernize-use-nodiscard)` because callers may legitimately call them
  only for bounds validation; marking them `[[nodiscard]]` would break
  warnings-as-errors installed-consumer builds. The bounds check still throws
  before any byte is returned.
- The generated kernel keeps a line-local
  `NOLINTNEXTLINE(misc-use-anonymous-namespace, modernize-use-trailing-return-type)`
  annotation before each entry-point signature and a line-local
  `NOLINTNEXTLINE(bugprone-easily-swappable-parameters)` annotation before the
  packed parameter line because the generated tokens must stay valid C11.
  These are exactly four directive sites (lines 19, 22, 127, and 130); the
  kernel-diagnostics audit verifies each line, complete check set, and reason
  against its independent allowlist before stripping anything.
  The generated `loadCell` locals are `const` and dead `casHint` results are
  discarded with `(void)`, so no const-correctness or dead-store suppression is
  needed; `std::unique_ptr<T[]>` and `std::make_unique<T[]>` sites carry a
  NOLINT because the array-ownership specialization is not a C array.

### Family activation self-tests

`tools/clang_tidy.py` proves each enabled family is active. It rejects any
negative entry for an enabled family, including `readability`, in the root
profile unless the entry appears in an explicit documented-exception map whose
reason is present in this document; a synthetic negative entry proves the
rejection path, and a synthetic documented entry proves the reason check.

It also compiles deliberately flagged C++ probes: one for `modernize`, one for
`google`, one per installed `llvm` and `hicpp` check, and one per reporting
`readability` check. The `readability` self-test additionally resolves the full
family through `--explain-config`, so the two policy-silent members stay in the
inventory instead of disappearing from the guard. The probes live only in a
temporary directory and are removed afterward.

### Google family

The whole `google-*` family is enabled. The actionable findings were fixed:
`google-runtime-int` sites now use `std::int64_t`, `std::uint64_t`, or
`std::int16_t` (`std::int64_t`/`std::uint64_t` for `strto*` results and protocol
lengths, and `PRIu64` where those values are printed), and the two C++ test
casts use `static_cast`.

`google-runtime-int.TypeSuffix` is `"_t"` so the diagnostic suggests the
project's fixed-width spelling instead of the non-existent `uint64`. The only
remaining suppressions are line-local `google-readability-casting` NOLINTs on
the C-style casts in `bindings/c/include/mpmc/detail/impl.h`: those casts are
inside the shared C/C++ implementation, which must remain valid C11, so
`static_cast` cannot be used there. There is no family-wide or check-wide
google exception.

### C++ Core Guidelines family

The `cppcoreguidelines-*` family is enabled check by check, not through a
family glob, so every family member is an explicit reviewed entry. No
`cppcoreguidelines` check is deferred.

- The full-family measurement on LLVM 18 reported 1,121 `pro-type-vararg`
  findings across 30 files at `cfdf9d4`; those first-party variadic call sites
  were replaced rather than suppressed.
- C++20 targets and non-public tools use `std::format`; the C++17 examples use
  `examples/cpp/example_format.h`, a small `std::to_chars`/`std::string`
  formatter, so the public headers stay C++17-compatible. C sources remain C.
- The only `pro-type-vararg` suppressions are exact reasoned
  `NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)` lines on POSIX calls
  (`fcntl`, `open`, `shm_open`, `execl`) whose platform declarations are
  variadic and have no type-safe call form.
- `pro-bounds-pointer-arithmetic` is enabled: the benchmark/example findings
  were removed with `std::span` views and the C++17-valid public headers use
  `std::next` and index views, so no pointer-arithmetic finding is suppressed.
  The non-public benchmark and example targets that need `std::span` compile as
  C++20; the public headers remain C++17-compatible.
- `avoid-goto` is enabled: the 28 generated-kernel `goto` statements were
  replaced by a `switch`-based state dispatch loop in `Mpmc/Codegen.lean`, and
  the generated header contains no `goto`.
- `avoid-magic-numbers` is enabled: its 1,329 production findings across 64
  files were replaced with named constants, `sizeof`/`offsetof`/`CHAR_BIT`
  expressions, and standard integer-limit macros rather than suppressed; the
  public headers, generated kernel, examples, tests, and benchmarks all use the
  named values.
- `tools/clang_tidy.py` compiles one deliberately flagged probe for each of the
  40 enabled checks, including the checks that currently have no production
  finding, and removes the probes afterward.

The enabled checks were fixed rather than suppressed:

- `avoid-do-while` drove the C++ `CHECK`/`CHECK_STATUS` macros to immediately
  invoked lambdas and the two supervisor retry loops to `for (;;)` with an
  explicit `EINTR` break.
- `special-member-functions`, `owning-memory`, `pro-type-member-init`,
  `init-variables`, `use-default-member-init`, and `prefer-member-initializer`
  drove explicit deleted moves, defaulted destructors, zero-initialized locals,
  and member-initializer lists.
- `avoid-const-or-ref-data-members`, `missing-std-forward`, and
  `rvalue-reference-param-not-moved` drove worker and channel state to pointer
  members. The callback-boundary forwarding references are intentionally passed
  through and invoked as lvalues to match the public lvalue-invocability checks
  (and keep `send_with` stable), so the affected sites carry line-local
  reasons.
- `pro-bounds-constant-array-index` uses `.at()` where the bounds are dynamic;
  the two CRC table indexes are provably masked and keep `operator[]` with a
  line-local reason because `.at()` would make a `noexcept` function potentially
  throwing.
- `pro-type-const-cast`, `pro-type-reinterpret-cast`, and
  `pro-type-cstyle-cast` drove `const_cast` removal, byte views through
  `reinterpret_cast` where the representation is intentional, and `void*`-free
  `static_cast` chains elsewhere.
- `pro-type-static-cast-downcast`, `pro-type-union-access`, `slicing`,
  `virtual-class-destructor`, `explicit-virtual-functions`, and
  `c-copy-assignment-signature` had no production finding and are covered by
  their probes.

The remaining line-local exceptions are fixed-ABI or C11 constraints:

- The shared C headers keep `cppcoreguidelines-macro-to-enum` and
  `cppcoreguidelines-macro-usage` NOLINTs on public constants that downstream C
  code may use in `#if`; a C enum constant is `int` and cannot preserve the
  unsigned type. The same headers keep
  `cppcoreguidelines-pro-type-cstyle-cast` NOLINTs where the file must remain
  valid C11, and the C ABI allocator/deallocator sites keep
  `cppcoreguidelines-no-malloc` and `cppcoreguidelines-owning-memory` reasons
  because C11 has no RAII.
- `_POSIX_C_SOURCE` and `_DARWIN_C_SOURCE` keep
  `cppcoreguidelines-macro-usage` reasons because feature-test macros must
  precede the headers they select.
- The benchmark's `FILE*` owners use a local zero-overhead `gsl::owner` marker
  because the support library is not a dependency; the `artifact_writer`
  destructor now closes a stream that `finish()` did not consume. The C++
  `live_count` owner is a `std::unique_ptr`, while messages retain a
  non-owning raw pointer and the manual outstanding-message count.
- The supervisor's signal flag is a function-local static exposed by
  `supervisor_interrupted()` rather than a mutable namespace-scope global.

### Dead stores, padding, and enum size

`clang-analyzer-deadcode.DeadStores`,
`clang-analyzer-optin.performance.Padding`, and `performance-enum-size` are
enabled. The generated kernel explicitly discards its unused CAS results rather
than suppressing those stores, so no generated dead-store exception remains.

Public ABI enums (`mpmc_kernel_status`, `mpmc_shm_status`, `mpmc_shm_peers`,
`mpmc_shm_atomic_backend`, and the C++ `status`, `peers`, `atomic_backend`,
`flow`, `disposition`, and `drain_status`) carry line-local
`performance-enum-size` NOLINTs because their widths are part of the compiled
ABI. The two cache-line-isolated atomics in
`mpmc::shm::fluent::detail::state` carry a line-local
`clang-analyzer-optin.performance.Padding` NOLINT.

### hicpp and llvm families

The `hicpp` and `llvm` families are enabled in full.

- The complete-family measurement produced alias diagnostics for checks that
  were already enabled individually (`hicpp-use-nullptr`, `hicpp-vararg`,
  `hicpp-no-malloc`, `hicpp-avoid-c-arrays`, `hicpp-deprecated-headers`,
  `hicpp-use-auto`, `hicpp-invalid-access-moved`, and
  `hicpp-exception-baseclass`) plus `hicpp-named-parameter` findings, fixed by
  naming the affected parameters.
- Each alias is suppressed only at the same exact line as its canonical check,
  with both names in one `NOLINT`; there is no family-wide or file-wide
  disable.
- The `llvm` family added only `llvm-include-order` findings, fixed by sorting
  the first-party include blocks.
- Benchmark spin pauses use `_mm_pause()`/`__yield()` intrinsics with an
  `atomic_signal_fence` fallback, so they contain no inline assembly.
- The `hicpp-no-assembler` findings at the intentional inline-assembly atomics
  in `bindings/c/include/mpmc/detail/atomics.h` use 17 exact, reasoned
  `NOLINTNEXTLINE(hicpp-no-assembler)` exceptions, one per site on the x86-64,
  arm64 LSE, and arm64 baseline backends.
- The six fixed-slot 16-byte cell operations require the reviewed
  `cmpxchg16b`/`CASPAL`/`LDXP`/`STXP` sequences.
- The remaining eleven 64-bit scalar annotations cover the x86-64 `movq` load
  and its seq_cst `mfence`, the `lock cmpxchgq` CAS, the arm64 LSE `ldar` load
  and its seq_cst `dmb ish`, the `casal` CAS and its seq_cst `dmb ish`, and the
  arm64 baseline `ldar` load, `ldaxr`/`stlxr` CAS loop, and seq_cst `dmb ish`
  fences. Each uses an audited fixed instruction sequence, not the 16-byte cell
  ABI.
- The `mpmc_cas_u64` definitions on x86-64 and both arm64 backends carry a
  separate line-local `readability-non-const-parameter` annotation because the
  inline asm writes through the pointer, so the parameter cannot be `const`.
  The check remains enabled for all other code; there is no family-wide or
  file-wide exception.
- `tools/clang_tidy.py` runs an active probe for every check in both families
  (39 checks, 37 newly enabled).

### Signed bitwise

`hicpp-signed-bitwise` is enabled, and its findings were fixed rather than
excluded: shift counts and masks are explicitly unsigned at the reporting site,
and POSIX interfaces typed as `int` are converted at the call boundary (for
example `(int)((unsigned)operation | (unsigned)LOCK_NB)` for `flock`).

### Test and fixture findings

The child profile inherits the root profile unchanged; it does not disable a
check or a check family. Findings that belong to fixtures and CLI entry points
are handled at the reporting line:

- The C test harness routes diagnostic writes through
  `mpmc_test_require_write`, which aborts when the write fails; `CHECK` then
  increments the per-translation-unit failure counter and continues, so the
  test returns nonzero after reporting every failed condition. The C++ harness
  adds `std::abort()` after incrementing, so a failed C++ check stops at its
  first failed prerequisite.
- The benchmark printf-style `die` helpers carry a line-local
  `cert-dcl50-cpp` NOLINT because they intentionally mirror `printf`.
- The C++ exception-propagation fixture throws an `int` on purpose; that site
  carries a line-local
  `cert-err09-cpp`/`cert-err61-cpp`/`misc-throw-by-value-catch-by-reference`
  NOLINT naming the deliberate non-standard exception.
- C fixtures cast `pthread_t` containers explicitly when passing them to
  `free`; that is the explicit conversion
  `bugprone-multi-level-implicit-pointer-conversion` asks for.
- Fixed-grammar result files are parsed with `strtol`/`strtoul`/`strtod` and
  end-pointer plus range checks instead of `sscanf`.
- Direct diagnostic or artifact I/O calls that intentionally discard their
  result use an explicit `(void)` cast, the CERT ERR33-C acknowledgement.
- Generated kernel IR: `Mpmc/Codegen.lean` puts line-local
  `NOLINTNEXTLINE(misc-use-anonymous-namespace, modernize-use-trailing-return-type)`
  annotations before the two entry-point signatures and line-local
  `NOLINTNEXTLINE(bugprone-easily-swappable-parameters)` annotations before
  their packed parameter lines. The generated CAS operations construct `const`
  typed operand locals (`_expected`, `_desired`, `_success_order`,
  `_failure_order`) for the distinct wrapper types, so the hook call has no
  positional scalar pair to transpose and no CAS swappable-parameter
  suppression is needed. The generated body uses `queue`, `reg0`..`reg8`, one
  register declaration per line, and a `switch`-based state dispatch loop with
  no `goto`, satisfying the identifier-length, isolate-declaration, and
  avoid-goto checks and reducing cognitive complexity without changing slot
  order, atomic instructions, or memory orders. The four generated `casHint`
  stores whose result register is never read discard the result with an
  explicit `(void)` cast, and the two generated `loadCell` locals are `const`;
  neither needs a suppression. The annotations are outside the digested
  formatted body. `check_ci_guards.py kernel-diagnostics` first verifies the
  exact four generator-owned directive sites (lines 19, 22, 127, and 130),
  including each complete check set and reason, against an independent
  allowlist, so a bare, widened, moved, missing, or extra `NOLINT` fails before
  stripping. It then strips every `NOLINT` form from a temporary copy of
  `kernel.inc`, runs the C11 translation unit and a generated valid C++20
  consumer that includes the public header, parses every name in a grouped
  diagnostic, rejects any diagnostic outside `kernel.inc`, and requires exactly
  the two reviewed C diagnostics and the six reviewed C++ diagnostics, while
  both real translation units must exit cleanly; an unannotated future
  diagnostic, a moved line, an out-of-kernel diagnostic, or an over-broad
  suppression fails. The ABI `static_assert`s and
  `bindings/c/tests/test_layout.c` still pin the fixed cell, slot, and queue
  sizes, so the rendered-text digest change does not change the layout or the
  live-channel compatibility digest.
- The child profile does not disable thread-safety checks. The shm lifecycle
  stress test reads its iteration count from the environment before forking its
  attachers, and its descriptor census scans a private `DIR` stream with no peer
  thread; the large-compare smoke setup reads `TEST_TMPDIR` before any worker or
  supervisor process. Those sites carry line-local `concurrency-mt-unsafe`
  NOLINT comments stating that ordering. Fatal benchmark and test paths use
  `_Exit` rather than `exit`, which is not thread-safe while peer threads are
  running.

Newer clang-tidy releases also register the taint checks
(`clang-analyzer-optin.taint.TaintedAlloc` and `TaintedDiv`),
`misc-use-internal-linkage`, and
`bugprone-unchecked-string-to-number-conversion`; those names do not exist on
the pinned LLVM 18, so neither config lists them and the sources carry no
annotations for them.

The argv-driven fixture allocations and benchmark report divisions keep their
explicit overflow/bounds checks, the exported `bindings/c/src/mpmc.c`
declarations stay as written, and the fixed-grammar result parser converts with
`strto*` and end-pointer plus range checks. A pin bump that starts reporting any
of those checks must review the sites and add a reasoned, tracked suppression
only where the finding is a true fixed-ABI exception.

## Language gates

### Lean gate

The Lean gate runs `lake --wfail build`, `lake --wfail lint --builtin-lint`,
and `lean -DwarningAsError=true`.

- The lint target list includes the `CheckAxioms` script library
  (`scripts/CheckAxioms.lean`), so the built-in lint policy covers every Lean
  source, while axiom inspection stays a separate
  `lake env lean scripts/CheckAxioms.lean` command.
- `lake exe mpmc-lean-tests` runs the executable model checks for the kernel
  interpreter, C renderer, differential trace model, queue model, and layout
  arithmetic. See [coverage](coverage.md) for the in-scope definitions and
  proof-only exclusions.
- CI also temporarily appends an unused-variable declaration to the script,
  requires the built-in lint target to fail with that diagnostic, and restores
  the source.
- File-wide `set_option linter.* false` disables were removed.
- Public binder names that named callers use are kept by private `_`-named
  implementations and thin public wrappers (for example `popStage`,
  `OutcomeRegs`, and `AlignThread`), so no declaration-local unused-variable
  suppression is needed.

### Rust lanes

The Rust jobs install the pinned toolchain with `--profile minimal`, then add
the `rustfmt` and `clippy` components in that same toolchain step, before any
formatter or linter step runs on a cold runner.

- The jobs run `cargo fmt`, Clippy, and rustdoc with `-D warnings` for
  `bindings/rust`, the `examples/rust` manifest, and both comparator crates:
  `bench/comparators/iceoryx2` (standalone comparator) and
  `bench/large_compare/iceoryx2` (large-object comparator adapter).
- The binding crate and both comparator crates run Cargo tests; the examples
  run as Bazel tests and are linted with Cargo.
- The standalone comparator has no runtime tests, so its `cargo test` only
  builds the binary; the macOS job compiles the comparator's QoS placement
  path, which the Linux lane skips.
- The comparator crates pin `iceoryx2` 0.11.0, which requires Rust 1.89, so
  their commands run on the pinned 1.89.0 lanes only.
- The examples manifest declares 1.74 and Bazel builds it with the pinned 1.74
  toolchain.

```sh
cargo fmt --manifest-path examples/rust/Cargo.toml -- --check
cargo clippy --manifest-path examples/rust/Cargo.toml --all-targets --locked \
  -- -D warnings -D clippy::all -D clippy::pedantic -D clippy::cargo
RUSTDOCFLAGS="-D warnings" cargo doc \
  --manifest-path examples/rust/Cargo.toml --no-deps --locked
cargo fmt --manifest-path bench/comparators/iceoryx2/Cargo.toml -- --check
cargo clippy --manifest-path bench/comparators/iceoryx2/Cargo.toml \
  --all-targets --locked -- -D warnings -D clippy::all -D clippy::pedantic -D clippy::cargo
RUSTDOCFLAGS="-D warnings" cargo doc \
  --manifest-path bench/comparators/iceoryx2/Cargo.toml --no-deps --locked
cargo test --manifest-path bench/comparators/iceoryx2/Cargo.toml \
  --all-targets --locked
RUSTDOCFLAGS="-D warnings" cargo doc \
  --manifest-path bench/large_compare/iceoryx2/Cargo.toml --no-deps --locked
```

Every Rust crate and target enables the complete `clippy::all`,
`clippy::pedantic`, and `clippy::cargo` groups through its `Cargo.toml`
`[lints.clippy]` table, and every command above repeats the groups with
`-D warnings`.

- `clippy::restriction` remains an explicit exclusion, not a crate-level
  subset. No crate-level subset of a group remains.
- The remaining allowances are exact and single-lint: `needless_pass_by_value`
  on `Channel::connect` preserves its documented by-value contract, `dead_code`
  covers two ABI-mirror constants that the safe mapping intentionally folds
  into a wildcard, and `multiple_crate_versions` remains enabled for every
  crate.
- The `multiple_crate_versions` lint's only configuration is the root
  `clippy.toml` `allowed-duplicate-crates` list, which names exactly
  `embedded-io`, `shlex`, `syn`, `windows-link`, `windows-sys`, and `winnow`:
  those duplicate versions are below the pinned `iceoryx2` 0.11.0 dependency
  and cannot be deduplicated without changing the baseline. Every other
  duplicate crate name still fails Clippy.
- The conversion allowances cover reachable values whose inputs are bounded by
  construction, except the comparator reporting casts, which accept precision
  loss above 2^53 rather than panic after a completed run; benchmark-only
  inline_always allowances keep the measured codegen stable.

### C# lanes

The C# test project documents every public fixture and test method, so
`GenerateDocumentationFile` keeps IDE0005 active; no `NoWarn` suppression is
used. The C# examples sit at the project root and use the project root
namespace `Mpmc.Lean.Examples` with distinct entry-point type names, so IDE0130
holds without a directory-wide folder-matching override.

The negative fixture is restored and checked separately with
`dotnet format whitespace ... --verify-no-changes --no-restore` before the
negative cases build it, so its negative-case code is still formatted.

The C# solution `bindings/csharp/Mpmc.Lean.slnx` includes
`bench/csharp/Mpmc.Lean.Benchmarks.csproj`,
`examples/csharp/Mpmc.Lean.Examples.csproj`, and the `Mpmc.Lean.Package`
packaging project, so the existing C# build and `dotnet format` commands cover
the benchmark project, the C# examples, and the packaging project.

The negative fixture project is the deliberate exception: its positive-control
`#else` branch is required to compile without a negative define, while its
negative `#if` cases are expected to fail. It is excluded from the solution;
`tools/test_csharp_negative.sh` first builds the positive control with
analyzers enabled and then builds once per negative case.

The fixture keeps `EnableNETAnalyzers` and `EnforceCodeStyleInBuild` at their
inherited enabled defaults for every build, including the three intentionally
uncompilable negative cases. The positive-control build, the solution build,
the static probes, and the CodeQL positive-control extraction therefore all use
the same `latest-all` warnings-as-errors profile.

- Each negative branch is written so its only diagnostic is the expected CS
  code inside the preprocessor region the case script asserts on; a project- or
  invocation-level analyzer switch would fail the positive control, the
  negative-case diagnostic check, or the static policy probe.
- `tools/test_csharp_static.sh` probes the effective values in Debug and
  Release, rejects a fixture that declares either property at all, and rejects
  a negative case invocation that passes an analyzer override.
- The same script loads the solution's `dotnet format` workspace at diagnostic
  verbosity with `MpmcCSharpTesting=true` so the test project's project
  reference resolves to the single loaded project; it fails on any
  workspace-load warning and asserts that all seven solution projects and 53
  documents were analyzed.
- A seeded temporary project that imports the real policy must fail with
  CA1031 and IDE0005, proving that analyzer and IDE enforcement are on. No
  analyzer exception remains for the negative fixture.

## Structured and embedded inputs

`quality.sh` runs these exact commands for the inputs that do not fit a single
file suffix:

```sh
shellcheck -x "${shell_files[@]}"
shfmt -d -i 2 -ci "${shell_files[@]}"
python3 tools/check_yaml_shell.py --selftest
python3 tools/check_yaml_shell.py
yamllint -f parsable "${yaml_files[@]}"
gersemi --check --diff --safe "${cmake_files[@]}"
python3 tools/check_embedded_python.py
python3 tools/check_analyzer_set.py --selftest
python3 tools/check_analyzer_set.py
python3 tools/check_config.py
```

### Extracted shell from workflows

`tools/check_yaml_shell.py` extracts every `run:` scalar from the tracked
workflows and composite actions, masks GitHub `${{ ... }}` expressions, and
runs the same ShellCheck and shfmt commands over the extracted script in a
temporary directory.

- actionlint checks workflow steps but cannot parse composite actions, and shfmt
  does not inspect either kind of inline script, so this lane closes both gaps.
- It fails closed on a step or `defaults.run` shell that is not bash and on a
  `run:` script that is only expressions, so masking cannot turn a fully
  dynamic script into an unchecked placeholder.
- Its self-test exercises extraction, default shells, expression masking, fully
  dynamic rejection, and shell-policy rejection without invoking either tool.

### Analyzer manifest binding

`tools/quality/analyzer-set.toml` is the closed analyzer manifest described
above; `tools/check_analyzer_set.py` validates it and then maps every tracked
path from the same fail-closed `git ls-files` inventory to exactly one manifest
language.

- A path with no language, a duplicate selector, an empty tool list, an unknown
  tool, or an unreasoned exclusion fails the gate.
- The configured CodeQL matrix must equal the approved exact set `actions`,
  `c-cpp`, `csharp`, and `python`; a missing, duplicate, or extra cell fails.
- The checker also reads the commands that `tools/quality.sh` actually runs,
  not only its `required=(...)` block: every required tool must keep its
  executable lane, including both `ruff check` and `ruff format` and both
  `taplo fmt` and `taplo lint`, and every one of those lanes must be bound to a
  manifest class. A blocking lane cannot be excluded.
- The checker scripts that `tools/quality.sh` invokes are parsed separately:
  `check_embedded_python`, `check_config`, and `check_docs` must each actually
  run and be bound, while an unknown script lane fails closed.
- Adding a lane without a manifest binding, removing a required invocation, or
  changing the CodeQL matrix fails the gate.

### File inventories

- `shell_files` contains every tracked `*.sh`/`*.bash` file and every non-`.sh`
  tracked file whose first line is `# shellcheck shell=`.
- `yaml_files` contains every tracked `*.yml`/`*.yaml` file, the `.yamllint`,
  `.clang-format`, and `.clang-tidy` basenames at any depth, and the exact path
  `cmake/.gersemirc`; yamllint parses the latter four as YAML configurations,
  while clang-format, clang-tidy, and gersemi validate their own semantics in
  the C/C++ and CMake lanes.
- `cmake_files` contains every tracked `CMakeLists.txt`, `CMakeLists.txt.in`,
  `*.cmake`, and `*.cmake.in` file.
- `cmake/.gersemirc` sets the 2-space indentation and 100-column line length
  that keep the install templates aligned with the bytes the installer renders.

### Embedded Python

`tools/check_embedded_python.py` extracts `PY` heredocs, inline `- run:` list
items, and single-line `python3 -c` arguments from those shell inputs, the
`run:` blocks of `.github/workflows/*.yml`, and the `run:` steps of tracked
composite actions under `.github/actions/**/action.yml` or `action.yaml`.

- A step that sets a quoted or unquoted `shell: python` or `shell: python3` key
  is linted as a Python body rather than as shell.
- Quoted `jobs:` and `steps:` keys and quoted inline `run:` scalars are
  supported: quoted scalars are decoded with YAML's single-quote doubling and
  double-quote escape rules, and malformed or adjacent quoting fails closed
  instead of producing an empty body.
- Each body is parsed with the CPython 3.11 grammar and lints it with the
  repository `pyproject.toml` Ruff configuration through standard input.
  Embedded fragments therefore use `select = ["ALL"]`, the same 88-column
  limit and Python 3.11 target as a tracked `.py` file. Every Ruff diagnostic
  is reported at its host line.
- The three synthetic-module rules `CPY001`, `D100`, and `INP001` describe the
  enclosing shell, workflow, or action rather than the fragment, because the
  host owns the SPDX header, the module docstring, and the importable package
  placement. The seven fragments that emit one or more of those rules carry an
  exact first-line `# noqa: <codes> - <reason>` comment naming only the codes
  that fragment actually emits; the two shebang fragments carry the same exact
  comment immediately after the shebang so the shebang stays first.
- There is no per-fragment, per-path, per-line, or digest suppression table: a
  new fragment or code without the exact comment fails the gate, and any other
  rule applies unchanged. A snippet that cannot satisfy another rule because of
  its embedding form carries an exact line-local `# noqa: <code> - <reason>`
  comment.
- Ruff diagnostics and syntax errors use one per-kind host-line mapping: a
  heredoc reports its body line, a `python3 -c` argument and a
  `shell: python` block report their own source line.
- Ruff's formatter and mypy are not applied to these fragments: the formatter
  would rewrite the enclosing shell/workflow layout as if it were Python, and
  mypy cannot resolve names the host shell supplies. Tracked `.py` files remain
  covered by Ruff lint, Ruff format, and mypy strict.
- The tool never executes a snippet.

### Config parsing

`tools/check_config.py` parses every tracked JSON, JSONC, TOML, and MSBuild XML
file and applies the targeted checks listed in the table. TOML uses `tomllib`;
no TOML schema is loaded.

XML root-element checks are not a general schema, but the targeted MSBuild
validators do more than check roots: `.csproj` files must name a
`Microsoft.NET.Sdk` family, the reviewed target framework, valid output and
packability values, and versioned references; `Directory.Build.props` must
declare the reviewed policy in every declaration, with no later contradictory
override; `.slnx` project paths must be unique `.csproj` paths; and
`NuGet.config` must keep cleared and explicit package and audit sources. Other
element names and attributes remain unconstrained.

## Generated files and fail-closed guards

The CI Lean job regenerates the kernel include and trace vectors, then runs:

```sh
python3 tools/check_ci_guards.py generated
```

- The guard compares the exact generator-owned set -- `kernel.inc` plus
  `kernel_trace.txt`, `kernel_trace_exhaust.txt`, and
  `kernel_trace_fuzz_1.txt` through `kernel_trace_fuzz_6.txt` -- with
  `git ls-files -z` as a separate command.
- A missing trace, an unexpected extra entry, or a failed listing fails instead
  of becoming an empty match.
- It then captures `git status --porcelain` for those exact paths into its own
  command before testing whether the output is empty, so a failed `git status`
  cannot pass as a clean substitution.

The C/C++ CI cells run the atomic audit through the same tool:

```sh
python3 tools/check_ci_guards.py atomics --cc "$CC" --root "$PWD" --cflags ""
```

- `tools/check_shm_atomics.sh` distinguishes a pattern that is legitimately
  absent from a search that failed: every `grep` decision goes through a helper
  that treats exit 1 as "not found" and exit 2 or worse as a fatal audit error.
- The arm64 feature probe captures the compiler's macro output and exit status
  before searching it, so a compiler failure cannot look like a baseline ARM
  build.
- Exit 77 remains for a local host without a disassembler or architecture
  support, but the CI wrapper treats 77 as a failure because the required
  hosted runners are supported.

The C/C++ cells also run the generated-kernel suppression audit after
`tools/clang_tidy.py`:

```sh
python3 tools/check_ci_guards.py kernel-diagnostics \
  --clang-tidy clang-tidy-18 --root "$PWD"
```

It requires the real include tree to be clean and the unsuppressed copy to
report exactly the two reviewed C diagnostics and six reviewed C++
diagnostics. Both policies, the suppression stripper, and the diagnostic parser
have offline self-tests in `tools/check_ci_guards.py --selftest`; no compiler
or repository mutation is needed.

## Dependency and licence audits

`tools/quality.sh` runs the dependency-advisory and licensing gates before the
formatting and language checks.

### Rust advisory gate

`cargo-audit` is pinned to `0.23.0`. `tools/quality/install_tools.sh`
downloads the release asset for Linux x86_64, Linux arm64, or macOS arm64,
verifies its SHA-256, installs it as `cargo-audit`, and asserts
`cargo-audit --version` is exactly `cargo-audit 0.23.0`.

The gate enumerates every tracked `Cargo.lock` from `git ls-files`; the four
required lockfiles are `bindings/rust/Cargo.lock`, `examples/rust/Cargo.lock`,
`bench/large_compare/iceoryx2/Cargo.lock`, and
`bench/comparators/iceoryx2/Cargo.lock`. A missing required lockfile fails the
gate; any additional tracked `Cargo.lock` is audited as well. Each file is
audited with:

```sh
cargo-audit audit --file <lockfile> --deny warnings
```

- `--deny warnings` makes RustSec warnings, unmaintained/unsound advisories,
  and yanked crates fail as well as vulnerabilities.
- `cargo-audit 0.23.0` has no `--locked` option and audits the lockfile
  directly instead of resolving it; `quality.sh` records a SHA-256 digest of
  all audited lockfiles before and after the loop and fails if the audit
  changed any of them, which is the same no-rewrite guarantee a Cargo
  `--locked` invocation gives.
- The RustSec advisory database is fetched at run time, so this required gate
  needs outbound network access; it does not need a Rust compiler.

### npm advisory gate

`npm audit` runs against the committed quality-tooling lockfile from
`tools/quality` with:

```sh
npm audit --audit-level=low --package-lock-only --ignore-scripts --no-fund
```

- `--package-lock-only` audits the committed lock instead of an installed
  `node_modules` tree, so a stale or locally modified install cannot hide a
  finding.
- `--audit-level=low` makes every severity fail.
- `tools/quality.sh` digests `tools/quality/package-lock.json` before and after
  the audit and fails if it changed.
- A registry, lockfile, or parse error fails the gate, and `quality.sh`
  includes a malformed-lock probe that must fail.

`tools/quality/package.json` pins `katex` to `0.18.2` with an npm `overrides`
entry. `0.18.2` is the first release that fixes `GHSA-238p-pmpm-9mq7` (KaTeX
prototype pollution, low); the unmodified `micromark-extension-math@3.1.0`
dependency range still resolves to the vulnerable 0.16.x line.

The override is the smallest fixed version and leaves the direct
`markdownlint-cli2` and Prettier pins, the low audit threshold, and the
no-allowlist policy unchanged. `markdownlint` imports only the syntax extension
from `micromark-extension-math`, not the KaTeX-backed HTML renderer, so the
override is a reviewed transitive update rather than a runtime dependency
change. Regenerate the lock after changing the override:

```sh
npm install --package-lock-only --ignore-scripts
```

### Python advisory gate

`pip-audit` is pinned to `2.10.1` in `tools/quality/requirements.in`; its
complete transitive set is hash-locked in `tools/quality/requirements.txt`.
`tools/quality/install_tools.sh` installs the lock with `--require-hashes` and
asserts `pip-audit --version` is exactly `pip-audit 2.10.1`; `quality.sh`
repeats the assertion before running the gate:

```sh
pip-audit --require-hashes --disable-pip --strict --progress-spinner off \
  -r tools/quality/requirements.txt
```

`--require-hashes` makes the complete pinned set self-contained, `--disable-pip`
keeps pip's resolver out of the audit, and `--strict` turns a dependency
collection failure into a gate failure instead of a partial audit. A PyPI
advisory-data error, a malformed requirements file, or an advisory fails the
gate. `quality.sh` digests `tools/quality/requirements.txt` before and after the
audit and includes a malformed-requirements probe that must fail.

### NuGet audit

`bindings/csharp/NuGet.config` pins `nuget.org` as both the package source and
the explicit `<auditSources>` entry. `bindings/csharp/Directory.Build.props`
enables `NuGetAudit`, sets `NuGetAuditMode=all`, uses `NuGetAuditLevel=low`, and
appends `NU1900` (audit-source failure), `NU1901` through `NU1904` (the four
vulnerability severities), and `NU1905` (an audit source returned no
vulnerability data) to `WarningsAsErrors`.

A package source without vulnerability data therefore cannot silently disable
the audit, and the C# build and quality paths restore the solution before
formatting, the negative fixture, and packaging.

`tools/package_smoke.sh` restores the isolated package consumer against the
local packed feed with the same explicit `nuget.org` audit source and audit
settings, so the smoke's restore is audited even though its package source is
not. The smoke also builds a local fixture package whose id and version match a
known advisory (`Newtonsoft.Json` 12.0.1), proves that restore fails with
`NU1903` and the advisory URL, and proves that a probe pointed at a nonexistent
audit source fails with `NU1905`. The negative fixture also rejects a mixed
build in which an expected compiler diagnostic is accompanied by any NuGet,
MSBuild, warning, or non-`CS` diagnostic.

### REUSE licensing

`reuse` is pinned to `6.3.0` in `tools/quality/requirements.in` and
`tools/quality/requirements.txt` is hash-locked. `quality.sh` runs:

```sh
reuse lint
```

Every tracked file must carry copyright and `CPAL-1.0` information, either
inline (the normal case) or through `REUSE.toml`/`.license` metadata. The
`LICENSES/CPAL-1.0.txt` text is tracked.

Generated output (`Cargo.lock`, `MODULE.bazel.lock`, `lake-manifest.json`, the
uv and npm lockfiles, and the generated kernel include and trace vectors) and
machine-read single-token files (`.bazelversion`, `lean-toolchain`) are the only
`REUSE.toml` annotations; JSON configuration uses per-file `.license` sidecars.
First-party source, documentation, and configuration files carry inline SPDX
headers rather than a blanket mapping.

## Coverage

The C/C++ static-analysis matrix runs on hosted Linux x86_64, native Linux
arm64, and macOS 15.

- The Linux lanes select Clang with
  `CC=/opt/llvm-${QUALITY_LLVM_VERSION}/bin/clang` and
  `CXX=/opt/llvm-${QUALITY_LLVM_VERSION}/bin/clang++` (18.1.8 today), with
  `CLANG_TIDY=clang-tidy-18`, so Bazel's compile actions never emit GCC-only
  flags such as `-fno-canonical-system-headers` that clang-tidy rejects.
- The compiler variables point at the real archive binaries because the archive
  discovers its resource-directory headers relative to the executable path; the
  `/usr/local/bin/clang-18` symlink cannot find `stddef.h`. `clang-tidy-18`
  stays the symlinked command name; only the compiler lanes need the archive
  path.
- The arm64 lane analyzes arm64-only translation units with their native Bazel
  actions and runs a second aquery pass with `--config=arm64-lse`, so the
  `-march=armv8.1-a+lse` compile actions are analyzed as well; a
  config-resolution failure on that host is fatal instead of silently skipping
  the LSE profile.
- The x86_64 lane still parses the arm64-only
  `bindings/c/tests/test_lse_gate.c` through the explicit
  `MPMC_TEST_LSE_UNAVAILABLE` profile.
- The macOS lane uses Apple Clang for Bazel compile actions and the Homebrew
  LLVM 18 `clang-tidy`, so `__APPLE__` branches are analyzed with the native
  SDK.

Compiler and architecture branches remain covered by the existing C/C++
matrix; clang-tidy does not prove concurrency or memory-ordering properties.
clang-tidy analyzes the Bazel `-c opt` configuration, so production `NDEBUG`
and optimized preprocessor paths are checked. The strict-warning and sanitizer
configurations remain covered by their own build jobs, not by clang-tidy.

The root and child configs are validated with the selected clang-tidy binary in
CI; the profile is pinned to LLVM/clang-tidy 18, and a pin bump may introduce
new checks that need review.

`bindings/c` and `bindings/cpp` are header-only at the public surface:
`bindings/c/include/mpmc.h` and the C++ wrappers are analyzed directly as
explicit root-profile translation units instead of only through test,
benchmark, and example translation units. `mpmc.h` is parsed as a C11 header
and again as a C++17 header; `shm.hpp` is parsed as C++17 and `shm_fluent.hpp`
as C++20. The header-only profiles and the installed consumers that include
them pass `-mcx16` on x86-64 and omit it on arm64.

The script covers Bazel compile actions plus explicit profiles for the
installed consumers, the standalone comparison benchmarks, the arm64-only C
test parsed through its explicit C11 profile, the five CBMC harnesses, the
historical comparison, and those public headers.

- The CBMC harnesses use CBMC's nondeterministic input model, so their
  uninitialized-input reads carry line-local NOLINTs and
  `tools/verify_cbmc.sh` remains the semantic gate.
- The historical `bench/compare.cpp` is analyzed through the clearly marked,
  un-linkable analysis-only stub in `bench/reference/`, which refuses to
  compile without the analysis-only macro and is not part of the benchmark
  build or its documented compile line.
- The C/C++ build matrix in `ci.yml` passes
  `--define=mpmc_strict_warnings=1`, so repository builds treat the selected
  warnings as errors without exporting `-Werror` to downstream Bazel
  consumers.

## CodeQL

CodeQL runs on every branch push, on pull requests targeting `main`, weekly on
a schedule, and on manual dispatch. Its language matrix covers `c-cpp` (manual
Bazel extraction), `csharp` (manual solution build), `python` (no build), and
`actions` (no build). CodeQL has no Rust analyzer; Rust is gated by rustfmt,
Clippy, rustdoc, and cargo-audit instead. The analyze matrix runs on
`ubuntu-24.04-arm` with the pinned CodeQL 2.27.7 native linux-arm64 bundle, so
the C/C++ extraction sees the arm64-only targets natively.

### C/C++ extraction

The C/C++ extraction build covers `//bindings/c/...`, `//bindings/cpp/...`,
`//examples/c/...`, `//examples/cpp/...`, `//tests/consumer/...`, and
`//bench/...`, plus the two `manual` targets that the wildcard omits:
`//bench:shm_fluent_bench` and `//bench:compare`.

`//bench:compare` is a library target, not a binary: it defines
`MPMC_REFERENCE_ANALYSIS_ONLY` and compiles `bench/compare.cpp` against the
un-linkable analysis-only stub so CodeQL sees the file without producing a
runnable program that could be mistaken for comparison evidence.

The analyze job exports the same Bazel `CC`/`CXX` values to the extraction
build and the inventory step, so the checked actions use the compiler
configuration CodeQL traced.

The C/C++ cell writes `--execution_log_json_file` from the extraction build,
then runs `tools/check_codeql_alerts.py --inventory --execution-log ...
--execution-root ...`.

- That checker requires each tracked first-party C/C++ file to be a source
  input or an actually included header in an executed `CppCompile` action: it
  rejects cached and failed actions, reads the compiler depfile for each
  action, and resolves Bazel virtual-include symlinks to the workspace source
  they represent.
- A target-only `deps()` count and a declared `aquery` input are not extraction
  evidence; the `aquery` input path remains only as the local fallback when no
  execution log is supplied.
- The only exclusions are the five CBMC harnesses, which are CBMC proof inputs
  rather than Bazel compile actions.
- On the native arm64 runner, `//bindings/c/...` compiles the arm64-only
  `//bindings/c/tests:lse_gate` target, so the execution log contains the
  `bindings/c/tests/test_lse_gate.c` compile action and the inventory requires
  it like every other tracked source.
- The checker's self-test removes that compile action from a synthetic
  execution log and requires the inventory to fail, so the source cannot
  silently drop out of extraction again.

### C# extraction

C# extraction builds `bindings/csharp/Mpmc.Lean.slnx` with .NET 11 and
`UseSharedCompilation=false`; the solution includes `Mpmc.Lean.Package`, while
`Mpmc.Lean.NegativeFixture` has a positive-control `#else` branch that must
compile without a negative define, while its negative `#if` cases are expected
to fail; it is excluded from the solution and is exercised by
`tools/test_csharp_negative.sh`.

The CodeQL C# cell then compiles that fixture project separately with
`--no-incremental /p:UseSharedCompilation=false` so the default `#else`
positive-control branch is extracted as well; the fixture has no property that
disables analyzers or code style. Its negative `#if` cases remain expected
failures under their defines. The fixture publishes no package and is never
part of the release solution.

### Provenance and aggregate gate

The `CodeQL open alerts` job uses `if: always() && !cancelled()`, so a failed
or skipped analysis cell cannot leave the required check skipped. It fails
explicitly unless `needs.analyze.result` is `success`.

Each matrix analysis job records a provenance artifact after the `Analyze`
step:

- The checker uses the action's `sarif-id` output, requires the upload's
  `processing_status` to be `complete` with no errors, and requires exactly one
  analysis filtered by that SARIF id.
- The record must match the independently expected analysis key
  `.github/workflows/codeql.yml:analyze`, category `/language:<language>`, the
  exact ref and commit, tool `CodeQL`, CLI `2.27.7`, zero results, and a
  positive rule count, and it stores that tool and CLI version alongside a
  non-empty SARIF upload id.
- The artifact name includes the workflow attempt and language, and the
  aggregate job downloads only the `codeql-provenance-<attempt>-*` artifacts
  for its own run.

The aggregate gate requires exactly one provenance document per expected
language (`c-cpp`, `csharp`, `python`, and `actions`) and rejects missing,
duplicate, extra, or stale documents.

- It validates every document's run id, attempt, ref, commit, workflow, key,
  category, tool, CLI version, and non-empty SARIF id against the gate's own
  workflow identity, then re-queries each recorded SARIF upload and its
  filtered analysis before querying open alerts.
- There is no newest-record selection: an older upload for the same commit or a
  newer upload for another commit cannot satisfy the gate.
- Every open CodeQL alert at the ref fails, including one whose most recent
  instance has moved to a later commit.
- A missing, failed, displaced, or unprepared upload, a malformed or unusable
  API response, or any open alert fails the gate.
- The ref is `refs/pull/<number>/merge` and the merge commit for a pull
  request, the branch ref and head commit for a push or dispatch, and the
  default branch for the scheduled run.

The provenance artifact is the durable record the release workflow reads. Its
name includes the workflow attempt and language; the aggregate job downloads
only `codeql-provenance-<attempt>-*` from its own run, and the release workflow
downloads only the artifacts named for the selected run's attempt. The
artifacts use 30-day retention. If they are missing, expired, duplicated, or
unreadable, the release fails closed and never falls back to API-only
attribution or another attempt.

### Release gate

The release gate requires exactly one completed successful push run for each of
the four workflows on `main` for the tagged commit and records the CodeQL run
id and attempt. It downloads the provenance artifacts named
`codeql-provenance-<attempt>-<language>` for that exact run and requires exactly
one unexpired artifact per expected language.

The Actions artifact API lists artifacts per workflow run and has no
attempt-scoped listing endpoint, so the attempt-scoped names and the exact
four-name set bind the download to the selected attempt; a missing, duplicate,
expired, or unexpected name fails and there is no fallback to another attempt.

`tools/check_codeql_alerts.py --release --provenance-dir ...` then verifies the
recorded run attempt through the Actions API (`head_branch` `main`, exact
`head_sha`, event `push`, workflow `codeql.yml`, status completed, conclusion
success), and requires exactly one completed successful
`Analyze <language>` job per expected language, rejecting any other `Analyze`
job.

It requires exactly one provenance document per expected language and rejects
missing, duplicate, extra, or stale documents. Every document must name the
selected run id and attempt, the exact ref and commit, workflow `codeql.yml`,
key `.github/workflows/codeql.yml:analyze`, category `/language:<language>`,
tool `CodeQL`, CLI `2.27.7`, and a non-empty SARIF upload id.

For each document the checker re-queries that exact SARIF upload:

- processing must be complete with no errors;
- exactly one analysis must carry the recorded SARIF id;
- that analysis must have the expected category, key, ref, commit, tool, CLI
  version, zero results, a positive rule count, no error, and a creation time
  inside the attempt's `run_started_at`..`updated_at` window.

It also examines the ref's analyses inside that window and rejects a
same-category analysis whose SARIF id is missing or differs from the recorded
document, so a lookalike analysis at the same ref, commit, category, and time
cannot substitute for the attempt's upload. A duplicate analysis for the
recorded SARIF upload fails closed.

Finally it requires zero open alerts at `refs/heads/main`. A missing or failed
run, a failed API call, unusable JSON, a missing or expired provenance
artifact, or a substitute SARIF id fails closed.

Re-dispatching an older tag is still not a snapshot release: the original runs
and the selected attempt's unexpired provenance artifacts must remain retained,
and the open-alert query is against the current `refs/heads/main`, so a later
alert on `main` can block a tag whose own analysis was clean. Release a new
patch from current `main` instead of moving the tag.

## Pinning and compatibility lanes

Release tools are pinned to an exact version and verified against a SHA-256:
ShellCheck, shfmt, actionlint, zizmor, buildifier, Lychee, typos, Taplo,
editorconfig-checker, and cargo-audit. The installer has pinned Linux x86_64,
Linux arm64, and macOS arm64 assets for every one of them.

Python tools (gersemi, mypy, pip-audit, REUSE, Ruff, yamllint) and their
transitive dependencies are locked in `tools/quality/requirements.txt` and
installed with `--require-hashes`; the universal lock covers the CPython
3.11--3.14 wheels used by the supported hosts, and `pip-audit --version` is
asserted exactly. Markdown tooling uses a committed `package-lock.json` and
`npm ci`, with `katex` overridden to `0.18.2`; the same lock is audited with
`npm audit --package-lock-only`. Actions pins Node `24.23.0`.

`clang-format` is 18.1.8 on every host. The Linux lanes download the
architecture's 18.1.8 wheel, verify the reviewed SHA-256 value before
installing it, and check its `--version`; the macOS lane uses the Homebrew
`llvm@18` binary, which is also 18.1.8, and checks its `--version` too.

Bazelisk 1.31.0 and Bazel 9.3.3 are pinned exactly; the Bazelisk composite
action requires the caller to set `BAZELISK_VERSION`, installs that release,
and verifies the installed binary's recorded module version so an unset or
mistyped pin fails instead of falling back to `@v`.

- The action pins `setup-go` to the exact `1.27.3` runtime that Bazelisk
  1.31.0's `go.mod` requires and asserts the `go version` output before
  installing; the release workflow uses the same exact Go pin, module-version
  assertion, and bounded retry.
- Module downloads and checksum-database lookups fail transiently, for example
  when `sum.golang.org` returns `stream error: stream ID 1; INTERNAL_ERROR`, so
  both install paths retry the same exact pinned `go install` up to three times
  with a short doubling delay; they still fail when every attempt fails, and
  checksum verification stays enabled on every attempt.
- The action exposes both `bazelisk` and a `bazel` symlink, and the CodeQL
  C/C++ cell invokes the installed `bazelisk` executable for the extraction
  build and compile-action inventory.

The CodeQL action is pinned by commit
`536ab0cf61cdc964bbc218ac93b5274e7c297b2c`, which is tag `v4.39.7`. At that
commit, `src/defaults.json` selects `codeql-bundle-v2.27.7` and CLI `2.27.7`.

A SHA pin alone is not sufficient: GitHub can use feature flags to select
another default bundle even when the action commit is fixed. The workflow
therefore passes `tools: linked` to force the shipped bundle and asserts the
init action's reported `codeql-version` equals `2.27.7`;
`tools/check_codeql_alerts.py` separately requires each accepted analysis to
report the same CLI version.

The .NET SDK is pinned to `11.0.100` by the root and `bindings/csharp`
`global.json` files with `rollForward: "disable"`. Every CI, macOS, and CodeQL
job that runs .NET asserts `dotnet --version` equals that exact SDK before any
restore or build; `setup-dotnet` is not the only guarantee. The Rust lanes whose
required-check names remain `... stable` install the exact `1.89.0` release
(the comparator crates require Rust 1.89 because `iceoryx2` 0.11.0 needs it)
and assert both `rustc --version` and `cargo --version`; the MSRV lane remains
exact `1.74.0`.

GCC, Python, Homebrew, and the macOS-runner packages are not reproducible
downloads. LLVM 18.1.8 for Linux x86_64 and arm64 is downloaded from the
official `llvmorg-18.1.8` release assets and the archive SHA-256 is verified
before extraction.

The x86_64 archive targets Ubuntu 18.04's ncurses5 ABI, so the lane also
installs a SHA-256-pinned `libtinfo5` compatibility package; that package
supplies the versioned `NCURSES_TINFO_5.0.19991023` symbols that Ubuntu 24.04's
`libtinfo.so.6` cannot replace.

`tools/quality/toolchains.env` records the exact version each toolchain step
expects, and `require_version` fails the step when the tool reports anything
else: LLVM `clang`/`clang++`/`clang-tidy` 18.1.8 and GCC 13.3.0 on Linux,
Python 3.12.3, Homebrew `llvm@18` 18.1.8, and Apple Clang 17.0.0 from the
`macos-15` runner image.

The apt-provided GCC/Python and Homebrew packages remain version-checked
compatibility lanes, not hash-verified artifacts: an apt or runner-image update
fails the job instead of silently changing the compiler. Python is pinned to
`3.12.3` with `setup-python` in every Quality matrix cell on Linux and macOS,
and each cell asserts the exact version before running the Python tools. The Go
runtime for Bazelisk is pinned to `1.27.3` and asserted in both the composite
action and the release workflow.

## Deferred checks

These checks are deliberately not quality gates:

- Commit-message linting.
- Online external-link checking. Remote link state is unbounded, controlled by
  third parties, and frequently rate-limited, so a network failure would make
  an unrelated change unmergeable. Lychee still runs offline against tracked
  Markdown and checks every local anchor fragment.
- clang-tidy over the strict-warning and sanitizer configurations. The
  production `-c opt`/`NDEBUG` configuration is analyzed; the macOS lane
  covers `__APPLE__` branches in that configuration.

## Documented exceptions

Suppressions are narrow and carry a reason. They cover lexical false
positives, GitHub Actions syntax that actionlint cannot yet parse, and
intentional interop/API choices. They do not cover a real finding in the queue,
channel, ABI, or proof.

- `_typos.toml` accepts Lean hypothesis names, benchmark labels, test vectors,
  the `CPY001` Ruff rule identifier, and the verbatim `declatory` spelling in
  CPAL-1.0.
- `pyproject.toml` runs Ruff with `select = ["ALL"]`. Its only global ignores
  are `COM812` and `ISC001`, the exact rules the Ruff formatter owns; they are
  explicitly approved tool-level configuration exceptions, not code
  suppressions, because a line-local `# noqa` cannot survive formatter output.
  Provenance: the repository owner approved exactly this pair in analyzer set
  v1 (2026-12-04, approved content hash
  `a4b9993562a0d3701797647c3855164893130b32`), the closed policy the quality
  program was built under, and the independent review of that program retained
  the pair on 2026-12-07.
  `tools/check_config.py` accepts exactly this pair, rejects any third
  `ignore`, and rejects `extend-ignore`, `per-file-ignores`, and
  `extend-per-file-ignores` under either `[tool.ruff]` or
  `[tool.ruff.lint]` by presence, even when empty, so the exception cannot grow
  into another suppression surface.
  Every other code finding, including CLI `T201` output and every remaining
  diagnostic, carries an exact line-local `# noqa` with a stated reason or was
  fixed in the source. Docstring, exception-message, boolean-argument, and
  magic-value findings were fixed in the tools rather than ignored. The five
  real complexity suppressions and the three argument-count suppressions in
  the Python tools were refactored away, so zero complexity and zero
  argument-count `noqa` comments remain there. No other global, blanket, or
  family-wide ignore remains. mypy runs `strict` with
  `python_version = "3.11"` and no ignores.
- The root `clippy.toml` keeps `multiple_crate_versions` enabled and sets
  `allowed-duplicate-crates` to exactly `embedded-io`, `shlex`, `syn`,
  `windows-link`, `windows-sys`, and `winnow`. Those duplicate versions are
  transitive below the pinned `iceoryx2` 0.11.0 dependency and cannot be
  deduplicated without changing the baseline; no crate-wide or family-wide
  duplicate-version allow remains.
- `Mpmc.Lean.NegativeFixture` keeps analyzers and code style enabled for every
  build. Its three intentionally uncompilable negative branches contain only
  the expected scoped-callback CS diagnostic inside the region the case script
  asserts on; no project or invocation analyzer switch exists. The positive
  control, solution build, static Debug/Release probes, and CodeQL extraction
  all use the same `latest-all` warnings-as-errors profile.
- `.yamllint` requires `document-start` and a 120-column line-length policy.
  Every tracked YAML document, including the extensionless config files, starts
  with `---`; `truthy` keys are checked as strings because GitHub's `on:` is a
  trigger, not a boolean.
- zizmor's `self-repository` inline ignores remain until actionlint supports
  GitHub's `$/...` syntax; `github-env` in the Bazelisk action uses only
  `RUNNER_TEMP`.
- `editorconfig-checker` runs its indentation-size rule. `.editorconfig` sets
  `indent_size = unset` only for paths whose indentation is owned by a pinned
  formatter (`clang-format`, `dotnet format`, Ruff, rustfmt, shfmt, lean-fmt,
  Prettier), the `lake update`-generated manifest, and verbatim license texts.
  Charset, line endings, final newlines, and trailing whitespace remain checked
  for every tracked file. The only trailing-whitespace exception is the
  two-space Markdown hard break in `[*.md]`; the former `[*.txt]` wildcard is
  removed and the license texts keep only their indentation-owned exception.
- `cmake/mpmcConfig.cmake.in` uses gersemi's normalized multi-line
  `set_target_properties` layout; the former `# gersemi: off`/`# gersemi: on`
  regions were removed. The installer no longer strips formatting directives,
  and the rendered installed package keeps the same CMake semantics.
- `tools/check_embedded_python.py` applies the repository Ruff configuration
  to every fragment and reports every Ruff diagnostic; it has no
  fragment-wide, path, line, or digest exemption table. Each of the seven
  fragments whose host owns the module shape carries an exact first-line
  `# noqa: <codes> - <reason>` comment naming only the synthetic-module codes
  it actually emits (`CPY001`, `D100`, and, where applicable, `INP001`). The two
  shebang fragments carry the same exact comment immediately after the shebang
  so the shebang stays first. A new fragment or code without the exact comment
  fails the gate. The three `T201` sites carry exact line-local
  `# noqa: T201 - <reason>` comments: the `choose_port` heredoc in
  `tools/bench_shm.sh` and the two NATS broker heredocs in `ci.yml` print their
  command result to stdout/stderr, which is their interface.
- `.markdownlint-cli2.jsonc` keeps `default: true` and no global rule
  disables. MD013 bounds prose and headings at 120 columns; tables and code
  blocks remain unwrapped because their layout is structural, not prose. MD060
  uses the `aligned` style emitted by Prettier, so table pipes and cells have
  aligned padding. `tools/check_config.py` rejects a disabled MD060 or a style
  outside the four values accepted by Markdownlint 0.42.2 (`any`, `aligned`,
  `compact`, and `tight`).
- `Mpmc/Codegen.lean` puts reviewed line-local
  `NOLINTNEXTLINE(misc-use-anonymous-namespace, modernize-use-trailing-return-type)`
  annotations before each generated kernel entry-point signature and line-local
  `NOLINTNEXTLINE(bugprone-easily-swappable-parameters)` annotations before
  their packed parameter lines. The generated CAS calls construct distinct
  typed `_expected`, `_desired`, `_success_order`, and `_failure_order` wrapper
  operands, so no CAS swappable-parameter suppression remains in the generated
  body or the atomics hooks. The generated identifiers, one declaration per
  line, and the `switch`-based state dispatch loop with no `goto` satisfy the
  readability and avoid-goto checks without changing the fixed-slot sequence or
  memory orders. Dead `casHint` results use an explicit `(void)` discard and
  generated `loadCell` locals are `const`, so no dead-store or
  const-correctness suppression remains. The annotations are outside the
  digested formatted body, so the rendered-text digest is the hash of exactly
  the shipped algorithm text. That digest is generated-file integrity only: the
  shm ABI hash uses the separate reviewed compatibility digest, which stays
  pinned to the base live-channel value across generated-text-only changes. The
  compatibility digest changes only with a reviewed kernel-semantic/ABI change.
  The fixed-slot layout is unchanged and still pinned by `static_assert` and
  `test_layout.c`. `check_ci_guards.py kernel-diagnostics` requires exactly the
  reviewed C11 and C++ diagnostics after stripping every `NOLINT` from a
  temporary copy.
- `verification/cbmc` harnesses leave their proof inputs uninitialized by
  design, so the analyzer's uninitialized-value findings on those reads carry
  line-local `NOLINT`s. `tools/verify_cbmc.sh` remains their semantic gate.
- The C# test project documents all 80 public fixtures and test methods, so
  `GenerateDocumentationFile` keeps IDE0005 active without any `NoWarn`
  suppression. No project sets `NoWarn`; the analyzer and IDE diagnostics are
  handled by the reviewed SDK profile and `.editorconfig` severities instead.

## CI gates

The source/config matrix jobs are `Quality (source and config, Linux x86_64)`,
`Quality (source and config, Linux arm64)`, and
`Quality (source and config, macOS 15)`. The C/C++ analysis lanes are
`C/C++ static analysis (x86_64)`, `C/C++ static analysis (arm64)`, and
`C/C++ static analysis (macOS 15)`.

The `CI` job `Coverage (C and C++)` runs the coverage selftest with its own
`COVERAGE_OUT` and the 100% C and C++ line and branch gate on `macos-15` arm64,
the platform the baseline was measured on. It installs the pinned LLVM 23.1.7
release from `COVERAGE_LLVM_MACOS_FORMULA` and verifies the installed version.
The C gate applies the 100% threshold to the complete selected report and still
prints the declared `c-gaps.txt` `file:line:kind` diagnostics; the C++ gate
does the same with `cpp-gaps.txt`. The `CI` job
`Rust branch coverage` runs `tools/coverage/rust_branch.sh`.

The hosted `Quality (source and config, ...)` jobs set
`QUALITY_COVERAGE_DELEGATED=1`. They still run the shell-disposition check and
the toolchain-independent suppression policy, but the measured 100% coverage
runs in the two dedicated coverage jobs above. The local `tools/quality.sh`
default remains fail-closed and runs the C/C++ selftest, the gate, and the Rust
branch lane.

The source/config job also runs the Rust, npm, and Python dependency audits and
the REUSE licence lint. Existing `Lean proofs and generated files`, `Rust ...`,
and `C# static checks` jobs run the language-specific additions.

The `CI` jobs `C# Linux x64`, `C# Linux arm64 LSE`, `C# Linux arm64 baseline`,
and `C# static checks`, plus the `macOS CI` job `C# macOS arm64`, restore and
build the C# projects with the shared fail-closed NuGet audit from
`bindings/csharp/Directory.Build.props` and `bindings/csharp/NuGet.config`; the
package-smoke consumer applies the same settings through its generated props.

Every development-branch push runs `CI`, `macOS CI`, `Quality`, and `CodeQL` on
the exact branch head; the pull request runs validate the merge result. The
`CodeQL open alerts` job runs after every analysis cell and gates the exact
event commit. The merge gate records the push run for the branch head and the
PR run for the merge result. Add the job names above to the branch ruleset's
required checks after the first PR run creates those contexts and before that
PR is merged.

## Hosted macOS runner acquisition

GitHub-hosted macOS arm64 capacity can cancel a queued job before it reaches a
runner. The cancellation is not a code failure and is not caused by
`timeout-minutes`.

On 2026-12-09, `Quality` run `48360743653` jobs `148506286408` (source,
15-minute limit) and `148506287095` (C/C++ static analysis, 30-minute limit)
were both queued at 17:22:05Z and cancelled at 17:38:25Z with an empty runner
name and zero executed steps. Their check runs carried these annotations:

- `The job was not acquired by Runner of type hosted even after multiple attempts`
- `Due to capacity constraints, jobs targeting macOS arm64 runners may experience longer queue times.`

The first annotation is emitted when GitHub's own hosted-runner acquisition
retry window expires. Two different job timeouts cancelled at the same instant,
so extending either timeout would not help: queue time is not the job execution
timer. The same annotation appeared on the macOS jobs in attempts 1-3 of
`Quality` run `48364751487` for PR #37 (jobs `148520594895`, `148539392745`, and
`148550811019`); attempt 4 succeeded.

On 2026-12-30 and 2026-12-31, hosted macOS capacity stalled PR #115 across
`CI`, `macOS CI`, and `Quality`. `macOS CI` push run `52865448458` was created
at 23:51:29Z, and its job `163657394406` (`C# macOS arm64`) was cancelled at
2026-12-31T01:28:12Z with an empty `runner_name`, zero steps, and the
acquisition-expiry annotation above; GitHub never assigned a runner, so the
cause is confirmed rather than inferred.

- The long queues from 23:51Z are inferred hosted macOS capacity backlog:
  jobs `163657394388` (`Rust macOS arm64 stable`), `163657393838`
  (`Quality (source and config, macOS 15)`), `163657412886`
  (`C/C++ static analysis (macOS 15)`), and `163657412615`
  (`C/C++ macOS 15 Apple Clang`) had no runner assigned, while job
  `163657412238` acquired one only at 01:42:55Z.
- `CI` pull_request run `52865453779` attempt 3 job `163708628103`
  (`Coverage (C and C++)`) queued at 01:43:17Z and was cancelled at
  02:42:13Z with an empty `runner_name`, zero steps, the same acquisition
  annotation, and GitHub's macOS arm64 capacity notices. `CI` completes only
  after this job, so the retry workflow could not act while it was queued.
- In runs `52892719118`, `52892719066`, `52892713199`, and `52892713217` at
  head `701a5ff`, the listed queued jobs (`Coverage (C and C++)`,
  `C/C++ macOS 15 Apple Clang`, `Rust macOS arm64 stable`, and
  `C# macOS arm64`) waited more than 20 minutes and never started. The runs
  were cancelled manually; these cancellations were not acquisition expiries
  handled by the retry workflow.
- At PR #119 head `53eb5e2`, four runs stalled and were cancelled manually at
  09:31Z after the runs had been open for more than 20 minutes. Two were rerun
  (`CI` pull_request run `52937159308` and `Quality` pull_request run
  `52937159246`); the other two remained cancelled:
  - `macOS CI` pull_request run `52937159258` (attempt 1, created 09:10:06Z,
    cancelled 09:31:51Z): `C/C++ macOS 15 Apple Clang` never acquired a runner
    (zero executed steps, started 09:10:07Z, cancelled 09:31:30Z), and
    `Rust macOS arm64 stable` started at 09:27:16Z and was cancelled at
    09:31:50Z. No failed-job log exists because the run was cancelled.
  - `Quality` push run `52937152731` (attempt 1, created 09:10:03Z, cancelled
    09:31:49Z): `C/C++ static analysis (macOS 15)` never acquired a runner (zero
    executed steps, started 09:10:04Z, cancelled 09:31:33Z), and the Linux
    x86_64/arm64 static-analysis jobs started at 09:10/09:12Z and were
    cancelled at 09:31:45/49Z. No failed-job log exists because the run was
    cancelled.
  - The zero-step, no-runner jobs match hosted macOS capacity queuing, inferred
    rather than confirmed by an annotation. The runs were cancelled manually
    about 21 minutes after creation, before the acquisition retry window could
    expire, so they carry no acquisition-expiry annotation. No job-level
    evidence is available for the later PR #119 head runs, so no cause is
    asserted for them.
- At PR #120 head `a1f6926`, runs `52937711173` (`Quality` pull_request),
  `52937711232` (`macOS CI` pull_request), `52937704395` (`CI` push), and
  `52937704364` (`Quality` push) were created at 09:13:56Z-09:13:59Z on
  2026-12-31 and cancelled manually at 09:35:08Z-09:35:28Z after queued jobs
  had waited more than 20 minutes. No job had a failed step, and manual
  cancellation leaves no acquisition-expiry annotation, so hosted capacity is
  inferred, not confirmed. The recorded runs include Linux x86_64 and arm64
  jobs, so the inferred backlog was not limited to macOS.
  - Run `52937711173` (`Quality` pull_request): cancelled
    `C/C++ static analysis (arm64)` (Linux arm64) and
    `Quality (source and config, macOS 15)`.
  - Run `52937711232` (`macOS CI` pull_request): cancelled `C# macOS arm64`
    and `Rust macOS arm64 stable`; `C/C++ macOS 15 Apple Clang` was also
    queued.
  - Run `52937704395` (`CI` push): cancelled `Coverage (C and C++)` and
    `Rust Linux x86_64 stable`.
  - Run `52937704364` (`Quality` push): cancelled
    `C/C++ static analysis (macOS 15)` and `C/C++ static analysis (arm64)`
    (Linux arm64).
- At PR #121 head `704f452`, two causes are distinct. `macOS CI` runs
  `52945912257` and `52945907063` were cancelled manually after more than 20
  minutes active with jobs still queued; `Quality` push run `52945907111` and
  `Quality` pull_request run `52945912276` attempt 1 ended cancelled after
  more than 20 minutes active and were rerun with `--failed` at
  10:33:38-39Z. Hosted capacity is inferred, not confirmed. Separately,
  `Quality (source and config, Linux x86_64)` jobs `163923305136` (`Quality`
  push `52945907111` attempt 1) and `163923324075` (`Quality` pull_request
  `52945912276` attempt 1), and `163933185369` (`Quality` pull_request
  `52945912276` attempt 2), hit the 15-minute job timeout. That is execution
  time, not acquisition; why those jobs ran long is unestablished, and the
  retry workflow does not retry a timeout. The timeout remains unresolved;
  open a separate `quality.yml` investigation if it recurs on a current head.
- At PR #124 head `6b9f509`, `macOS CI` pull_request run `53215813891`,
  `macOS CI` push run `53215810110`, and `Quality` push run `53215810073`
  were created at 23:23:38Z-23:23:40Z on 2027-01-01 and cancelled manually
  at 23:44:40Z-23:44:59Z. No cancelled job carried the acquisition-expiry
  annotation, so hosted capacity is inferred, not confirmed.
  - Run `53215813891` (`macOS CI` pull_request): `C# macOS arm64` job
    `164794860088` was created at 23:23:41Z, waited about 18 minutes for a
    runner, and started on `GitHub Actions 1000024286` at 23:42:07Z (its job
    record lists 12 steps). It was cancelled at 23:44:58Z during
    `Run C# examples`, under 3 minutes after starting and within its 5-minute
    timeout, so this is a queue delay rather than a hung job; the other two
    jobs succeeded.
  - Run `53215810110` (`macOS CI` push): `Rust macOS arm64 stable` job
    `164794848680` was cancelled at 23:44:40Z with an empty `runner_name` and
    zero steps; the other two jobs succeeded.
  - Run `53215810073` (`Quality` push): `C/C++ static analysis (macOS 15)` job
    `164794848673` was cancelled at 23:44:41Z with an empty `runner_name` and
    zero steps; the other five jobs succeeded.
  - All three cancelled jobs carried `The run was canceled by @mmabdpr.` and
    the notice
    `Due to capacity constraints, jobs targeting macOS arm64 runners may experience longer queue times.`
    The other two runs on this head, `Quality` pull_request run `53215813849`
    and `CI` pull_request run `53215813909`, were also cancelled manually and
    rerun with `--failed` at 23:46:52Z; both attempt 2 runs succeeded (`CI` at
    23:54:16Z on 2027-01-01, `Quality` at 00:07:04Z on 2027-01-02). The head
    was later superseded by `dd06e51`.
- After a manual cancellation, wait for the run to reach a terminal state and
  for capacity, then batch-rerun failed jobs with
  `gh run rerun <run-id> --failed` for a pull request or branch run, or rerun
  all jobs with `gh run rerun <run-id>` for a `main` push run, per the
  [rerun policy](release.md#rerun-policy). Any rerun, including a single-job
  rerun, waits until the run is terminal; never issue per-job reruns while peer
  jobs are pending or active.

Do not manually cancel a merely queued run, whatever its age. Let GitHub take
the run to a terminal state so `Runner acquisition retry` can act; manual
cancellation leaves no acquisition-expiry annotation, and no expiry time is
promised. At PR #122 head `f3757a25`, the retry workflow's runs `53176403873`,
`53176585982`, and `53176615461` retried the cancelled work: the whole run for
`CI` push run `53173630298`, and one job per pass for `Quality` pull_request
run `53173632441` and `macOS CI` pull_request run `53173632335`. The attempt-2
runs later succeeded.

Demand adds pressure on the account-wide concurrency limit. Each head is
pushed and opens a pull request, so `CI`, `macOS CI`, and `Quality` request up
to 12 macOS jobs per head (`Coverage (C and C++)`, the `macOS 15` quality
source and static-analysis jobs, and the three `macOS CI` jobs per event).
GitHub documents an account-wide cap of 5 concurrent standard macOS jobs on
Free, Pro, and Team plans (50 on Enterprise); the account's plan was not
checked, so this is a likely contributor, not a measured limit.

`Runner acquisition retry` watches `CI`, `macOS CI`, and `Quality`
completions. It queries the exact run and retries only a job whose check-run
annotation contains `was not acquired by Runner of type hosted`. Because it
is a `workflow_run` workflow, it acts only after a run reaches a completion
state; a queued or running run receives no retry. Its own runs carry the
default-branch commit SHA, so listing runs by a pull-request head SHA does
not show them.

- A job that actually ran and failed never carries that annotation, so a
  genuine failure is never retried.
- On a pull request run it reruns one affected job in place; when several jobs
  were cancelled in the same attempt, that retry's completion triggers another
  pass for the remaining jobs.
- On a push run it reruns the whole run as one complete attempt, matching the
  release policy.
- Each run gets at most four attempts (the original plus three retries), with a
  60-second delay before the retry.
- Before rerunning, it confirms the run head is still the current head of its
  branch, so a stale run cannot cancel a newer run in the same concurrency
  group.
- Because this is a `workflow_run` workflow, it only becomes active once the
  file is on `main`; until then, rerun manually as described below.

The retry never weakens a gate. A cancelled job is not a successful required
check, so branch protection keeps the pull request unmergeable until the retried
job passes; the rerun updates the same check context on the same commit. A real
failure, or a run that exhausts the retry budget, still blocks the merge. The
retry workflow is not itself a required check; the required statuses stay the
original job contexts listed above.

If the retry budget is exhausted, wait for the run to reach a terminal state
and for capacity, then rerun manually:

```sh
# Pull request or branch run: retry the failed or cancelled jobs in place.
gh run rerun <run-id> --failed

# Main push run: rerun every job so the release gate records one complete attempt.
gh run rerun <run-id>

# Single unacquired job: rerun just that job.
gh api -X POST "repos/{owner}/{repo}/actions/jobs/<job-id>/rerun"
```

Do not add a blanket `continue-on-error`, remove a macOS lane, or mark a
cancelled check as skipped. The cancelled job must be retried and must pass.

## See also

- [Build](build.md)
- [Tests](test.md)
- [Verification](verify.md)
- [Release](release.md)
