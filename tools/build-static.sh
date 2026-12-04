#!/bin/sh
# Build a fully static tmux (musl libc + libevent + ncurses + utf8proc, all
# built from source) for Linux x86_64.
#
# Usage: build-static.sh TMUX_SRC_DIR OUT_DIR
#
# Environment:
#   DL_DIR    where source tarballs are cached/downloaded (default OUT_DIR/dl)
#   WORK_DIR  scratch build tree (default OUT_DIR/work)
#   JOBS      parallel make jobs (default nproc)
#   CC        compiler (default musl-gcc; Debian/Ubuntu: apt-get install musl-tools)
#
# Needs: musl-gcc, curl, make, autoconf, automake, pkg-config, bison, and the
# build host's infocmp (used to generate ncurses' built-in fallback entries).
#
# The result is OUT_DIR/tmux. TMUX_SRC_DIR is only read (it is copied first).
set -eu

[ $# -eq 2 ] || { echo "usage: $0 TMUX_SRC_DIR OUT_DIR" >&2; exit 2; }
SRC=$(cd "$1" && pwd)
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
DL=${DL_DIR:-$OUT/dl}
WORK=${WORK_DIR:-$OUT/work}
JOBS=${JOBS:-$(nproc)}
CC=${CC:-musl-gcc}
export CC

LIBEVENT_V=2.1.12-stable
LIBEVENT_SHA=92e6de1be9ec176428fd2367677e61ceffc2ee1cb119035037a27d346b0403bb
NCURSES_V=6.5
NCURSES_SHA=136d91bc269a9a5785e5f9e980bc76ab57428f604ce3e5a5a90cebc767971cc6
UTF8PROC_V=2.10.0
UTF8PROC_SHA=6f4f1b639daa6dca9f80bc5db1233e9cbaa31a67790887106160b33ef743f136

# terminfo search path baked into ncurses ($TERMINFO and ~/.terminfo are
# still checked first). Covers Debian/Ubuntu (/etc, /lib, /usr/share),
# merged-/usr Debian (/usr/lib), Fedora/RHEL/Arch/Alpine (/usr/share, /etc).
TERMINFO_DIRS="/etc/terminfo:/lib/terminfo:/usr/lib/terminfo:/usr/share/terminfo"
# Compiled into the binary; used only if TERM is not found in the database.
FALLBACKS="tmux-256color,tmux,screen-256color,screen,xterm-256color,xterm,vt100,linux"

PREFIX=$WORK/prefix
mkdir -p "$DL" "$WORK" "$PREFIX"

fetch() { # url file sha256
	if [ ! -f "$DL/$2" ]; then
		curl -fsSL -o "$DL/$2.part" "$1"
		mv "$DL/$2.part" "$DL/$2"
	fi
	echo "$3  $DL/$2" | sha256sum -c - >/dev/null || {
		echo "checksum mismatch: $DL/$2" >&2; exit 1; }
}
unpack() { # file dir
	rm -rf "$WORK/$2"
	mkdir -p "$WORK/$2"
	tar -xzf "$DL/$1" -C "$WORK/$2" --strip-components=1
}

fetch https://github.com/libevent/libevent/releases/download/release-$LIBEVENT_V/libevent-$LIBEVENT_V.tar.gz \
	libevent-$LIBEVENT_V.tar.gz $LIBEVENT_SHA
fetch https://invisible-island.net/archives/ncurses/ncurses-$NCURSES_V.tar.gz \
	ncurses-$NCURSES_V.tar.gz $NCURSES_SHA
fetch https://github.com/JuliaStrings/utf8proc/archive/refs/tags/v$UTF8PROC_V.tar.gz \
	utf8proc-$UTF8PROC_V.tar.gz $UTF8PROC_SHA

# --- libevent ---------------------------------------------------------------
unpack libevent-$LIBEVENT_V.tar.gz libevent
(cd "$WORK/libevent" &&
	./configure --prefix="$PREFIX" --enable-static --disable-shared \
		--disable-openssl --disable-samples --disable-libevent-regress \
		--disable-debug-mode >/dev/null &&
	make -j"$JOBS" >/dev/null && make install >/dev/null)

# --- ncurses (wide, terminfo only, with built-in fallbacks) -----------------
unpack ncurses-$NCURSES_V.tar.gz ncurses
(cd "$WORK/ncurses" &&
	./configure --prefix="$PREFIX" \
		--without-shared --with-normal --without-debug \
		--without-cxx --without-cxx-binding --without-ada \
		--without-manpages --without-tests --without-progs \
		--enable-widec --with-termlib --disable-db-install \
		--disable-termcap --disable-home-terminfo \
		--with-default-terminfo-dir=/usr/share/terminfo \
		--with-terminfo-dirs="$TERMINFO_DIRS" \
		--with-fallbacks="$FALLBACKS" \
		--with-tic-path="$(command -v tic)" \
		--with-infocmp-path="$(command -v infocmp)" \
		--enable-pc-files --with-pkg-config-libdir="$PREFIX/lib/pkgconfig" \
		>/dev/null &&
	make -j"$JOBS" >/dev/null && make install >/dev/null)

# --- utf8proc ---------------------------------------------------------------
unpack utf8proc-$UTF8PROC_V.tar.gz utf8proc
(cd "$WORK/utf8proc" &&
	make CC="$CC" libutf8proc.a >/dev/null &&
	install -m644 libutf8proc.a "$PREFIX/lib/" &&
	install -m644 utf8proc.h "$PREFIX/include/")

# --- tmux -------------------------------------------------------------------
rm -rf "$WORK/tmux"
mkdir -p "$WORK/tmux"
# Copy everything except build products so an in-tree-configured source
# directory doesn't break the build (and is never modified).
(cd "$SRC" && tar -cf - --exclude=.git --exclude='*.o' --exclude=.deps \
	--exclude=./tmux --exclude=./Makefile --exclude=./config.status \
	--exclude=./config.log --exclude=./config.h --exclude=./stamp-h1 \
	--exclude=autom4te.cache .) | (cd "$WORK/tmux" && tar -xf -)
(cd "$WORK/tmux" &&
	sh autogen.sh >/dev/null 2>&1 &&
	PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig" PKG_CONFIG_PATH= \
	CPPFLAGS="-I$PREFIX/include -I$PREFIX/include/ncursesw" \
	LDFLAGS="-L$PREFIX/lib" \
	./configure --enable-static --enable-utf8proc \
		--disable-systemd --disable-utempter \
		--prefix=/usr --sysconfdir=/etc >/dev/null &&
	make -j"$JOBS" >/dev/null)

cp "$WORK/tmux/tmux" "$OUT/tmux"
strip "$OUT/tmux"
file "$OUT/tmux"
ls -l "$OUT/tmux"
"$OUT/tmux" -V
