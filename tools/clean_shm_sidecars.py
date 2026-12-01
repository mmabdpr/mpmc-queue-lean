#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Remove orphaned mpmc POSIX-shm sidecar pairs.

This is offline cleanup, not a library lifecycle change. It scans the
production anchor directory for `<key>.live` / `<key>.lock` pairs whose key
matches `m[0-9a-f]+`, derives the POSIX shm name `/<key>`, and removes both
sidecars only when the shm object is absent (ENOENT).

Safety rules:
  * Dry-run by default; `--apply` requires explicit `--key`/`--keys-file` and
    performs the unlink. A global apply is refused because a POSIX shm name is
    namespace-local and an absent name in this namespace is not proof that
    another mount sharing the anchor has no live object.
  * Never unlink a sidecar whose shm object still exists.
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
import platform
import pwd
import re
import stat
import sys
from pathlib import Path

KEY_RE = re.compile(r"^m[0-9a-f]+$")


def default_anchor_dir() -> Path:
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
    raise SystemExit(
        "unsupported platform: use --anchor-dir to name the production anchor"
    )


def load_shm_open():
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


def shm_object_status(shm_open, key: str) -> tuple[str, str]:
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


def lock_sidecar(path: Path) -> tuple[int | None, str]:
    """Open and exclusively flock `path` without blocking.

    Returns (fd, "") on success or (None, reason) when the file is active,
    changed, or unsafe.
    """
    flags = os.O_RDWR
    flags |= getattr(os, "O_NOFOLLOW", 0)
    flags |= getattr(os, "O_CLOEXEC", 0)
    try:
        file_descriptor = os.open(path, flags)
    except OSError as error:
        return None, f"open {path}: {error}"
    try:
        try:
            fcntl.flock(file_descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            os.close(file_descriptor)
            return None, "active"
        info = os.fstat(file_descriptor)
        if not stat.S_ISREG(info.st_mode):
            os.close(file_descriptor)
            return None, f"{path}: not a regular file"
        if info.st_uid != os.geteuid():
            os.close(file_descriptor)
            return None, f"{path}: not owned by the current user"
        try:
            current = os.stat(path, follow_symlinks=False)
        except OSError as error:
            os.close(file_descriptor)
            return None, f"stat {path}: {error}"
        if (current.st_dev, current.st_ino) != (info.st_dev, info.st_ino):
            os.close(file_descriptor)
            return None, f"{path}: path changed after open"
        return file_descriptor, ""
    except OSError as error:
        os.close(file_descriptor)
        return None, f"lock {path}: {error}"


def inspect_pair(anchor: Path, key: str, shm_open,
                 apply: bool) -> dict:
    live = anchor / f"{key}.live"
    lock = anchor / f"{key}.lock"
    result = {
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
        if not apply:
            result["outcome"] = "would-remove"
            return result
        try:
            live.unlink()
            lock.unlink()
        except OSError as error:
            result["outcome"] = "error"
            result["error"] = f"unlink: {error}"
            return result
        result["outcome"] = "removed"
        return result
    finally:
        os.close(live_fd)
        os.close(lock_fd)


def main() -> int:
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
        help="unlink orphan pairs (default is a dry run; requires --key)",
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

    requested_keys = set(args.key)
    if args.keys_file is not None:
        try:
            requested_keys.update(
                line.strip()
                for line in args.keys_file.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.lstrip().startswith("#")
            )
        except OSError as error:
            print(f"error: cannot read {args.keys_file}: {error}", file=sys.stderr)
            return 1
    if args.apply and not requested_keys:
        print(
            "error: refusing a global --apply; name the sidecar keys with "
            "--key or --keys-file",
            file=sys.stderr,
        )
        return 1
    for key in requested_keys:
        if not KEY_RE.fullmatch(key):
            print(f"error: invalid sidecar key: {key}", file=sys.stderr)
            return 1

    anchor = args.anchor_dir if args.anchor_dir is not None else default_anchor_dir()
    anchor = anchor.expanduser()
    print(f"anchor: {anchor}", flush=True)
    if not anchor.exists():
        print("anchor directory does not exist; nothing to clean", flush=True)
        return 0
    if not anchor.is_dir():
        print(f"error: {anchor} is not a directory", file=sys.stderr)
        return 1

    try:
        entries = sorted(os.listdir(anchor))
    except OSError as error:
        print(f"error: cannot list {anchor}: {error}", file=sys.stderr)
        return 1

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
            print(
                "error: sidecar key not found: " + ", ".join(missing),
                file=sys.stderr,
            )
            return 1
        keys = requested_keys

    shm_open = load_shm_open()
    if shm_open is None:
        print(
            "error: shm_open is unavailable; refusing to inspect or delete",
            file=sys.stderr,
        )
        return 1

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
        result = inspect_pair(anchor, key, shm_open, args.apply)
        counts[result["outcome"]] = counts.get(result["outcome"], 0) + 1
        if result["outcome"] in ("would-remove", "removed"):
            print(
                f"{result['outcome']}: {result['live'].name} "
                f"{result['lock'].name}",
                flush=True,
            )
        if result["outcome"] in ("incomplete", "error"):
            print(
                f"error: {key}: {result['error']}",
                file=sys.stderr,
            )
    print(
        "pairs={pairs} would-remove={would-remove} removed={removed} "
        "shm-exists={shm-exists} active={active} incomplete={incomplete} "
        "errors={error} ignored={ignored}".format(ignored=ignored, **counts),
        flush=True,
    )
    if not args.apply and counts["would-remove"]:
        print("dry run: pass --apply to unlink these pairs", flush=True)
    return 1 if counts["incomplete"] or counts["error"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
