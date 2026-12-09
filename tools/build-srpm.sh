#!/bin/sh
# Build the source RPM of the current commit for COPR, in a Fedora container.
#
# Usage: tools/build-srpm.sh OUT_DIR
set -eu
[ $# -eq 1 ] || { echo "usage: $0 OUT_DIR" >&2; exit 2; }
SRC=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1"
OUT=$(cd "$1" && pwd)

VERSION=$(sed -n 's/^AC_INIT(\[tmux\], \([^)]*\))/\1/p' "$SRC/configure.ac")
REV=$(sed -n 's/^#define RESUMABLE_REVISION \([0-9]*\)/\1/p' "$SRC/tmux.h")
COMMIT=$(cd "$SRC" && git rev-parse --short HEAD)
DATE=$(cd "$SRC" && LC_ALL=C git log -1 --date=format:'%a %b %d %Y' --format=%ad HEAD)

WORK=$OUT/rpmbuild
rm -rf "$WORK"
mkdir -p "$WORK/SOURCES" "$WORK/SPECS"
(cd "$SRC" && git archive --format=tar --prefix="tmux-$VERSION-r$REV/" HEAD) |
    gzip -9n >"$WORK/SOURCES/tmux-$VERSION-r$REV.tar.gz"
cp "$SRC/packaging/rpm/tmux@.service" "$SRC/packaging/rpm/README.polkit" "$SRC/packaging/rpm/tmux.tmpfiles" \
    "$WORK/SOURCES/"
sed -e "s/@VERSION@/$VERSION/g" -e "s/@REVISION@/$REV/g" \
    -e "s/@COMMIT@/$COMMIT/g" -e "s/@DATE@/$DATE/g" \
    "$SRC/packaging/rpm/tmux.spec.in" >"$WORK/SPECS/tmux.spec"

podman run --rm -v "$WORK:/root/rpmbuild" ${IMAGE:-registry.fedoraproject.org/fedora:43} \
    sh -euc 'dnf -q -y install rpm-build >/dev/null
	rpmbuild -bs --define "dist %{nil}" /root/rpmbuild/SPECS/tmux.spec' >&2
mv "$WORK"/SRPMS/*.src.rpm "$OUT/"
ls "$OUT"/*.src.rpm
