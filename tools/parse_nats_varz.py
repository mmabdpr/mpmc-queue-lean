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
import json
import sys
from pathlib import Path

_SELFTEST_IN_MSGS = 42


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


def _selftest() -> int:
    """Exercise the accepted and rejected response shapes."""
    failures: list[str] = []
    accepted = {"in_msgs": _SELFTEST_IN_MSGS}
    try:
        if parse_in_msgs(json.dumps(accepted)) != _SELFTEST_IN_MSGS:
            failures.append("valid in_msgs response returned the wrong value")
    except VarzError as error:
        failures.append(f"valid in_msgs response was rejected: {error}")
    rejected = {
        "missing in_msgs": "{}",
        "string in_msgs": '{"in_msgs": "42"}',
        "boolean in_msgs": '{"in_msgs": true}',
        "negative in_msgs": '{"in_msgs": -1}',
        "fractional in_msgs": '{"in_msgs": 42.0}',
        "null in_msgs": '{"in_msgs": null}',
        "malformed JSON": '{"in_msgs":',
        "non-object document": "[42]",
    }
    for label, text in rejected.items():
        try:
            parse_in_msgs(text)
        except VarzError:
            continue
        failures.append(f"{label} was accepted")
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "nats-varz selftest: ok (valid in_msgs, missing/string/bool/negative/"
        "fractional/null values, malformed JSON, non-object document)"
    )
    return 0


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


if __name__ == "__main__":
    raise SystemExit(main())
