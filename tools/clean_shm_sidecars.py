#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Audit orphaned mpmc POSIX-shm sidecar pairs.

This is offline inspection, not a library lifecycle change. It scans the
production anchor directory for `<key>.live` / `<key>.lock` pairs whose key
matches `m[0-9a-f]+` and reports whether the POSIX shm object `/<key>` is
present in this IPC namespace.

The tool is deliberately audit-only, including `--apply`. A POSIX shm name is
namespace-local, so an absent name in this namespace does not prove that the
same sidecar key has no live object in another IPC namespace sharing the
anchor. Removing the .live record would destroy the identity witness for that
object. Deletion therefore requires manual confirmation outside this tool.

Safety rules:
  * Never unlink a sidecar.
  * Never unlink a sidecar that is still locked by a live channel. The C
    library holds `.live` EX while creating and `.live` SH for the lifetime of
    an open handle, and `.lock` EX during namespace operations; a nonblocking
    exclusive flock on both files is therefore an active-holder check.
  * Refuse symlinks, non-regular files, and files not owned by the current
    user.
  * Require both sidecars to exist; a lone file is reported, not deleted.

Exit status is 1 when an inspection or unlink error occurred, 0 otherwise
(a dry-run with removable pairs exits 0).
"""

from __future__ import annotations

import argparse
import ctypes
import errno
import fcntl
import os
import pwd
import re
import stat
import sys
from collections.abc import Callable
from pathlib import Path
from typing import TypedDict

KEY_RE = re.compile(r"^m[0-9a-f]+$")

# shm_open(name, flags, mode) from the C library.
ShmOpen = Callable[[bytes, int, int], int]


class SidecarStatus(TypedDict):
    """The inspection result for one `<key>.live` / `<key>.lock` pair."""

    key: str
    live: Path
    lock: Path
    outcome: str
    error: str


def default_anchor_dir() -> Path:
    """Return the per-user production anchor directory for this platform."""
    # The C library resolves the anchor from the effective user, not from
    # $HOME. Use the same passwd entry so a root/sudo environment cannot point
    # the cleaner at a different user's sidecars.
    try:
        home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
    except (KeyError, OSError):
        home = Path.home()
    if sys.platform == "darwin":
        return home / "Library" / "Application Support" / "mpmc"
    if sys.platform.startswith("linux"):
        return home / ".mpmc"
    msg = "unsupported platform: use --anchor-dir to name the production anchor"
    raise SystemExit(msg)


def load_shm_open() -> ShmOpen | None:
    """Return ctypes shm_open, or None if the C library has no symbol."""
    candidates = [None, "librt.so.1", "librt.so", "rt"]
    for candidate in candidates:
        try:
            library = ctypes.CDLL(candidate, use_errno=True)
        except OSError:
            continue
        try:
            function = library.shm_open
        except AttributeError:
            continue
        function.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_uint]
        function.restype = ctypes.c_int
        return function
    return None


def shm_object_status(shm_open: ShmOpen | None, key: str) -> tuple[str, str]:
    """Return (state, detail); state is 'exists', 'absent', or 'error'."""
    if shm_open is None:
        return "error", "shm_open is not available in the C library"
    name = ("/" + key).encode("utf-8")
    file_descriptor = shm_open(name, os.O_RDONLY, 0)
    if file_descriptor >= 0:
        os.close(file_descriptor)
        return "exists", ""
    error = ctypes.get_errno()
    if error == errno.ENOENT:
        return "absent", ""
    return "error", f"shm_open(/{key}): {os.strerror(error)}"


def _open_sidecar(path: Path) -> tuple[int | None, str]:
    """Open one sidecar without following symlinks, or return the OS error."""
    flags = os.O_RDWR
    flags |= getattr(os, "O_NOFOLLOW", 0)
    flags |= getattr(os, "O_CLOEXEC", 0)
    try:
        return os.open(path, flags), ""
    except OSError as error:
        return None, f"open {path}: {error}"


def _verify_sidecar(file_descriptor: int, path: Path) -> str:
    """Lock the descriptor and confirm it still names the same safe sidecar."""
    try:
        fcntl.flock(file_descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        return "active"
    except OSError as error:
        return f"lock {path}: {error}"
    try:
        info = os.fstat(file_descriptor)
    except OSError as error:
        return f"lock {path}: {error}"
    try:
        current = path.stat(follow_symlinks=False)
    except OSError as error:
        return f"stat {path}: {error}"
    reason = ""
    if not stat.S_ISREG(info.st_mode):
        reason = f"{path}: not a regular file"
    elif info.st_uid != os.geteuid():
        reason = f"{path}: not owned by the current user"
    elif (current.st_dev, current.st_ino) != (info.st_dev, info.st_ino):
        reason = f"{path}: path changed after open"
    return reason


def lock_sidecar(path: Path) -> tuple[int | None, str]:
    """Open and exclusively flock `path` without blocking.

    Returns (fd, "") on success or (None, reason) when the file is active,
    changed, or unsafe.
    """
    file_descriptor, error = _open_sidecar(path)
    if file_descriptor is None:
        return None, error
    error = _verify_sidecar(file_descriptor, path)
    if error:
        os.close(file_descriptor)
        return None, error
    return file_descriptor, ""


def inspect_pair(anchor: Path, key: str, shm_open: ShmOpen) -> SidecarStatus:
    """Inspect one sidecar pair and classify whether its shm object exists."""
    live = anchor / f"{key}.live"
    lock = anchor / f"{key}.lock"
    result: SidecarStatus = {
        "key": key,
        "live": live,
        "lock": lock,
        "outcome": "",
        "error": "",
    }
    if not live.exists() or not lock.exists():
        result["outcome"] = "incomplete"
        result["error"] = "both .live and .lock are required"
        return result
    lock_fd, lock_error = lock_sidecar(lock)
    if lock_fd is None:
        result["outcome"] = "active" if lock_error == "active" else "error"
        result["error"] = "" if lock_error == "active" else lock_error
        return result
    live_fd, live_error = lock_sidecar(live)
    if live_fd is None:
        os.close(lock_fd)
        result["outcome"] = "active" if live_error == "active" else "error"
        result["error"] = "" if live_error == "active" else live_error
        return result
    try:
        state, detail = shm_object_status(shm_open, key)
        if state == "exists":
            result["outcome"] = "shm-exists"
            return result
        if state == "error":
            result["outcome"] = "error"
            result["error"] = detail
            return result
        result["outcome"] = "would-remove"
        return result
    finally:
        os.close(live_fd)
        os.close(lock_fd)


def _requested_keys(arguments: argparse.Namespace) -> set[str] | None:
    """Return explicit keys to inspect, or None after reporting a bad input."""
    keys = set(arguments.key)
    if arguments.keys_file is not None:
        try:
            keys.update(
                line.strip()
                for line in arguments.keys_file.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.lstrip().startswith("#")
            )
        except OSError as error:
            print(f"error: cannot read {arguments.keys_file}: {error}", file=sys.stderr)  # noqa: T201 - CLI output
            return None
    for key in keys:
        if not KEY_RE.fullmatch(key):
            print(f"error: invalid sidecar key: {key}", file=sys.stderr)  # noqa: T201 - CLI output
            return None
    return keys


def _discovered_keys(
    entries: list[str], requested_keys: set[str]
) -> tuple[set[str], int] | None:
    """Return the anchor keys to inspect and the count of ignored `m*` entries."""
    keys: set[str] = set()
    ignored = 0
    for name in entries:
        match = re.fullmatch(r"(m[0-9a-f]+)\.(live|lock)", name)
        if not match:
            if name.startswith("m"):
                ignored += 1
            continue
        keys.add(match.group(1))
    if requested_keys:
        missing = sorted(requested_keys - keys)
        if missing:
            print(  # noqa: T201 - CLI output
                "error: sidecar key not found: " + ", ".join(missing),
                file=sys.stderr,
            )
            return None
        keys = set(requested_keys)
    return keys, ignored


def _inspect_keys(anchor: Path, keys: set[str], shm_open: ShmOpen) -> dict[str, int]:
    """Inspect every key, print per-pair findings, and return outcome counts."""
    counts = {
        "pairs": 0,
        "would-remove": 0,
        "removed": 0,
        "shm-exists": 0,
        "active": 0,
        "incomplete": 0,
        "error": 0,
    }
    for key in sorted(keys):
        counts["pairs"] += 1
        result = inspect_pair(anchor, key, shm_open)
        counts[result["outcome"]] = counts.get(result["outcome"], 0) + 1
        if result["outcome"] in ("would-remove", "removed"):
            print(  # noqa: T201 - CLI output
                f"{result['outcome']}: {result['live'].name} {result['lock'].name}",
                flush=True,
            )
        if result["outcome"] in ("incomplete", "error"):
            print(  # noqa: T201 - CLI output
                f"error: {key}: {result['error']}",
                file=sys.stderr,
            )
    return counts


def _anchor_entries(anchor: Path) -> list[str] | None:
    """Return the sorted entries of an existing anchor, or None after an error."""
    if not anchor.is_dir():
        print(f"error: {anchor} is not a directory", file=sys.stderr)  # noqa: T201 - CLI output
        return None
    try:
        return sorted(entry.name for entry in anchor.iterdir())
    except OSError as error:
        print(f"error: cannot list {anchor}: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return None


def _inspect_anchor(
    anchor: Path, entries: list[str], requested_keys: set[str]
) -> tuple[dict[str, int], int] | None:
    """Resolve the keys and shm_open, inspect every key, and return counts."""
    found = _discovered_keys(entries, requested_keys)
    if found is None:
        return None
    keys, ignored = found
    shm_open = load_shm_open()
    if shm_open is None:
        print(  # noqa: T201 - CLI output
            "error: shm_open is unavailable; refusing to inspect",
            file=sys.stderr,
        )
        return None
    return _inspect_keys(anchor, keys, shm_open), ignored


def _print_summary(counts: dict[str, int], ignored: int) -> None:
    """Print the final outcome counts and the audit-only reminder."""
    print(  # noqa: T201 - CLI output
        "pairs={pairs} would-remove={would-remove} removed={removed} "
        "shm-exists={shm-exists} active={active} incomplete={incomplete} "
        "errors={error} ignored={ignored}".format(ignored=ignored, **counts),
        flush=True,
    )
    if counts["would-remove"]:
        print(  # noqa: T201 - CLI output
            "audit only: these pairs are candidates for manual review; "
            "automatic unlink is disabled",
            flush=True,
        )


def main() -> int:
    """Audit the sidecar pairs under the anchor directory.

    Returns 1 when an input is invalid, the platform is unsupported, or an
    inspection failed; 0 for a clean audit, including a missing anchor.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--anchor-dir",
        type=Path,
        default=None,
        help="override the production anchor directory (testing/advanced)",
    )
    parser.add_argument(
        "--apply",
        action="store_true",
        help="refused; this tool is audit-only (see the module docstring)",
    )
    parser.add_argument(
        "--key",
        action="append",
        default=[],
        metavar="m...",
        help="inspect one explicit sidecar key; repeatable",
    )
    parser.add_argument(
        "--keys-file",
        type=Path,
        default=None,
        help="read explicit sidecar keys, one per line",
    )
    args = parser.parse_args()

    requested_keys = _requested_keys(args)
    if requested_keys is None:
        return 1
    if args.apply:
        print(  # noqa: T201 - CLI output
            "error: sidecar deletion is disabled; an absent local shm name "
            "cannot prove absence in another IPC namespace sharing the anchor. "
            "This tool is audit-only.",
            file=sys.stderr,
        )
        return 1

    anchor = args.anchor_dir if args.anchor_dir is not None else default_anchor_dir()
    anchor = anchor.expanduser()
    print(f"anchor: {anchor}", flush=True)  # noqa: T201 - CLI output
    if not anchor.exists():
        print("anchor directory does not exist; nothing to inspect", flush=True)  # noqa: T201 - CLI output
        return 0

    entries = _anchor_entries(anchor)
    if entries is None:
        return 1

    inspected = _inspect_anchor(anchor, entries, requested_keys)
    if inspected is None:
        return 1
    counts, ignored = inspected

    _print_summary(counts, ignored)
    return 1 if counts["incomplete"] or counts["error"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
