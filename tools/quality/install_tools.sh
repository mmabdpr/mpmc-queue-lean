#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
# Install the pinned source-quality tools into .quality-tools/.
#
# The versions here match the checks in tools/quality.sh.  Downloads are
# verified against the release SHA-256 values; Python and Node packages are
# installed from hash-locked dependency files.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
dest="${QUALITY_TOOLS_DIR:-$root/.quality-tools}"
bin="$dest/bin"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/mpmc-quality-tools.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

mkdir -p "$bin"

node_major=$(node -p 'process.versions.node.split(".")[0]' 2>/dev/null || echo 0)
if [ "$node_major" -lt 22 ]; then
  echo "install_tools: Node 22 or newer is required for markdownlint-cli2" >&2
  exit 1
fi

case "$(uname -s)-$(uname -m)" in
  Linux-x86_64)
    platform=linux-x86_64
    shfmt_url=https://github.com/mvdan/sh/releases/download/v3.15.0/shfmt_v3.15.0_linux_amd64
    shfmt_sha=f2492d84c0608cccadabf7b1f94f0b669352f17c5d19ecac5f1418b6835f5e41
    actionlint_url=https://github.com/rhysd/actionlint/releases/download/v1.7.12/actionlint_1.7.12_linux_amd64.tar.gz
    actionlint_sha=8aca8db96f1b94770f1b0d72b6dddcb1ebb8123cb3712530b08cc387b349a3d8
    zizmor_url=https://github.com/zizmorcore/zizmor/releases/download/v1.33.1/zizmor-x86_64-unknown-linux-gnu.tar.gz
    zizmor_sha=3e6a301c7a820a2501915f5a9de8c0486da82bdec7965f068477538a98743d43
    buildifier_url=https://github.com/bazel-contrib/buildtools/releases/download/v10.2.0/buildifier-linux-amd64
    buildifier_sha=470844069d710d0b7740e55007071c63e4d00be89a833dce5d1a91790e84dc28
    lychee_url=https://github.com/lycheeverse/lychee/releases/download/lychee-v0.24.2/lychee-x86_64-unknown-linux-gnu.tar.gz
    lychee_sha=1f4e0ef7f6554a6ed33dd7ac144fb2e1bbed98598e7af973042fc5cd43951c9a
    typos_url=https://github.com/crate-ci/typos/releases/download/v1.53.0/typos-v1.53.0-x86_64-unknown-linux-musl.tar.gz
    typos_sha=e9f7ad767336661a22b4977e929bdb8fef3d3d1ddb630e0cace651058e762681
    taplo_url=https://github.com/tamasfe/taplo/releases/download/0.10.0/taplo-linux-x86_64.gz
    taplo_sha=8fe196b894ccf9072f98d4e1013a180306e17d244830b03986ee5e8eabeb6156
    editorconfig_url=https://github.com/editorconfig-checker/editorconfig-checker/releases/download/v4.0.2/editorconfig-checker-linux-amd64.tar.gz
    editorconfig_sha=44efaef3ed14c6ab52eb87481d78e5e5c204796dccf26e2f4598a61ba17f8003
    shellcheck_url=https://github.com/koalaman/shellcheck/releases/download/v0.11.0/shellcheck-v0.11.0.linux.x86_64.tar.gz
    shellcheck_sha=b7af85e41cc99489dcc21d66c6d5f3685138f06d34651e6d34b42ec6d54fe6f6
    cargo_audit_url=https://github.com/rustsec/rustsec/releases/download/cargo-audit/v0.23.0/cargo-audit-x86_64-unknown-linux-gnu-v0.23.0.tgz
    cargo_audit_sha=b77993532b253fcbf550996d7716465ec3d734d4e74e7f87bfb65a19add0fb59
    ;;
  Linux-aarch64 | Linux-arm64)
    platform=linux-arm64
    shfmt_url=https://github.com/mvdan/sh/releases/download/v3.15.0/shfmt_v3.15.0_linux_arm64
    shfmt_sha=80d76b688845a088c186a33842ab92678de473535e8c4a52a8777d0c69bd435a
    actionlint_url=https://github.com/rhysd/actionlint/releases/download/v1.7.12/actionlint_1.7.12_linux_arm64.tar.gz
    actionlint_sha=325e971b6ba9bfa504672e29be93c24981eeb1c07576d730e9f7c8805afff0c6
    zizmor_url=https://github.com/zizmorcore/zizmor/releases/download/v1.33.1/zizmor-aarch64-unknown-linux-gnu.tar.gz
    zizmor_sha=aa487c792a7cbbe86e4f8dccd3b66de33b3b51813c090aaa0842d7ea08a3fc35
    buildifier_url=https://github.com/bazel-contrib/buildtools/releases/download/v10.2.0/buildifier-linux-arm64
    buildifier_sha=e33b41bdb36eca5dfa69647333f4f148272654b98cddcea12f38fac5ec0a00ff
    lychee_url=https://github.com/lycheeverse/lychee/releases/download/lychee-v0.24.2/lychee-aarch64-unknown-linux-gnu.tar.gz
    lychee_sha=91a7bd65685da41b90ccb9bc867a3d649a7818042dae04ff405e55a25bddee4c
    typos_url=https://github.com/crate-ci/typos/releases/download/v1.53.0/typos-v1.53.0-aarch64-unknown-linux-musl.tar.gz
    typos_sha=836dc050ba38f728ec8ed35ecb6d47d2959a8a6a9f22003c2dac0e08e605f7e6
    taplo_url=https://github.com/tamasfe/taplo/releases/download/0.10.0/taplo-linux-aarch64.gz
    taplo_sha=033681d01eec8376c3fd38fa3703c79316f5e14bb013d859943b60a07bccdcc3
    editorconfig_url=https://github.com/editorconfig-checker/editorconfig-checker/releases/download/v4.0.2/editorconfig-checker-linux-arm64.tar.gz
    editorconfig_sha=abad76da8c9950fdc2a314bcd66969172aa823e9c595fa7e3a389a91e34d025e
    shellcheck_url=https://github.com/koalaman/shellcheck/releases/download/v0.11.0/shellcheck-v0.11.0.linux.aarch64.tar.gz
    shellcheck_sha=68a8133197a50beb8803f8d42f9908d1af1c5540d4bb05fdfca8c1fa47decefc
    cargo_audit_url=https://github.com/rustsec/rustsec/releases/download/cargo-audit/v0.23.0/cargo-audit-aarch64-unknown-linux-gnu-v0.23.0.tgz
    cargo_audit_sha=00eff3158429b9629abe8748e971f29f99ee53d4cff54a25072cbb15167bdda8
    ;;
  Darwin-arm64)
    platform=darwin-arm64
    shfmt_url=https://github.com/mvdan/sh/releases/download/v3.15.0/shfmt_v3.15.0_darwin_arm64
    shfmt_sha=f47c095e05b61181986ae2043ff5025b6b7232ac194a75f519ab3f8e364653a9
    actionlint_url=https://github.com/rhysd/actionlint/releases/download/v1.7.12/actionlint_1.7.12_darwin_arm64.tar.gz
    actionlint_sha=aba9ced2dee8d27fecca3dc7feb1a7f9a52caefa1eb46f3271ea66b6e0e6953f
    zizmor_url=https://github.com/zizmorcore/zizmor/releases/download/v1.33.1/zizmor-aarch64-apple-darwin.tar.gz
    zizmor_sha=68516d45723aac36e9c87c47d56e8418009fcb919c6ceb44514d85b9d0c1c011
    buildifier_url=https://github.com/bazel-contrib/buildtools/releases/download/v10.2.0/buildifier-darwin-arm64
    buildifier_sha=d9c9c3a2826d1d8f592a9d463e62aed7f4dcacc5ab48e8de6be53c420b34b971
    lychee_url=https://github.com/lycheeverse/lychee/releases/download/lychee-v0.24.2/lychee-aarch64-apple-darwin.tar.gz
    lychee_sha=c9d3740ea2d891854d37116c9fba840f37b6e7c89d330e7db84ac333631c4977
    typos_url=https://github.com/crate-ci/typos/releases/download/v1.53.0/typos-v1.53.0-aarch64-apple-darwin.tar.gz
    typos_sha=a4877e9ec7062dcd4115a65184c31452dbdc59f06e42c81e13a2230710d92717
    taplo_url=https://github.com/tamasfe/taplo/releases/download/0.10.0/taplo-darwin-aarch64.gz
    taplo_sha=713734314c3e71894b9e77513c5349835eefbd52908445a0d73b0c7dc469347d
    editorconfig_url=https://github.com/editorconfig-checker/editorconfig-checker/releases/download/v4.0.2/editorconfig-checker-darwin-all.tar.gz
    editorconfig_sha=ff59f57717d95fc62b8e372c8051dbbb766f7d660942409a85d027b0feb2422c
    shellcheck_url=https://github.com/koalaman/shellcheck/releases/download/v0.11.0/shellcheck-v0.11.0.darwin.aarch64.tar.gz
    shellcheck_sha=339b930feb1ea764467013cc1f72d09cd6b869ebf1013296ba9055ab2ffbd26f
    cargo_audit_url=https://github.com/rustsec/rustsec/releases/download/cargo-audit/v0.23.0/cargo-audit-aarch64-apple-darwin-v0.23.0.tgz
    cargo_audit_sha=84101204e5b8013c9a8d7251766aebdef3e7fa1a3ef040cde44d65b48b8c4056
    ;;
  *)
    echo "install_tools: unsupported host $(uname -s)-$(uname -m)" >&2
    exit 1
    ;;
esac

sha256() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$@"
  else
    shasum -a 256 "$@"
  fi
}

download() {
  local url=$1 sha=$2 out=$3
  curl -fsSL "$url" -o "$out"
  printf '%s  %s\n' "$sha" "$out" | sha256 -c -
}

install_raw() {
  local url=$1 sha=$2 name=$3
  download "$url" "$sha" "$tmp/$name"
  install -m 0755 "$tmp/$name" "$bin/$name"
}

install_archive() {
  local url=$1 sha=$2 name=$3 archive=$4
  local extract="$tmp/extract-$name"
  mkdir -p "$extract"
  download "$url" "$sha" "$tmp/$archive"
  tar -xf "$tmp/$archive" -C "$extract"
  local found
  found=$(find "$extract" -type f -name "$name" -perm -u+x | head -1)
  if [ -z "$found" ]; then
    echo "install_tools: $name not found in $archive" >&2
    exit 1
  fi
  install -m 0755 "$found" "$bin/$name"
}

install_raw "$shfmt_url" "$shfmt_sha" shfmt
install_archive "$actionlint_url" "$actionlint_sha" actionlint actionlint.tar.gz
install_archive "$zizmor_url" "$zizmor_sha" zizmor zizmor.tar.gz
install_raw "$buildifier_url" "$buildifier_sha" buildifier
install_archive "$lychee_url" "$lychee_sha" lychee lychee.tar.gz
install_archive "$typos_url" "$typos_sha" typos typos.tar.gz
download "$taplo_url" "$taplo_sha" "$tmp/taplo.gz"
gunzip -c "$tmp/taplo.gz" >"$bin/taplo"
chmod 0755 "$bin/taplo"
install_archive "$editorconfig_url" "$editorconfig_sha" editorconfig-checker editorconfig-checker.tar.gz
install_archive "$shellcheck_url" "$shellcheck_sha" shellcheck shellcheck.tar.gz
install_archive "$cargo_audit_url" "$cargo_audit_sha" cargo-audit cargo-audit.tar.gz
cargo_audit_version=$("$bin/cargo-audit" --version)
if [ "$cargo_audit_version" != 'cargo-audit 0.23.0' ]; then
  echo "install_tools: cargo-audit reported '$cargo_audit_version', expected 0.23.0" >&2
  exit 1
fi
echo "cargo-audit: pinned $cargo_audit_version"

python3 -m venv "$dest/venv"
"$dest/venv/bin/pip" install --disable-pip-version-check --no-cache-dir \
  --require-hashes -r "$root/tools/quality/requirements.txt"
pip_audit_version=$("$dest/venv/bin/pip-audit" --version)
if [ "$pip_audit_version" != 'pip-audit 2.10.1' ]; then
  echo "install_tools: pip-audit reported '$pip_audit_version', expected 2.10.1" >&2
  exit 1
fi
echo "pip-audit: pinned $pip_audit_version"

mkdir -p "$dest/node"
cp "$root/tools/quality/package.json" "$root/tools/quality/package-lock.json" "$dest/node/"
(
  cd "$dest/node"
  npm ci --ignore-scripts
)

echo "installed quality tools for $platform in $dest"
