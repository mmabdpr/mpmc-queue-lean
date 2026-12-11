#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Pinned nightly branch-coverage lane for the Rust binding crate.
#
# The stable and CI-pinned Rust toolchains do not emit branch regions, so the
# line-coverage runner cannot report Rust branches.  This lane installs the
# exact nightly recorded in tools/quality/toolchains.env, verifies every
# download against its recorded SHA-256, and runs the same unit and integration
# tests with `-Zcoverage-options=branch`.  It then exports lcov with the
# matching llvm-cov from the same nightly and requires 100% line and branch
# coverage for bindings/rust/src.
#
# The lane writes only under .coverage/rust-branch/ and .quality-tools/.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
out=${COVERAGE_OUT:-$root/.coverage}/rust-branch
tools_dir=${QUALITY_TOOLS_DIR:-$root/.quality-tools}
nightly_dir="$tools_dir/rust-nightly"
python_bin=${PYTHON:-python3}
summary_tool="$root/tools/coverage_summary.py"
binaries_tool="$root/tools/coverage/rust_test_binaries.py"

# shellcheck source=tools/quality/toolchains.env
source "$root/tools/quality/toolchains.env"

die() {
  printf 'rust-branch: %s\n' "$*" >&2
  exit 1
}

log() {
  printf 'rust-branch: %s\n' "$*" >&2
}

run() {
  printf '+ %s\n' "$*" >&2
  "$@"
}

clean_dir() {
  rm -rf "${out:?}/$1"
  mkdir -p "$out/$1"
}

host_triple() {
  case "$(uname -s):$(uname -m)" in
    Darwin:arm64) printf '%s\n' aarch64-apple-darwin ;;
    Linux:x86_64) printf '%s\n' x86_64-unknown-linux-gnu ;;
    *)
      die "unsupported host $(uname -s) $(uname -m); the lane pins aarch64-apple-darwin and x86_64-unknown-linux-gnu"
      ;;
  esac
}

component_artifact() {
  case "$1" in
    rust | cargo | rust-std) printf '%s\n' "$1" ;;
    llvm-tools-preview) printf '%s\n' llvm-tools ;;
    *) die "unknown nightly component $1" ;;
  esac
}

# SHA-256 values come from the signed 2026-12-05 channel manifest at
# https://static.rust-lang.org/dist/2026-12-05/channel-rust-nightly.toml.
component_sha() {
  case "$triple:$1" in
    aarch64-apple-darwin:rust)
      printf '%s\n' cf2b80879f62ba8b09d9ad06d2e7f72e909bd6c31064c0c8d1c0599b3ad8ea41
      ;;
    aarch64-apple-darwin:cargo)
      printf '%s\n' d7d0f52a39ff12f9dc7ef3ffdc23328fed9e5c292307ca412f49ec89f41460db
      ;;
    aarch64-apple-darwin:rust-std)
      printf '%s\n' 2b9a351af0ae02030ced72a3eac5861157181ffa2eda5ecb76425a4f6c7f4bcd
      ;;
    aarch64-apple-darwin:llvm-tools-preview)
      printf '%s\n' 9e5db6df4e32bc17376b8e39479f60930b49ed3162b84f93054f55371a0d17c7
      ;;
    x86_64-unknown-linux-gnu:rust)
      printf '%s\n' 33dcfab5ff7b5512c9910269f1e5e464f78694318321500e391df8732d851009
      ;;
    x86_64-unknown-linux-gnu:cargo)
      printf '%s\n' 48965b4bfb7739a62d407b77e601351a22d0e6d2513cf9460bf6249ac039463e
      ;;
    x86_64-unknown-linux-gnu:rust-std)
      printf '%s\n' c8306158313f4545ed0801afa9dd2375c815747f02c806756f5602a1cae1c0a2
      ;;
    x86_64-unknown-linux-gnu:llvm-tools-preview)
      printf '%s\n' 8b3a22e0cf3cd4e310f499ab785bbfb4f663889f1ae4e7c3ad9a66ab270ef3e7
      ;;
    *)
      die "no pinned checksum for $triple/$1"
      ;;
  esac
}

sha256() {
  local file=$1
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$file" | awk '{print $1}'
  else
    shasum -a 256 "$file" | awk '{print $1}'
  fi
}

verify_sha256() {
  local expected=$1 file=$2 actual
  actual=$(sha256 "$file")
  [[ $actual == "$expected" ]] ||
    die "checksum mismatch for $file: expected $expected, found $actual"
}

verify_installed() {
  local prefix=$1 rustc_version cargo_version
  [[ -x $prefix/bin/rustc && -x $prefix/bin/cargo ]] || return 1
  [[ -x $prefix/lib/rustlib/$triple/bin/llvm-cov ]] || return 1
  [[ -x $prefix/lib/rustlib/$triple/bin/llvm-profdata ]] || return 1
  rustc_version=$("$prefix/bin/rustc" --version)
  cargo_version=$("$prefix/bin/cargo" --version)
  [[ $rustc_version == "rustc $RUST_NIGHTLY_VERSION ($RUST_NIGHTLY_COMMIT "* ]] ||
    return 1
  [[ $cargo_version == "cargo $RUST_NIGHTLY_VERSION "* ]] || return 1
}

download_component() {
  local component=$1 artifact url sha dest attempt
  artifact=$(component_artifact "$component")
  url="$nightly_base/$artifact-nightly-$triple.tar.gz"
  sha=$(component_sha "$component")
  dest="$tmp/$artifact-nightly-$triple.tar.gz"
  for attempt in 1 2 3; do
    if curl --fail --silent --show-error --location \
      --connect-timeout 20 --max-time 600 \
      --retry 2 --retry-delay 2 --retry-all-errors \
      --output "$dest" "$url"; then
      verify_sha256 "$sha" "$dest"
      return 0
    fi
    log "download attempt $attempt failed for $url"
    sleep "$attempt"
  done
  die "cannot download pinned $component for $triple"
}

install_nightly() {
  # The prefix must not end in the target triple: rustc strips that component
  # when it derives the sysroot and would resolve the wrong directory.
  local prefix="$nightly_dir/$RUST_NIGHTLY_DATE/prefix"
  local component artifact
  if verify_installed "$prefix"; then
    printf '%s\n' "$prefix/bin"
    return 0
  fi
  rm -rf "$prefix"
  tmp=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-rust-nightly.XXXXXX")
  trap 'rm -rf "$tmp"' EXIT
  for component in rust cargo rust-std llvm-tools-preview; do
    download_component "$component"
  done
  for component in rust cargo rust-std llvm-tools-preview; do
    artifact=$(component_artifact "$component")
    tar --extract --gzip "--file=$tmp/$artifact-nightly-$triple.tar.gz" \
      --directory "$tmp"
    (
      cd "$tmp/$artifact-nightly-$triple"
      ./install.sh --prefix="$prefix" --disable-ldconfig >/dev/null
    )
  done
  rm -rf "$tmp"
  trap - EXIT
  verify_installed "$prefix" ||
    die "installed nightly does not match $RUST_NIGHTLY_VERSION ($RUST_NIGHTLY_COMMIT)"
  printf '%s\n' "$prefix/bin"
}

triple=$(host_triple)
nightly_base="https://static.rust-lang.org/dist/$RUST_NIGHTLY_DATE"
nightly_bin=$(install_nightly)
llvm_bin="$nightly_dir/$RUST_NIGHTLY_DATE/prefix/lib/rustlib/$triple/bin"
llvm_cov="$llvm_bin/llvm-cov"
llvm_profdata="$llvm_bin/llvm-profdata"

log "nightly $RUST_NIGHTLY_VERSION ($RUST_NIGHTLY_COMMIT)"
"$nightly_bin/rustc" --version
"$llvm_cov" --version | head -1

clean_dir rust-branch
mkdir -p "$out/profraw" "$out/lcov" "$out/target"
export PATH="$nightly_bin:$PATH"
export CARGO_TARGET_DIR="$out/target"
export RUSTFLAGS="${RUSTFLAGS:-} -C instrument-coverage -Zcoverage-options=branch"
export LLVM_PROFILE_FILE="$out/profraw/%p-%m.profraw"

run cargo test --manifest-path "$root/bindings/rust/Cargo.toml" \
  --all-targets --locked -- --skip cross_process
run cargo test --manifest-path "$root/bindings/rust/Cargo.toml" \
  --all-targets --locked --no-run --message-format=json >"$out/build.json"
"$python_bin" "$binaries_tool" "$out/build.json" >"$out/executables.txt"

binaries=()
while IFS= read -r line; do
  binaries+=("$line")
done <"$out/executables.txt"
((${#binaries[@]})) || die "cargo produced no test executables"

profiles=("$out/profraw"/*.profraw)
[[ -e ${profiles[0]} ]] || die "cargo produced no profile data"
run "$llvm_profdata" merge -sparse "${profiles[@]}" \
  --output "$out/merged.profdata"

binary=
for binary in "${binaries[@]}"; do
  run "$llvm_cov" export -format=lcov \
    -instr-profile="$out/merged.profdata" \
    "$binary" >"$out/lcov/$(basename "$binary").info"
done

brda_records=$(awk '
  /^SF:/ { in_scope = ($0 ~ /\/bindings\/rust\/src\//) }
  in_scope && /^BRDA:/ { count += 1 }
  END { print count + 0 }
' "$out"/lcov/*.info)
((brda_records > 0)) ||
  die "lcov contains no BRDA records for bindings/rust/src"
printf 'BRDA records for bindings/rust/src: %s\n' "$brda_records"

run "$python_bin" "$summary_tool" --label rust-branch --root "$root" \
  --lcov "$out"/lcov/*.info --include '^bindings/rust/src/' \
  --require-data --min-lines 100 --min-branches 100 \
  --json "$out/summary.json" --text "$out/summary.txt"
cat "$out/summary.txt"
