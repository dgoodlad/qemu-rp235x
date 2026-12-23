#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Package a built qemu-system-arm as one release archive.
#
#   scripts/rp2350-package.sh BUILD_DIR VERSION OUT_DIR
#
# Build it first with: python3 -B tests/rp2350/check.py --build BUILD_DIR
# OUT_DIR receives VERSION-ubuntu24.04-x86_64.tar.gz and SHA256SUMS.
set -euo pipefail

if [ "$#" -ne 3 ]; then
  echo "usage: $0 BUILD_DIR VERSION OUT_DIR" >&2
  exit 2
fi
build=$(realpath "$1")
version=$2
out=$3
source=$(cd "$(dirname "$0")/.." && pwd)
name=$version-ubuntu24.04-x86_64

if [ ! -x "$build/qemu-system-arm" ]; then
  echo "$build/qemu-system-arm does not exist; build it first" >&2
  exit 1
fi

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
root=$stage/$name
mkdir -p "$root" "$out"

install -m 0755 "$build/qemu-system-arm" "$root/qemu-system-arm"
strip "$root/qemu-system-arm"
cp "$source/COPYING" "$source/COPYING.LIB" "$source/LICENSE" "$root/"

{
  echo "version: $version"
  echo "source: $(git -C "$source" rev-parse HEAD)$(git -C "$source" diff --quiet HEAD || echo ' (modified)')"
  echo "source code: https://github.com/${GITHUB_REPOSITORY:-dgoodlad/qemu-rp235x}"
  echo "Its subprojects/*.wrap files name the other source code in this binary."
  # shellcheck disable=SC1091
  echo "built on: $(. /etc/os-release && echo "$PRETTY_NAME")"
  echo
  echo "Shared libraries:"
  ldd "$root/qemu-system-arm" | sed 's/ (0x[0-9a-f]*)$//; s/^\t/  /'
} > "$root/BUILDINFO"

# The release notes tell users to install GLib, pixman and libfdt only. Their own
# dependencies come with their packages.
unexpected=$(readelf -d "$root/qemu-system-arm" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' |
  grep -Ev '^(ld-linux-x86-64|lib(c|m|z|pixman-1|fdt|glib-2\.0|gmodule-2\.0))\.so\.' || true)
if [ -n "$unexpected" ]; then
  echo "qemu-system-arm links unexpected libraries: $(echo "$unexpected" | tr '\n' ' ')" >&2
  exit 1
fi

# Fixed owners, order and times: the archive depends only on its files.
mtime=$(git -C "$source" log -1 --format=%ct)
tar -C "$stage" --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$mtime" \
  -cf - "$name" | gzip -n -9 > "$out/$name.tar.gz"
(cd "$out" && sha256sum "$name.tar.gz" > SHA256SUMS)
cat "$out/SHA256SUMS"
