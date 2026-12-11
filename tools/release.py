#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# The contents of this file are subject to the Common Public Attribution
# License Version 1.0 (the "License"); you may not use this file except in
# compliance with the License. You may obtain a copy of the License at
# https://opensource.org/license/cpal-1-0.
# The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
# Abdollahpour. See LICENSE and NOTICE.
"""Validate and package mpmc-lean release tags."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import importlib
import io
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from collections.abc import Callable  # noqa: TC003 - runtime import keeps this branch-free
from contextlib import redirect_stderr
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
STABLE_TAG = re.compile(r"^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
HEADER_PATHS = (
    "LICENSE",
    "NOTICE",
    "README.md",
    "CHANGELOG.md",
    "CONTRIBUTING.md",
    "RELEASING.md",
    "SECURITY.md",
    "docs",
)
# Both Mpmc.Lean library targets in bindings/csharp/BUILD.bazel carry a version.
CSHARP_LIBRARY_TARGETS = 2


class ReleaseError(RuntimeError):
    """A release invariant was not satisfied."""


def _run(command: list[str]) -> str:
    completed = subprocess.run(  # noqa: S603 - fixed argv, no shell
        command,
        cwd=ROOT,
        check=False,
        text=True,
        capture_output=True,
    )
    if completed.returncode != 0:
        message = (completed.stderr or "").strip() or (completed.stdout or "").strip()
        raise ReleaseError(message or "command failed")
    return completed.stdout


def _git(*arguments: str) -> str:
    return _run(["git", *arguments]).strip()


def _tag_version(tag: str) -> str:
    match = STABLE_TAG.fullmatch(tag)
    if match is None:
        msg = "tag must have the form vMAJOR.MINOR.PATCH"
        raise ReleaseError(msg)
    return ".".join(match.groups())


def _tag_commit(tag: str) -> str:
    reference = f"refs/tags/{tag}"
    try:
        tag_type = _git("cat-file", "-t", reference)
    except ReleaseError as error:
        msg = f"tag {tag} does not exist"
        raise ReleaseError(msg) from error
    if tag_type != "tag":
        msg = f"tag {tag} must be annotated"
        raise ReleaseError(msg)
    return _git("rev-parse", f"{reference}^{{commit}}")


def _require_on_main(commit: str) -> None:
    completed = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [  # noqa: S607 - git is resolved from PATH
            "git",
            "merge-base",
            "--is-ancestor",
            commit,
            "refs/remotes/origin/main",
        ],
        cwd=ROOT,
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    if completed.returncode == 1:
        msg = f"tag commit {commit} is not reachable from origin/main"
        raise ReleaseError(msg)
    if completed.returncode != 0:
        detail = completed.stderr.strip() or (
            "fetch origin/main before validating the release"
        )
        raise ReleaseError(detail)


def _commit_file(commit: str, path: str) -> str:
    return _git("show", f"{commit}:{path}")


def _module_version(module: str) -> str:
    block = re.search(r"module\s*\((.*?)\n\)", module, re.DOTALL)
    if block is None:
        msg = "MODULE.bazel must contain one module() block"
        raise ReleaseError(msg)
    matches: list[str] = re.findall(
        r'^[ \t]*version[ \t]*=[ \t]*"(\d+\.\d+\.\d+)"[ \t]*,?[ \t]*$',
        block.group(1),
        re.MULTILINE,
    )
    if len(matches) != 1:
        msg = "MODULE.bazel module() must contain exactly one version"
        raise ReleaseError(msg)
    return matches[0]


def _lake_version(lakefile: str) -> str:
    matches: list[str] = re.findall(
        r'^version = "([0-9]+\.[0-9]+\.[0-9]+)"$',
        lakefile,
        re.MULTILINE,
    )
    if len(matches) != 1:
        msg = 'lakefile.toml must contain exactly one version = "X.Y.Z"'
        raise ReleaseError(msg)
    return matches[0]


def _cargo_version(manifest: str) -> str:
    matches: list[str] = re.findall(
        r'^version = "([0-9]+\.[0-9]+\.[0-9]+)"$',
        manifest,
        re.MULTILINE,
    )
    if len(matches) != 1:
        msg = 'Cargo.toml must contain exactly one package version = "X.Y.Z"'
        raise ReleaseError(msg)
    return matches[0]


def _changelog_section(changelog: str, version: str) -> str:
    heading = re.compile(
        rf"^## {re.escape(version)}(?: - [^\r\n]*)?[ \t]*$",
        re.MULTILINE,
    )
    matches = list(heading.finditer(changelog))
    if len(matches) != 1:
        msg = f"CHANGELOG.md must contain exactly one ## {version} section"
        raise ReleaseError(msg)
    start = matches[0].end()
    following = re.search(r"^## ", changelog[start:], re.MULTILINE)
    end = start + following.start() if following is not None else len(changelog)
    body = changelog[start:end].strip()
    if not body:
        msg = f"CHANGELOG.md section ## {version} is empty"
        raise ReleaseError(msg)
    return body


def _bazel_c_version(build: str) -> str:
    matches: list[str] = re.findall(
        r"-current_version,(\d+\.\d+\.\d+)",
        build,
    )
    if len(matches) != 1:
        msg = "bindings/c/BUILD.bazel must contain exactly one -current_version,X.Y.Z"
        raise ReleaseError(msg)
    return matches[0]


def _bazel_csharp_versions(build: str) -> list[str]:
    matches: list[str] = re.findall(
        r'^[ \t]*version[ \t]*=[ \t]*"(\d+\.\d+\.[0-9]+)"',
        build,
        re.MULTILINE,
    )
    if len(matches) != CSHARP_LIBRARY_TARGETS:
        msg = (
            "bindings/csharp/BUILD.bazel must contain the version for both "
            "Mpmc.Lean library targets"
        )
        raise ReleaseError(msg)
    return matches


def _csharp_version(project: str) -> str:
    matches: list[str] = re.findall(
        r"<Version>([0-9]+\.[0-9]+\.[0-9]+)</Version>",
        project,
    )
    if len(matches) != 1:
        msg = (
            "bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj must contain "
            "exactly one <Version>X.Y.Z</Version>"
        )
        raise ReleaseError(msg)
    return matches[0]


def validate_tag(tag: str) -> tuple[str, str]:
    """Validate a release tag and return its numeric version and commit hash.

    Raises ReleaseError when the tag is not a stable semantic version, is not
    an annotated tag, is unreachable from origin/main, or disagrees with any
    version declaration or the CHANGELOG.
    """
    version = _tag_version(tag)
    commit = _tag_commit(tag)
    _require_on_main(commit)

    module_version = _module_version(_commit_file(commit, "MODULE.bazel"))
    lake_version = _lake_version(_commit_file(commit, "lakefile.toml"))
    if module_version != version:
        msg = f"MODULE.bazel version is {module_version}, expected {version}"
        raise ReleaseError(msg)
    if lake_version != version:
        msg = f"lakefile.toml version is {lake_version}, expected {version}"
        raise ReleaseError(msg)
    cargo_manifest = _commit_file(commit, "bindings/rust/Cargo.toml")
    cargo_version = _cargo_version(cargo_manifest)
    if cargo_version != version:
        msg = f"bindings/rust/Cargo.toml version is {cargo_version}, expected {version}"
        raise ReleaseError(msg)
    csharp_project = _commit_file(commit, "bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj")
    csharp_version = _csharp_version(csharp_project)
    if csharp_version != version:
        msg = f"C# package version is {csharp_version}, expected {version}"
        raise ReleaseError(msg)
    c_build_version = _bazel_c_version(_commit_file(commit, "bindings/c/BUILD.bazel"))
    if c_build_version != version:
        msg = (
            f"bindings/c/BUILD.bazel -current_version is "
            f"{c_build_version}, expected {version}"
        )
        raise ReleaseError(msg)
    build_versions = _bazel_csharp_versions(
        _commit_file(commit, "bindings/csharp/BUILD.bazel")
    )
    for build_version in build_versions:
        if build_version != version:
            msg = (
                "bindings/csharp/BUILD.bazel version is "
                f"{build_version}, expected {version}"
            )
            raise ReleaseError(msg)
    _changelog_section(_commit_file(commit, "CHANGELOG.md"), version)
    return version, commit


def release_notes(tag: str) -> str:
    """Return the release-notes body for a validated tag."""
    version, commit = validate_tag(tag)
    body = _changelog_section(_commit_file(commit, "CHANGELOG.md"), version)
    rust_clause = "the safe Rust crate, "
    rust_requirements = (
        "The Rust crate needs Rust 1.74 or newer, a GCC/Clang C11 toolchain,\n"
        "and pthreads. On Linux arm64, use Clang 18 (GCC arm64 is rejected).\n"
        "The shared-memory channel is same-machine and requires an explicit\n"
        "same-UID, protocol-conforming-peer declaration.\n"
    )
    rust_test = (
        "The Rust crate can be tested with Cargo from its directory:\n\n"
        "```sh\n"
        "cd bindings/rust\n"
        "cargo test --all-targets\n"
        "```\n\n"
    )
    return (
        f"{body}\n\n"
        "## Install\n\n"
        "The source archive contains the Lean proofs, the generated C kernel,\n"
        f"the C and C++ headers, {rust_clause}tests, benchmarks, Bazel BUILD\n"
        "files, and install helpers. Bazel 9.3, a C11/C++17 compiler, and a\n"
        "C++20 compiler for the fluent consumer are required for the\n"
        "repository build; .NET 11 is required for C#.\n"
        f"{rust_requirements}"
        "Lean 4.36 and elan are required only to rebuild the proofs.\n\n"
        "```sh\n"
        f"tar -xzf mpmc-lean-{version}.tar.gz\n"
        f"cd mpmc-lean-{version}\n"
        "bazel test //...\n"
        "tools/install.sh /usr/local\n"
        "```\n\n"
        "The headers archive is self-contained: add its `include/` directory to\n"
        "the compiler include path. The C++ wrappers need C++17; the optional\n"
        "fluent consumer needs C++20; the C API needs C11. Link with pthreads. "
        "On x86-64, pass `-mcx16` and link\n"
        "`-latomic` if the toolchain requires them. The shared-memory channel\n"
        "supports Linux x86-64/aarch64 and macOS arm64; Linux arm64 requires\n"
        "Clang, and the baseline non-LSE path is experimental.\n\n"
        f"{rust_test}"
        "## Downloads\n\n"
        f"- `mpmc-lean-{version}.tar.gz`: complete tagged source tree.\n"
        f"- `mpmc-lean-{version}-headers.tar.gz`: public and detail headers,\n"
        "  documentation, and license files.\n"
        "- `SHA256SUMS`: checksums for both archives.\n\n"
        "```sh\n"
        "# Linux\n"
        "sha256sum -c SHA256SUMS\n"
        "# macOS\n"
        "shasum -a 256 -c SHA256SUMS\n"
        "```\n\n"
        "The machine-checked result covers the sequentially consistent\n"
        "kernel-event core described in `docs/design/proof.md`. The C printer,\n"
        "compiler and 16-byte atomic lowering, allocation/initialization\n"
        "wrapper, C11/C++ lowering, and kernel-level progress remain trusted or\n"
        "unmechanized. The shared-memory layer adds an abstract slot/FIFO model\n"
        "and layout bounds, but its C lifecycle, POSIX mapping, audited atomic\n"
        "backend, weak-memory refinement, and progress are tested and trusted,\n"
        "not proved. The C library does not carry an end-to-end proof.\n\n"
        "Tested in CI on Ubuntu 24.04 (GCC 13 and Clang 18), Ubuntu 24.04 arm64\n"
        "(Clang 18, LSE and baseline), and macOS 15 (Apple Clang). Windows and\n"
        "MSVC are not supported. Licensed under CPAL-1.0; see `LICENSE` and\n"
        "`NOTICE`.\n"
    )


def _archive(
    commit: str,
    output: Path,
    prefix: str,
    paths: tuple[str, ...],
) -> None:
    if output.exists():
        output.unlink()
    command = [
        "git",
        "-c",
        "tar.tar.gz.command=gzip -cn",
        "-c",
        "tar.umask=0002",
        "-c",
        "core.autocrlf=false",
        "archive",
        "--format=tar.gz",
        f"--prefix={prefix}/",
        "-o",
        str(output),
        commit,
        *paths,
    ]
    _run(command)


def _extract_git(commit: str, path: str, destination: Path) -> None:
    data = _run_bytes(["git", "archive", "--format=tar", commit, path])
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        try:
            archive.extractall(destination, filter="data")
        except TypeError:
            # Python 3.11 lacks extraction filters.  S202 is a false positive:
            # the tar stream is produced by `git archive` from this repository's
            # own reviewed commit, so member names are Git-controlled, relative,
            # and cannot contain `..` or an absolute prefix; no external input
            # reaches this fallback.
            archive.extractall(destination)  # noqa: S202 - own git-controlled tar


def _headers_archive(commit: str, output: Path, prefix: str) -> None:
    if output.exists():
        output.unlink()
    with tempfile.TemporaryDirectory() as temporary:
        staging = Path(temporary) / prefix
        staging.mkdir(parents=True)
        include = staging / "include"
        include.mkdir()
        for source in ("bindings/c/include", "bindings/cpp/include"):
            _extract_git(commit, source, staging)
            source_root = staging / source
            for source_file in source_root.rglob("*"):
                if source_file.is_file():
                    target = include / source_file.relative_to(source_root)
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(source_file, target)
            shutil.rmtree(staging / "bindings")
        for path in HEADER_PATHS:
            _extract_git(commit, path, staging)

        def normalize(info: tarfile.TarInfo) -> tarfile.TarInfo:
            info.uid = 0
            info.gid = 0
            info.uname = ""
            info.gname = ""
            info.mtime = 0
            info.mode = 0o755 if info.isdir() else 0o644
            return info

        with (
            output.open("wb") as raw,
            gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as compressed,
            tarfile.open(
                fileobj=compressed,
                mode="w",
                format=tarfile.USTAR_FORMAT,
            ) as archive,
        ):
            archive.add(
                staging,
                arcname=prefix,
                filter=normalize,
            )


def _run_bytes(command: list[str]) -> bytes:
    completed = subprocess.run(  # noqa: S603 - fixed argv, no shell
        command,
        cwd=ROOT,
        check=False,
        capture_output=True,
    )
    if completed.returncode != 0:
        message = (completed.stderr or b"").decode("utf-8", "replace").strip()
        raise ReleaseError(message or "command failed")
    return completed.stdout


def package_release(tag: str, destination: str) -> None:
    """Write the source, headers, and checksum archives for a validated tag."""
    version, commit = validate_tag(tag)
    dist = Path(destination).resolve()
    dist.mkdir(parents=True, exist_ok=True)
    prefix = f"mpmc-lean-{version}"

    source = dist / f"{prefix}.tar.gz"
    headers = dist / f"{prefix}-headers.tar.gz"
    _archive(commit, source, prefix, ())
    _headers_archive(commit, headers, prefix)

    checksum_path = dist / "SHA256SUMS"
    lines = []
    for path in (source, headers):
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        lines.append(f"{digest}  {path.name}\n")
    checksum_path.write_bytes("".join(lines).encode("ascii"))

    for path in (source, headers, checksum_path):
        print(path, file=sys.stderr)  # noqa: T201 - CLI output


def check_publication_checkout(tag: str) -> None:
    """Require HEAD to be the validated tag commit with a clean working tree."""
    version, commit = validate_tag(tag)
    try:
        _commit_file(commit, "bindings/rust/Cargo.toml")
    except ReleaseError as error:
        msg = f"tag {tag} has no bindings/rust/Cargo.toml"
        raise ReleaseError(msg) from error
    head = _git("rev-parse", "HEAD")
    if head != commit:
        msg = f"HEAD is {head}, expected tagged commit {commit}"
        raise ReleaseError(msg)
    if _git("status", "--porcelain"):
        msg = "working tree is not clean; commit or discard changes before publishing"
        raise ReleaseError(msg)
    print(  # noqa: T201 - CLI output
        f"publication checkout is clean: {tag} at {commit} ({version})",
        file=sys.stderr,
    )


def _selftest_check(
    condition: bool,  # noqa: FBT001 - positional bool is the assertion
    message: str,
) -> None:
    """Raise a deterministic failure when a selftest expectation is false."""
    if not condition:
        msg = f"release selftest: {message}"
        raise ReleaseError(msg)


def _expect_release_error(action: Callable[[], object], expected: str) -> None:
    """Run one action and require its ReleaseError message to match."""
    message = ""
    try:
        action()
    except ReleaseError as error:
        message = str(error)
    _selftest_check(message == expected, f"expected {expected!r}, got {message!r}")


def _completed(
    returncode: int,
    *,
    stdout: str = "",
    stderr: str = "",
) -> subprocess.CompletedProcess[str]:
    """Build a deterministic completed process for selftest fixtures."""
    return subprocess.CompletedProcess([], returncode, stdout=stdout, stderr=stderr)


def _tag_fixture(version: str = "1.2.3") -> dict[str, str]:
    """Return a complete consistent set of release version files."""
    return {
        "MODULE.bazel": f'module(\n    version = "{version}",\n)\n',
        "lakefile.toml": f'version = "{version}"\n',
        "bindings/rust/Cargo.toml": f'version = "{version}"\n',
        "bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj": (
            f"<Version>{version}</Version>\n"
        ),
        "bindings/c/BUILD.bazel": f"-current_version,{version}\n",
        "bindings/csharp/BUILD.bazel": (
            f'    version = "{version}",\n    version = "{version}",\n'
        ),
        "CHANGELOG.md": f"## {version}\n- Changes.\n",
    }


def _selftest_version_parsers() -> None:
    """Exercise every version-file parser and the CHANGELOG section parser."""
    _selftest_check(
        _module_version('module(\n    version = "1.2.3",\n)\n') == "1.2.3",
        "MODULE.bazel version",
    )
    _expect_release_error(
        lambda: _module_version('name = "x"\n'),
        "MODULE.bazel must contain one module() block",
    )
    _expect_release_error(
        lambda: _module_version('module(\n    name = "x",\n)\n'),
        "MODULE.bazel module() must contain exactly one version",
    )
    _expect_release_error(
        lambda: _module_version(
            'module(\n    version = "1.2.3",\n    version = "1.2.4",\n)\n'
        ),
        "MODULE.bazel module() must contain exactly one version",
    )

    _selftest_check(_lake_version('version = "1.2.3"\n') == "1.2.3", "lake version")
    _expect_release_error(
        lambda: _lake_version('version = "1.2"\n'),
        'lakefile.toml must contain exactly one version = "X.Y.Z"',
    )
    _selftest_check(
        _cargo_version('version = "1.2.3"\n') == "1.2.3",
        "cargo version",
    )
    _expect_release_error(
        lambda: _cargo_version('version = "1.2"\n'),
        'Cargo.toml must contain exactly one package version = "X.Y.Z"',
    )

    _selftest_check(
        _changelog_section(
            "## 1.2.3 - 2026-01-01\n- body\n\n## 1.2.4\n- next\n",
            "1.2.3",
        )
        == "- body",
        "CHANGELOG section with a following heading",
    )
    _selftest_check(
        _changelog_section("## 1.2.3\n- last\n", "1.2.3") == "- last",
        "CHANGELOG final section",
    )
    _expect_release_error(
        lambda: _changelog_section("## 1.2.3\n## 1.2.4\n- next\n", "1.2.3"),
        "CHANGELOG.md section ## 1.2.3 is empty",
    )
    _expect_release_error(
        lambda: _changelog_section("## 1.2.4\n- next\n", "1.2.3"),
        "CHANGELOG.md must contain exactly one ## 1.2.3 section",
    )

    _selftest_check(
        _bazel_c_version("-current_version,1.2.3\n") == "1.2.3",
        "C Bazel version",
    )
    _expect_release_error(
        lambda: _bazel_c_version("nothing\n"),
        "bindings/c/BUILD.bazel must contain exactly one -current_version,X.Y.Z",
    )
    _selftest_check(
        _bazel_csharp_versions('    version = "1.2.3",\n    version = "1.2.3",\n')
        == ["1.2.3", "1.2.3"],
        "C# Bazel versions",
    )
    _expect_release_error(
        lambda: _bazel_csharp_versions('    version = "1.2.3",\n'),
        (
            "bindings/csharp/BUILD.bazel must contain the version for both "
            "Mpmc.Lean library targets"
        ),
    )
    _selftest_check(
        _csharp_version("<Version>1.2.3</Version>\n") == "1.2.3",
        "C# package version",
    )
    _expect_release_error(
        lambda: _csharp_version("<Package />\n"),
        (
            "bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj must contain "
            "exactly one <Version>X.Y.Z</Version>"
        ),
    )


def _selftest_tag_checks() -> None:
    """Exercise tag syntax, annotated-tag, ancestry, and commit checks."""
    module = sys.modules[__name__]
    _selftest_check(_tag_version("v1.2.3") == "1.2.3", "tag version")
    _expect_release_error(
        lambda: _tag_version("1.2.3"),
        "tag must have the form vMAJOR.MINOR.PATCH",
    )
    with mock.patch.object(module, "_git", side_effect=ReleaseError("missing")):
        _expect_release_error(
            lambda: _tag_commit("v1.2.3"),
            "tag v1.2.3 does not exist",
        )
    with mock.patch.object(module, "_git", return_value="commit"):
        _expect_release_error(
            lambda: _tag_commit("v1.2.3"),
            "tag v1.2.3 must be annotated",
        )
    with mock.patch.object(module, "_git", side_effect=["tag", "abc123"]):
        _selftest_check(_tag_commit("v1.2.3") == "abc123", "annotated tag commit")
    with mock.patch.object(module, "_git", return_value="content"):
        _selftest_check(_commit_file("abc", "path") == "content", "commit file")
    with mock.patch.object(module, "_run", return_value="abc\n"):
        _selftest_check(_git("rev-parse", "HEAD") == "abc", "git wrapper")

    with mock.patch.object(subprocess, "run", return_value=_completed(0)):
        _require_on_main("abc")
    with mock.patch.object(subprocess, "run", return_value=_completed(1)):
        _expect_release_error(
            lambda: _require_on_main("abc"),
            "tag commit abc is not reachable from origin/main",
        )
    with mock.patch.object(
        subprocess,
        "run",
        return_value=_completed(2, stderr="boom"),
    ):
        _expect_release_error(lambda: _require_on_main("abc"), "boom")
    with mock.patch.object(subprocess, "run", return_value=_completed(2)):
        _expect_release_error(
            lambda: _require_on_main("abc"),
            "fetch origin/main before validating the release",
        )


def _selftest_validate() -> None:
    """Exercise validate_tag success, every version mismatch, and release notes."""
    module = sys.modules[__name__]
    files = _tag_fixture()
    with (
        mock.patch.object(module, "_tag_commit", return_value="abc"),
        mock.patch.object(module, "_require_on_main"),
        mock.patch.object(
            module,
            "_commit_file",
            side_effect=lambda _commit, path: files[path],
        ),
    ):
        _selftest_check(
            validate_tag("v1.2.3") == ("1.2.3", "abc"),
            "validate_tag success",
        )

    mismatches = (
        (
            "MODULE.bazel",
            'module(\n    version = "9.9.9",\n)\n',
            "MODULE.bazel version is 9.9.9, expected 1.2.3",
        ),
        (
            "lakefile.toml",
            'version = "9.9.9"\n',
            "lakefile.toml version is 9.9.9, expected 1.2.3",
        ),
        (
            "bindings/rust/Cargo.toml",
            'version = "9.9.9"\n',
            "bindings/rust/Cargo.toml version is 9.9.9, expected 1.2.3",
        ),
        (
            "bindings/csharp/Mpmc.Lean/Mpmc.Lean.csproj",
            "<Version>9.9.9</Version>\n",
            "C# package version is 9.9.9, expected 1.2.3",
        ),
        (
            "bindings/c/BUILD.bazel",
            "-current_version,9.9.9\n",
            "bindings/c/BUILD.bazel -current_version is 9.9.9, expected 1.2.3",
        ),
        (
            "bindings/csharp/BUILD.bazel",
            '    version = "9.9.9",\n    version = "1.2.3",\n',
            "bindings/csharp/BUILD.bazel version is 9.9.9, expected 1.2.3",
        ),
    )
    for path, content, expected in mismatches:
        broken = dict(files)
        broken[path] = content
        with (
            mock.patch.object(module, "_tag_commit", return_value="abc"),
            mock.patch.object(module, "_require_on_main"),
            mock.patch.object(
                module,
                "_commit_file",
                side_effect=lambda _commit, _path, files=broken: files[_path],
            ),
        ):
            _expect_release_error(lambda: validate_tag("v1.2.3"), expected)

    with (
        mock.patch.object(module, "validate_tag", return_value=("1.2.3", "abc")),
        mock.patch.object(
            module,
            "_commit_file",
            return_value=files["CHANGELOG.md"],
        ),
    ):
        notes = release_notes("v1.2.3")
    _selftest_check("mpmc-lean-1.2.3.tar.gz" in notes, "release notes archive name")
    _selftest_check("the safe Rust crate" in notes, "release notes Rust clause")


def _selftest_runs() -> None:
    """Exercise the text and bytes subprocess wrappers, including failures."""
    with mock.patch.object(
        subprocess,
        "run",
        return_value=_completed(0, stdout="ok\n"),
    ):
        _selftest_check(_run(["x"]) == "ok\n", "text subprocess success")
    with mock.patch.object(
        subprocess,
        "run",
        return_value=_completed(3, stdout="out\n", stderr="bad\n"),
    ):
        _expect_release_error(lambda: _run(["x"]), "bad")
    with mock.patch.object(
        subprocess,
        "run",
        return_value=_completed(3, stdout="out\n"),
    ):
        _expect_release_error(lambda: _run(["x"]), "out")
    with mock.patch.object(subprocess, "run", return_value=_completed(3)):
        _expect_release_error(lambda: _run(["x"]), "command failed")

    with mock.patch.object(
        subprocess,
        "run",
        return_value=subprocess.CompletedProcess([], 0, stdout=b"ok", stderr=b""),
    ):
        _selftest_check(_run_bytes(["x"]) == b"ok", "bytes subprocess success")
    with mock.patch.object(
        subprocess,
        "run",
        return_value=subprocess.CompletedProcess([], 3, stdout=b"", stderr=b"bad"),
    ):
        _expect_release_error(lambda: _run_bytes(["x"]), "bad")
    with mock.patch.object(
        subprocess,
        "run",
        return_value=subprocess.CompletedProcess([], 3, stdout=b"", stderr=b""),
    ):
        _expect_release_error(lambda: _run_bytes(["x"]), "command failed")


def _write_archive_fixture(command: list[str]) -> str:
    """Write a deterministic archive where _archive points its output."""
    output = Path(command[command.index("-o") + 1])
    output.write_bytes(b"archive")
    return ""


def _tar_fixture() -> bytes:
    """Build a small in-memory tar archive for extraction fixtures."""
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode="w") as archive:
        payload = b"payload\n"
        info = tarfile.TarInfo("sample.txt")
        info.size = len(payload)
        archive.addfile(info, io.BytesIO(payload))
    return stream.getvalue()


_REAL_TAR_EXTRACTALL = tarfile.TarFile.extractall


def _fallback_extract(
    self: tarfile.TarFile,
    path: str,
    *,
    filter: str | None = None,  # noqa: A002 - mirrors tarfile's keyword
) -> None:
    """Mimic Python 3.11 by rejecting the extraction filter once."""
    if filter is not None:
        msg = "filter unsupported"
        raise TypeError(msg)
    _REAL_TAR_EXTRACTALL(self, path)


def _write_header_fixture(_commit: str, path: str, destination: Path) -> None:
    """Write representative files for one git-archive header path."""
    relative_paths = {
        "bindings/c/include": ("mpmc/mpmc.h",),
        "bindings/cpp/include": ("mpmc/mpmc.hpp",),
        "LICENSE": ("",),
        "NOTICE": ("",),
        "README.md": ("",),
        "CHANGELOG.md": ("",),
        "CONTRIBUTING.md": ("",),
        "RELEASING.md": ("",),
        "SECURITY.md": ("",),
        "docs": ("operations/coverage.md",),
    }[path]
    for relative in relative_paths:
        target = destination / path
        if relative:
            target = target / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(f"{path}\n", encoding="utf-8")


def _write_source_archive(
    _commit: str,
    output: Path,
    _prefix: str,
    _paths: tuple[str, ...],
) -> None:
    """Write a deterministic source archive for the packaging fixture."""
    output.write_bytes(b"source")


def _write_headers_archive(_commit: str, output: Path, _prefix: str) -> None:
    """Write a deterministic headers archive for the packaging fixture."""
    output.write_bytes(b"headers")


def _selftest_archives() -> None:
    """Exercise source, headers, and extraction archive assembly."""
    module = sys.modules[__name__]
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        existing = root / "existing.tar.gz"
        existing.write_bytes(b"old")
        with mock.patch.object(module, "_run", side_effect=_write_archive_fixture):
            _archive("abc", existing, "prefix", ())
            _archive("abc", root / "missing.tar.gz", "prefix", ())
        _selftest_check(existing.read_bytes() == b"archive", "source archive overwrite")
        _selftest_check(
            (root / "missing.tar.gz").read_bytes() == b"archive",
            "source archive create",
        )

        tar_bytes = _tar_fixture()
        first = root / "extract"
        first.mkdir()
        with mock.patch.object(module, "_run_bytes", return_value=tar_bytes):
            _extract_git("abc", "src", first)
        _selftest_check(
            (first / "sample.txt").read_text(encoding="utf-8") == "payload\n",
            "filtered extraction",
        )
        second = root / "fallback"
        second.mkdir()
        with (
            mock.patch.object(module, "_run_bytes", return_value=tar_bytes),
            mock.patch.object(tarfile.TarFile, "extractall", _fallback_extract),
        ):
            _extract_git("abc", "src", second)
        _selftest_check(
            (second / "sample.txt").read_text(encoding="utf-8") == "payload\n",
            "fallback extraction",
        )

        headers = root / "headers.tar.gz"
        headers.write_bytes(b"old")
        with mock.patch.object(
            module, "_extract_git", side_effect=_write_header_fixture
        ):
            _headers_archive("abc", headers, "prefix")
            _headers_archive("abc", root / "new-headers.tar.gz", "prefix")
        with tarfile.open(headers, "r:gz") as archive:
            names = set(archive.getnames())
            _selftest_check(
                "prefix/include/mpmc/mpmc.h" in names,
                "headers archive C include",
            )
            _selftest_check(
                "prefix/include/mpmc/mpmc.hpp" in names,
                "headers archive C++ include",
            )
            _selftest_check("prefix/LICENSE" in names, "headers archive license")
            _selftest_check(
                "prefix/docs/operations/coverage.md" in names,
                "headers archive docs",
            )
        _selftest_check(
            (root / "new-headers.tar.gz").is_file(),
            "headers archive create",
        )


def _selftest_packaging() -> None:
    """Exercise package_release checksums and printed artifact names."""
    module = sys.modules[__name__]
    with tempfile.TemporaryDirectory() as temporary:
        destination = Path(temporary) / "dist"
        with (
            mock.patch.object(
                module,
                "validate_tag",
                return_value=("1.2.3", "abc"),
            ),
            mock.patch.object(module, "_archive", side_effect=_write_source_archive),
            mock.patch.object(
                module,
                "_headers_archive",
                side_effect=_write_headers_archive,
            ),
        ):
            package_release("v1.2.3", str(destination))
        source = destination / "mpmc-lean-1.2.3.tar.gz"
        headers = destination / "mpmc-lean-1.2.3-headers.tar.gz"
        _selftest_check(source.read_bytes() == b"source", "source package")
        _selftest_check(headers.read_bytes() == b"headers", "headers package")
        checksum = (destination / "SHA256SUMS").read_text(encoding="ascii")
        _selftest_check(
            f"{hashlib.sha256(b'source').hexdigest()}  {source.name}\n" in checksum,
            "source checksum",
        )
        _selftest_check(
            f"{hashlib.sha256(b'headers').hexdigest()}  {headers.name}\n" in checksum,
            "headers checksum",
        )


def _selftest_publication() -> None:
    """Exercise publication checkout success and every failure mode."""
    module = sys.modules[__name__]

    def success() -> None:
        with (
            mock.patch.object(
                module,
                "validate_tag",
                return_value=("1.2.3", "abc"),
            ),
            mock.patch.object(module, "_commit_file", return_value="manifest"),
            mock.patch.object(module, "_git", side_effect=["abc", ""]),
        ):
            check_publication_checkout("v1.2.3")

    success()
    with (
        mock.patch.object(
            module,
            "validate_tag",
            return_value=("1.2.3", "abc"),
        ),
        mock.patch.object(
            module,
            "_commit_file",
            side_effect=ReleaseError("missing"),
        ),
    ):
        _expect_release_error(
            lambda: check_publication_checkout("v1.2.3"),
            "tag v1.2.3 has no bindings/rust/Cargo.toml",
        )
    with (
        mock.patch.object(
            module,
            "validate_tag",
            return_value=("1.2.3", "abc"),
        ),
        mock.patch.object(module, "_commit_file", return_value="manifest"),
        mock.patch.object(module, "_git", return_value="other"),
    ):
        _expect_release_error(
            lambda: check_publication_checkout("v1.2.3"),
            "HEAD is other, expected tagged commit abc",
        )
    with (
        mock.patch.object(
            module,
            "validate_tag",
            return_value=("1.2.3", "abc"),
        ),
        mock.patch.object(module, "_commit_file", return_value="manifest"),
        mock.patch.object(module, "_git", side_effect=["abc", " M file"]),
    ):
        _expect_release_error(
            lambda: check_publication_checkout("v1.2.3"),
            "working tree is not clean; commit or discard changes before publishing",
        )


def _selftest_dispatch() -> None:
    """Exercise every dispatch branch, including the unknown command."""
    module = sys.modules[__name__]
    parser = _build_parser()
    arguments = parser.parse_args(["check", "v1.2.3"])
    _selftest_check(arguments.command == "check", "parser selects check")

    with mock.patch.object(module, "validate_tag", return_value=("1.2.3", "abc")):
        _dispatch(argparse.Namespace(command="check", tag="v1.2.3"))

    with tempfile.TemporaryDirectory() as temporary:
        output = Path(temporary) / "notes" / "release.md"
        with mock.patch.object(module, "release_notes", return_value="notes"):
            _dispatch(
                argparse.Namespace(
                    command="notes",
                    tag="v1.2.3",
                    output=str(output),
                )
            )
        _selftest_check(
            output.read_text(encoding="utf-8") == "notes",
            "notes dispatch",
        )

    with mock.patch.object(module, "package_release"):
        _dispatch(
            argparse.Namespace(
                command="package",
                tag="v1.2.3",
                destination="dist",
            )
        )
    with mock.patch.object(module, "check_publication_checkout"):
        _dispatch(
            argparse.Namespace(
                command="publish-check",
                tag="v1.2.3",
            )
        )
    _expect_release_error(
        lambda: _dispatch(argparse.Namespace(command="bogus")),
        "unknown command: bogus",
    )


def _selftest_main() -> None:
    """Exercise main success, mapped failure, and missing command paths."""
    module = sys.modules[__name__]
    with (
        mock.patch.object(sys, "argv", ["release.py", "check", "v1.2.3"]),
        mock.patch.object(module, "_dispatch"),
    ):
        _selftest_check(main() == 0, "main success")
    with (
        mock.patch.object(sys, "argv", ["release.py", "check", "v1.2.3"]),
        mock.patch.object(module, "_dispatch", side_effect=ReleaseError("boom")),
        redirect_stderr(io.StringIO()) as errors,
    ):
        _selftest_check(main() == 1, "main mapped failure")
    _selftest_check("error: boom" in errors.getvalue(), "main error output")
    with (
        mock.patch.object(sys, "argv", ["release.py"]),
        redirect_stderr(io.StringIO()),
    ):
        exit_code: int | str | None = None
        try:
            main()
        except SystemExit as error:
            exit_code = error.code
        _selftest_check(
            exit_code == 2,  # noqa: PLR2004 - argparse's missing-argument status
            "main missing command",
        )


def _selftest() -> int:
    """Exercise release helpers with in-memory fixtures."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        importlib.import_module("release")
    finally:
        sys.path.pop(0)
    _selftest_version_parsers()
    _selftest_tag_checks()
    _selftest_validate()
    _selftest_runs()
    _selftest_archives()
    _selftest_packaging()
    _selftest_publication()
    _selftest_dispatch()
    _selftest_main()
    _expect_release_error(
        lambda: _selftest_check(False, "x"),  # noqa: FBT003 - probe literal
        "release selftest: x",
    )
    print("release selftest: ok", file=sys.stderr)  # noqa: T201 - CLI output
    return 0


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Validate and package a tagged mpmc-lean release."
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run in-memory release fixture checks",
    )
    subparsers = parser.add_subparsers(dest="command")

    check = subparsers.add_parser(
        "check", help="validate a tag and print its numeric version"
    )
    check.add_argument("tag")

    notes = subparsers.add_parser("notes", help="write release notes for a tag")
    notes.add_argument("tag")
    notes.add_argument("output")

    package = subparsers.add_parser(
        "package", help="write source, headers, and checksum archives"
    )
    package.add_argument("tag")
    package.add_argument("destination")

    publish_check = subparsers.add_parser(
        "publish-check",
        help="require a clean checkout at an exact release tag",
    )
    publish_check.add_argument("tag")
    return parser


def _dispatch(arguments: argparse.Namespace) -> None:
    if arguments.command == "check":
        version, commit = validate_tag(arguments.tag)
        print(f"tag {arguments.tag} -> {commit} ({version})", file=sys.stderr)  # noqa: T201 - CLI output
        print(version)  # noqa: T201 - CLI output
    elif arguments.command == "notes":
        output = Path(arguments.output)
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_bytes(release_notes(arguments.tag).encode("utf-8"))
    elif arguments.command == "package":
        package_release(arguments.tag, arguments.destination)
    elif arguments.command == "publish-check":
        check_publication_checkout(arguments.tag)
    else:
        msg = f"unknown command: {arguments.command}"
        raise ReleaseError(msg)


def main() -> int:
    """Dispatch the release subcommand and map ReleaseError to exit status 1."""
    parser = _build_parser()
    arguments = parser.parse_args()
    if arguments.selftest:
        return _selftest()
    if arguments.command is None:
        parser.error("the following arguments are required: command")
    try:
        _dispatch(arguments)
    except ReleaseError as error:
        print(f"error: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
