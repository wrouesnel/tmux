#!/bin/sh
# Run a command in an Ubuntu container with the Debian packaging tools, with
# the tmux tree mounted at /src and OUT_DIR at /out. Used to build source
# packages and test-build binary packages without changing the host.
#
# Usage: tools/deb-container.sh SUITE OUT_DIR command...
set -eu
SUITE=$1
SRC=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
shift 2
case $SUITE in
noble) IMAGE=docker.io/library/ubuntu:24.04 ;;
resolute) IMAGE=docker.io/library/ubuntu:26.04 ;;
*) IMAGE=docker.io/library/ubuntu:$SUITE ;;
esac
exec podman run --rm -i -v "$SRC:/src:ro" -v "$OUT:/out" \
	-e DEBIAN_FRONTEND=noninteractive "$IMAGE" sh -euc '
	apt-get update -qq >/dev/null
	apt-get install -qq -y --no-install-recommends dpkg-dev debhelper \
	    devscripts git ca-certificates >/dev/null
	git config --global --add safe.directory "*"
	'"$*"
