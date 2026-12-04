#!/bin/sh
# Build the static release assets for the current commit in Alpine (musl)
# containers with podman: tmux-<resumable_version>-linux-<arch>.gz for amd64
# and arm64, plus SHA256SUMS. arm64 needs qemu-user binfmt on an amd64 host.
#
# Usage: tools/build-release.sh OUT_DIR [arch...]
#
# Sign afterwards: gpg --armor --detach-sign --local-user <key> OUT_DIR/SHA256SUMS
set -eu

[ $# -ge 1 ] || { echo "usage: $0 OUT_DIR [amd64] [arm64]" >&2; exit 2; }
SRC=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1"
OUT=$(cd "$1" && pwd)
shift
[ $# -gt 0 ] || set -- amd64 arm64
IMAGE=${IMAGE:-docker.io/library/alpine:3.22}

VERSION=$(sed -n 's/^AC_INIT(\[tmux\], \([^)]*\))/\1/p' "$SRC/configure.ac")
RVERSION=$VERSION-r$(sed -n 's/^#define RESUMABLE_REVISION \([0-9]*\)/\1/p' "$SRC/tmux.h")
[ "$RVERSION" != "$VERSION-r" ] || { echo "no RESUMABLE_REVISION" >&2; exit 1; }

# A clean copy of the committed source.
TREE=$OUT/src
rm -rf "$TREE"
mkdir -p "$TREE" "$OUT/dl"
(cd "$SRC" && git archive HEAD) | tar -xf - -C "$TREE"

for arch in "$@"; do
	echo "building $RVERSION for $arch" >&2
	podman run --rm --arch "$arch" \
		-v "$TREE:/src:ro" -v "$OUT:/out" -e DL_DIR=/out/dl \
		-e WORK_DIR=/tmp/work -e CC=gcc "$IMAGE" sh -euc '
		apk add -q build-base curl autoconf automake pkgconf bison \
			ncurses file >/dev/null
		sh /src/tools/build-static.sh /src /tmp/out >&2
		/tmp/out/tmux -V >&2
		gzip -9n </tmp/out/tmux >/out/tmux-'"$RVERSION"'-linux-'"$arch"'.gz'
done

rm -rf "$TREE"
cd "$OUT"
sha256sum tmux-*-linux-*.gz >SHA256SUMS
cat SHA256SUMS
