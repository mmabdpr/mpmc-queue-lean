#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Install the Bazel-built C/C++ library, headers, pkg-config file, and a
# consumer-side CMake package into a prefix.  Bazel builds the repository; the
# generated CMake file only describes the installed artifact to CMake
# consumers.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
prefix="${1:-$root/stage}"
bazel_args=()
if [[ -n "${MPMC_BAZEL_ARGS:-}" ]]; then
  # Shell-style splitting is intentional: callers pass Bazel flags.
  read -r -a bazel_args <<<"$MPMC_BAZEL_ARGS"
fi

cd "$root"
bazel build ${bazel_args[@]+"${bazel_args[@]}"} //bindings/c:mpmc //bindings/c:mpmc_shared

static=""
shared=""
while IFS= read -r file; do
  case "$file" in
    */libmpmc.a) static="$root/$file" ;;
    */libmpmc_shared.so | */libmpmc_shared.dylib) shared="$root/$file" ;;
  esac
done < <(
  bazel cquery ${bazel_args[@]+"${bazel_args[@]}"} --output=files //bindings/c:mpmc
  bazel cquery ${bazel_args[@]+"${bazel_args[@]}"} --output=files //bindings/c:mpmc_shared
)

if [[ -z "$static" || ! -f "$static" ]]; then
  echo "install: could not find the Bazel static archive" >&2
  exit 1
fi
if [[ -z "$shared" || ! -f "$shared" ]]; then
  echo "install: could not find the Bazel shared library" >&2
  exit 1
fi

version="$(sed -n 's/^[[:space:]]*version[[:space:]]*=[[:space:]]*"\([0-9][0-9.]*\)".*/\1/p' MODULE.bazel | head -1)"
if [[ -z "$version" ]]; then
  echo "install: could not read the module version from MODULE.bazel" >&2
  exit 1
fi

install -d "$prefix/include/mpmc/detail" "$prefix/lib/pkgconfig" \
  "$prefix/lib/cmake/mpmc" "$prefix/share/doc/mpmc"
install -m 0644 bindings/c/include/mpmc.h "$prefix/include/mpmc.h"
install -m 0644 bindings/c/include/mpmc/shm.h "$prefix/include/mpmc/shm.h"
install -m 0644 bindings/c/include/mpmc/detail/*.h \
  bindings/c/include/mpmc/detail/*.inc "$prefix/include/mpmc/detail/"
install -m 0644 bindings/cpp/include/mpmc/shm.hpp "$prefix/include/mpmc/shm.hpp"
install -m 0644 bindings/cpp/include/mpmc/shm_fluent.hpp \
  "$prefix/include/mpmc/shm_fluent.hpp"
install -m 0644 "$static" "$prefix/lib/libmpmc.a"

case "$(uname -s)" in
  Darwin)
    install -m 0755 "$shared" "$prefix/lib/libmpmc.1.dylib"
    install_name_tool -id "@rpath/libmpmc.1.dylib" "$prefix/lib/libmpmc.1.dylib"
    ln -sfn libmpmc.1.dylib "$prefix/lib/libmpmc.dylib"
    ;;
  Linux)
    install -m 0755 "$shared" "$prefix/lib/libmpmc.so.1"
    ln -sfn libmpmc.so.1 "$prefix/lib/libmpmc.so"
    ;;
esac

machine="$(uname -m)"
case "$machine" in
  x86_64 | amd64)
    pc_cflags="-I\${includedir} -pthread -mcx16"
    pc_libs="-L\${libdir} -lmpmc -pthread -Wl,-rpath,\${libdir}"
    cmake_compile="-mcx16"
    ;;
  arm64 | aarch64)
    pc_cflags="-I\${includedir} -pthread"
    pc_libs="-L\${libdir} -lmpmc -pthread -Wl,-rpath,\${libdir}"
    cmake_compile=""
    ;;
  *)
    pc_cflags="-I\${includedir} -pthread"
    pc_libs="-L\${libdir} -lmpmc -pthread -Wl,-rpath,\${libdir}"
    cmake_compile=""
    ;;
esac
cmake_link="Threads::Threads"
if [[ "$(uname -s)" == "Linux" && "$machine" == "x86_64" ]]; then
  pc_libs="$pc_libs -latomic"
  cmake_link="Threads::Threads;atomic"
fi

# Render one tracked CMake install template.  The templates are formatted and
# parsed by gersemi in the quality gate; `# gersemi: off` marks the fixed-layout
# property blocks the formatter would reflow, and those directive lines are not
# part of the installed artifact.
render_cmake_template() {
  local template="$1" output="$2" line
  if [[ ! -f "$template" ]]; then
    echo "install: missing CMake template $template" >&2
    exit 1
  fi
  : >"$output"
  while IFS= read -r line || [[ -n "$line" ]]; do
    if [[ "$line" == *"# gersemi: off"* || "$line" == *"# gersemi: on"* ]]; then
      continue
    fi
    line="${line//@MPMC_VERSION@/$version}"
    line="${line//@MPMC_CMAKE_LINK@/$cmake_link}"
    line="${line//@MPMC_CMAKE_COMPILE@/$cmake_compile}"
    if [[ "$line" == *"@MPMC_"* ]]; then
      echo "install: unresolved placeholder in $template" >&2
      exit 1
    fi
    printf '%s\n' "$line" >>"$output"
  done <"$template"
}

cat >"$prefix/lib/pkgconfig/mpmc.pc" <<EOF
prefix=\${pcfiledir}/../..
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: mpmc
Description: Bounded MPMC queue and named shared-memory channel
Version: $version
Cflags: $pc_cflags
Libs: $pc_libs
EOF

render_cmake_template "$root/cmake/mpmcConfig.cmake.in" \
  "$prefix/lib/cmake/mpmc/mpmcConfig.cmake"
render_cmake_template "$root/cmake/mpmcConfigVersion.cmake.in" \
  "$prefix/lib/cmake/mpmc/mpmcConfigVersion.cmake"

install -m 0644 LICENSE NOTICE CHANGELOG.md CONTRIBUTING.md RELEASING.md \
  "$prefix/share/doc/mpmc/"
echo "installed mpmc $version under $prefix"
