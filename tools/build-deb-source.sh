#!/bin/sh
# Build a signed Debian source package of the current commit for one Ubuntu
# suite, for upload to the PPA.
#
# Usage: tools/build-deb-source.sh SUITE OUT_DIR [PPA_REVISION]
#
# The version is 1:<tmux>+r<N>-1~<suite><PPA_REVISION>. The epoch makes it
# newer than every distribution tmux, so it replaces the distribution's
# package and still satisfies packages that depend on tmux.
#
# DEB_SIGNING_KEY names the key to sign with; leave it empty to build an
# unsigned package. Its passphrase is read from the login keyring.
set -eu

[ $# -ge 2 ] || { echo "usage: $0 SUITE OUT_DIR [PPA_REVISION]" >&2; exit 2; }
SUITE=$1
SRC=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
PREV=${3:-1}

VERSION=$(sed -n 's/^AC_INIT(\[tmux\], \([^)]*\))/\1/p' "$SRC/configure.ac")
REV=$(sed -n 's/^#define RESUMABLE_REVISION \([0-9]*\)/\1/p' "$SRC/tmux.h")
UPSTREAM=$VERSION+r$REV
DEBVERSION=1:$UPSTREAM-1~$SUITE$PREV

# The same orig tarball must be used for every suite: build it once from
# the commit, with a fixed timestamp so it is reproducible.
ORIG=$OUT/tmux_$UPSTREAM.orig.tar.gz
if [ ! -f "$ORIG" ]; then
	(cd "$SRC" && git archive --format=tar --prefix="tmux-$UPSTREAM/" \
	    HEAD) | gzip -9n >"$ORIG.part"
	mv "$ORIG.part" "$ORIG"
fi

WORK=$OUT/$SUITE
rm -rf "$WORK"
mkdir -p "$WORK"
cp "$ORIG" "$WORK/"
tar -xzf "$ORIG" -C "$WORK"
TREE=$WORK/tmux-$UPSTREAM
cp -r "$SRC/packaging/debian" "$TREE/debian"

DATE=$(cd "$SRC" && git log -1 --format=%aD HEAD)
COMMIT=$(cd "$SRC" && git rev-parse --short HEAD)
cat >"$TREE/debian/changelog" <<CHANGELOG
tmux ($DEBVERSION) $SUITE; urgency=medium

  * Crash-resumable tmux $VERSION-r$REV, from
    https://github.com/wrouesnel/tmux commit $COMMIT.

 -- Will Rouesnel <wrouesnel@wrouesnel.com>  $DATE
CHANGELOG

(cd "$TREE" && dpkg-buildpackage -S -sa -d -us -uc >&2)

CHANGES=$WORK/tmux_${DEBVERSION#1:}_source.changes
if [ -n "${DEB_SIGNING_KEY:-}" ]; then
	# Unlock the key in gpg-agent with the passphrase on stdin, so it is
	# never written to a file or a command line, then sign from the agent.
	secret-tool lookup service gpg-passphrase \
	    fingerprint "$DEB_SIGNING_KEY" |
	    gpg --batch --pinentry-mode loopback --passphrase-fd 0 \
	    --local-user "$DEB_SIGNING_KEY" --sign --output /dev/null /dev/null
	debsign -k"$DEB_SIGNING_KEY" "$CHANGES" >&2
fi
echo "$CHANGES"
