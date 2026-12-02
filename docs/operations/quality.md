# Source quality

One source/config job and one focused C/C++ static-analysis job cover the
non-build checks. Build, sanitizer, CBMC, Lean, Rust, and .NET checks remain in
their existing language jobs.

## Run locally

```sh
tools/quality/install_tools.sh
tools/quality.sh
tools/clang_format.sh
tools/clang_tidy.sh
```

`install_tools.sh` installs the pinned tools into `.quality-tools/` and verifies
each release download against its SHA-256. It requires Node 22 or newer for the
Markdown toolchain. `quality.sh` checks shell, Actions,
YAML, Starlark, Markdown, text, Python, TOML, CMake, JSON, and MSBuild XML.
The two C/C++ scripts use the installed `clang-format` and `clang-tidy`; set
`CLANG_FORMAT` or `CLANG_TIDY` to select a different binary.

## Profiles

| Scope | Tool | Profile |
|---|---|---|
| Shell | ShellCheck, shfmt | Tracked shell entry points; 2-space, case-indented |
| Actions | actionlint, zizmor | Workflows and composite actions; offline |
| YAML | yamllint | Syntax, duplicate keys, indentation, whitespace |
| Starlark | buildifier | Formatting and lint warnings |
| Markdown | markdownlint-cli2 | Structural rules only |
| Links | Lychee | Offline, tracked Markdown |
| Text | typos | Repository dictionary with documented exceptions |
| Hygiene | editorconfig-checker | Charset, EOL, final newline, trailing whitespace |
| Python | Ruff, mypy | Stable Ruff rules; typed JSON/CLI boundaries |
| TOML | Taplo | Format and schema-free lint |
| CMake | gersemi | Safe formatting check |
| JSON/XML | `tools/check_config.py` | Strict JSON, TOML, and MSBuild XML parsing |
| C/C++ format | clang-format | LLVM base, 2-space, 80 columns |
| C/C++ analysis | clang-tidy | Focused analyzer/bugprone/performance profile |
| C# | .NET analyzers | `11.0-recommended`, IDE0005, code style in build |
| Lean | Lake | Warnings as errors and built-in linters |
| Rust | rustfmt, Clippy | All targets, warnings as errors, unsafe docs |

The C/C++ static-analysis job runs on Linux x86-64. Compiler, architecture,
and macOS-only branches remain covered by the existing C/C++ matrix; clang-tidy
does not prove concurrency or memory-ordering properties. `tools/clang_tidy.py`
covers Bazel compile actions plus explicit profiles for the installed
consumers and comparison benchmarks. CBMC harnesses are checked by
`tools/verify_cbmc.sh`, not clang-tidy, because they use CBMC's nondeterministic
input model. The historical `bench/compare.cpp` requires an external reference
checkout and is explicitly excluded. The matrix passes
`--define=mpmc_strict_warnings=1`, so repository builds treat the selected
warnings as errors without exporting `-Werror` to downstream Bazel consumers.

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
- Markdown linting is an explicit structural allowlist; prose reflow and table
  alignment are not required.
- C# keeps only the `NoWarn` entries that the recommended SDK profile cannot
  satisfy without changing the public API or a test fixture.

## CI gates

The source/config job is `Quality (source and config)`. The C/C++ analysis job
is `C/C++ static analysis`. Existing `Lean proofs and generated files`,
`Rust ...`, and `C# static checks` jobs run the language-specific additions.
