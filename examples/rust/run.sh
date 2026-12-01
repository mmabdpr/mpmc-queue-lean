#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Runs one Rust example.  Bazel passes the binary's runfiles-relative path
# (from `$(rootpath :<binary>)`) as `$1`; the generated test wrapper has
# already changed directory to the workspace runfiles root.
set -euo pipefail

exec "$1"
