#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Read the ``in_msgs`` counter from a NATS ``/varz`` response.

The broker smoke test previously consumed the response through a shell
function whose Python heredoc replaced standard input, so the parser always saw
EOF and silently reported zero.  This tracked parser reads the actual response,
requires a top-level JSON object containing a non-negative integer ``in_msgs``,
and fails closed on a malformed or incomplete response.

Usage: ``curl -fsS http://127.0.0.1:8222/varz | parse_nats_varz.py``.
``--file`` reads the response from a file instead of standard input.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import sys
import tempfile
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from collections.abc import Callable

_SELFTEST_IN_MSGS = 42
_REJECTED_DOCUMENTS = {
    "missing in_msgs": "{}",
    "string in_msgs": '{"in_msgs": "42"}',
    "boolean in_msgs": '{"in_msgs": true}',
    "negative in_msgs": '{"in_msgs": -1}',
    "fractional in_msgs": '{"in_msgs": 42.0}',
    "null in_msgs": '{"in_msgs": null}',
    "malformed JSON": '{"in_msgs":',
    "non-object document": "[42]",
}


class VarzError(Exception):
    """The response is not a usable NATS ``/varz`` document."""


def parse_in_msgs(text: str) -> int:
    """Return the non-negative ``in_msgs`` integer from a ``/varz`` document."""
    try:
        document = json.loads(text)
    except json.JSONDecodeError as error:
        msg = f"NATS /varz is not valid JSON: {error}"
        raise VarzError(msg) from error
    if not isinstance(document, dict):
        msg = "NATS /varz is not a JSON object"
        raise VarzError(msg)
    if "in_msgs" not in document:
        msg = "NATS /varz has no in_msgs field"
        raise VarzError(msg)
    value = document["in_msgs"]
    if not isinstance(value, int) or isinstance(value, bool):
        msg = f"NATS /varz in_msgs is not an integer: {value!r}"
        raise VarzError(msg)
    if value < 0:
        msg = f"NATS /varz in_msgs is negative: {value}"
        raise VarzError(msg)
    return value


def read_document(path: str | None) -> str:
    """Read the response from ``path``, or from standard input when omitted."""
    if path is None:
        return sys.stdin.read()
    try:
        return Path(path).read_text(encoding="utf-8")
    except OSError as error:
        msg = f"could not read NATS /varz response {path!r}: {error}"
        raise VarzError(msg) from error


def _require(condition: object, message: str) -> None:
    """Raise a self-test failure when one condition does not hold."""
    if not condition:
        raise VarzError(message)


def _expect_varz_error(action: Callable[[], object], label: str) -> None:
    """Require one fixture action to fail with a NATS /varz error."""
    try:
        action()
    except VarzError:
        return
    msg = f"selftest accepted {label}"
    raise VarzError(msg)


def _document_failures() -> list[str]:
    """Exercise the accepted and rejected response shapes."""
    failures: list[str] = []
    accepted = {"in_msgs": _SELFTEST_IN_MSGS}
    try:
        if parse_in_msgs(json.dumps(accepted)) != _SELFTEST_IN_MSGS:
            failures.append("valid in_msgs response returned the wrong value")
    except VarzError as error:
        failures.append(f"valid in_msgs response was rejected: {error}")
    for label, text in _REJECTED_DOCUMENTS.items():
        try:
            parse_in_msgs(text)
        except VarzError:
            continue
        failures.append(f"{label} was accepted")
    return failures


def _report_failures(failures: list[str]) -> int:
    """Print self-test failures, or the success message when none remain."""
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "nats-varz selftest: ok (valid in_msgs, missing/string/bool/negative/"
        "fractional/null values, malformed JSON, non-object document, CLI)"
    )
    return 0


def _selftest_failure_paths() -> None:
    """Prove the self-test detects wrong values and reports failures."""
    original_parse = globals()["parse_in_msgs"]
    try:

        def wrong_value(_text: str) -> int:
            return 0

        globals()["parse_in_msgs"] = wrong_value
        failures = _document_failures()
        _require(
            len(failures) == 1 + len(_REJECTED_DOCUMENTS),
            f"wrong-value failures were {failures!r}",
        )
        _require(
            failures[0] == "valid in_msgs response returned the wrong value",
            f"the wrong-value failure was {failures[0]!r}",
        )

        def raising_parse(_text: str) -> int:
            msg = "fixture failure"
            raise VarzError(msg)

        globals()["parse_in_msgs"] = raising_parse
        failures = _document_failures()
        _require(
            failures == ["valid in_msgs response was rejected: fixture failure"],
            f"rejection failures were {failures!r}",
        )

        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            _require(_report_failures(["fixture failure"]) == 1, "report status")
        _require(
            stderr.getvalue() == "selftest: fixture failure\n",
            f"failure report was {stderr.getvalue()!r}",
        )

        unmet = False
        _expect_varz_error(
            lambda: _require(unmet, "fixture requirement"),
            "an unmet requirement",
        )
        _expect_varz_error(
            lambda: _expect_varz_error(lambda: None, "a no-op"),
            "the error-expectation helper",
        )
    finally:
        globals()["parse_in_msgs"] = original_parse


def _selftest_cli() -> None:
    """Exercise the stdin, file, and rejected command-line paths."""
    original_stdin = sys.stdin
    try:
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            sys.stdin = io.StringIO('{"in_msgs": 7}')
            _require(main([]) == 0, "the stdin CLI failed")
        _require(stdout.getvalue() == "7\n", f"stdin output was {stdout.getvalue()!r}")

        with tempfile.TemporaryDirectory(prefix="mpmc-varz-selftest.") as directory:
            path = Path(directory) / "varz.json"
            path.write_text('{"in_msgs": 9}', encoding="utf-8")
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                _require(main(["--file", str(path)]) == 0, "the file CLI failed")
            _require(
                stdout.getvalue() == "9\n",
                f"file output was {stdout.getvalue()!r}",
            )
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                _require(
                    main(["--file", str(Path(directory) / "missing.json")]) == 1,
                    "a missing file was accepted",
                )
            _require(
                "could not read NATS /varz response" in stderr.getvalue(),
                f"missing-file error was {stderr.getvalue()!r}",
            )

        sys.stdin = io.StringIO('{"in_msgs": -1}')
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            _require(main([]) == 1, "a negative counter was accepted")
        _require(
            "negative" in stderr.getvalue(),
            f"negative-counter error was {stderr.getvalue()!r}",
        )
    finally:
        sys.stdin = original_stdin


def _selftest() -> int:
    """Exercise the accepted and rejected response shapes."""
    failures = _document_failures()
    _selftest_failure_paths()
    _selftest_cli()
    return _report_failures(failures)


def main(argv: list[str] | None = None) -> int:
    """Print the NATS ``in_msgs`` counter, or run the offline self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--file",
        help="read the /varz response from this file instead of standard input",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline parser self-test",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return _selftest()
    try:
        value = parse_in_msgs(read_document(args.file))
    except VarzError as error:
        print(f"nats-varz: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(value)  # noqa: T201 - CLI output
    return 0


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    raise SystemExit(main())
