#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Stage the Rust crate with the exact production C sources, then exercise the
# unpacked crate with Cargo.  Cargo cannot include files outside a crate root,
# so the repository keeps the C sources in bindings/c and this script creates
# the self-contained tree used for `cargo package` / crates.io.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
keep="${MPMC_RUST_KEEP_STAGE:-0}"
if [[ -n "${MPMC_RUST_STAGE:-}" ]]; then
  work="$MPMC_RUST_STAGE"
  case "$work" in
    /*) ;;
    *) work="$PWD/$work" ;;
  esac
  if [[ -e "$work" ]]; then
    echo "package_rust: refusing to remove existing MPMC_RUST_STAGE: $work" >&2
    exit 2
  fi
else
  work="$(mktemp -d "${TMPDIR:-/tmp}/mpmc-rust.XXXXXX")"
fi

cleanup() {
  if [[ "$keep" != "1" ]]; then
    rm -rf "$work"
  fi
}
trap cleanup EXIT

mkdir -p "$work/crate/native" "$work/crate/src" "$work/crate/tests"
cp "$root/bindings/rust/Cargo.toml" "$root/bindings/rust/Cargo.lock" \
  "$root/bindings/rust/build.rs" "$work/crate/"
cp "$root/bindings/rust/README.md" "$work/crate/README.md"
cp "$root/LICENSE" "$root/NOTICE" "$root/CHANGELOG.md" "$work/crate/"
cp -R "$root/bindings/rust/src/." "$work/crate/src/"
cp -R "$root/bindings/rust/tests/." "$work/crate/tests/"
cp -R "$root/bindings/c/src" "$work/crate/native/src"
cp -R "$root/bindings/c/include" "$work/crate/native/include"

python3 - "$work/crate/Cargo.toml" <<'PY'
import re
import sys
from pathlib import Path

path = Path(sys.argv[1])
text = path.read_text()
block = '''include = [
    "Cargo.toml",
    "Cargo.lock",
    "build.rs",
    "src/**",
    "tests/**",
    "native/**",
    "README.md",
    "LICENSE",
    "NOTICE",
    "CHANGELOG.md",
]'''
if not re.search(r"^include = \[", text, re.MULTILINE):
    raise SystemExit("Cargo.toml has no include list")
text = re.sub(
    r"^include = \[.*?^\]",
    block,
    text,
    count=1,
    flags=re.MULTILINE | re.DOTALL,
)
path.write_text(text)
PY

cd "$work/crate"
cargo package --list --locked >"$work/package-list.txt"
cargo test --all-targets --locked
cargo test --release --all-targets --locked
cargo package --locked
test -f "target/package/mpmc-lean-$(sed -n 's/^version = "\([^"]*\)"$/\1/p' Cargo.toml | head -1).crate"
echo "staged crate: $work/crate"
echo "package list:"
cat "$work/package-list.txt"
