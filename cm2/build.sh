#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build qemu-system-sparc and qemu-img from this tree and install them as a
# cm2-qemu installation.
#
#   cm2/build.sh BUILDDIR PREFIX
#
# BUILDDIR and PREFIX must not exist, and their parent directories must.
# The build goes to BUILDDIR. PREFIX becomes the installation of cm2
# docs/design-frontend.md section 7.4, and holds nothing else:
#
#   PREFIX/bin/qemu-system-sparc
#   PREFIX/bin/qemu-img                     from the same tree
#   PREFIX/share/cm2-qemu/openbios-sparc32  the OpenBIOS that QEMU bundles
#   PREFIX/share/cm2-qemu/vme-remote.rst    the vme-remote protocol's
#                                           specification, from the tree
#   PREFIX/share/cm2-qemu/REVISION          the cm2-qemu revision, one line
#
# The revision names this tree's commit: its hash, as "git describe
# --always --dirty" gives it with tags ignored, so a checkout that differs
# from its commit is marked "-dirty". It is "unknown" when the tree is not
# a git checkout. QEMU is configured with the package version "cm2-qemu
# REVISION", which -version prints and vme-remote names in its HELLO, so
# REVISION, -version and HELLO agree.
#
# QEMU is configured for PREFIX, relocatable, with share/cm2-qemu as its
# data directory, which it locates relative to its own binary: the
# installed QEMU finds the firmware there by name, as QEMU's qtests need,
# even after the installation has been moved. The binaries record the
# absolute paths of BUILDDIR and PREFIX, as every QEMU build does. The
# installation is assembled in a hidden directory beside PREFIX and renamed
# to PREFIX at the end, so PREFIX only ever appears complete. Needs the
# usual QEMU build tools (ninja, meson's Python, pkg-config, glib) and
# libslirp (BSD-3-Clause): QEMU is configured with --enable-slirp, so its
# user-mode network backend (-netdev user), which cm2's launcher attaches
# for an optional guest network only when asked, is always built. Install
# libslirp where pkg-config finds it.
#
# The revision names this tree only. The subprojects under subprojects/
# that configure fetches (keycodemapdb, the Berkeley softfloat sources and
# any fallback) come from the revisions and hashes their .wrap files pin,
# and are not part of it: a local edit inside one is not marked -dirty.

set -eu
unset CDPATH GIT_DIR GIT_WORK_TREE

if [ $# -ne 2 ]; then
	echo "usage: cm2/build.sh BUILDDIR PREFIX" >&2
	exit 2
fi
builddir=$1 prefix=$2
src=$(cd "$(dirname "$0")/.." && pwd -P)

fail() {
	echo "build.sh: $*" >&2
	exit 1
}

# new_path PATH: PATH made absolute; it must not exist, its parent must.
new_path() {
	if [ -e "$1" ] || [ -L "$1" ]; then
		fail "$1 exists"
	fi
	parent=$(cd "$(dirname "$1")" && pwd -P) ||
		fail "$(dirname "$1"): no such directory"
	printf '%s/%s\n' "$parent" "$(basename "$1")"
}

builddir=$(new_path "$builddir")
prefix=$(new_path "$prefix")
[ "$builddir" != "$prefix" ] || fail "BUILDDIR and PREFIX are one path"
[ -f "$src/configure" ] && [ -f "$src/hw/vme/vme-remote.c" ] ||
	fail "$src is not the cm2-qemu tree"

# The revision goes into QEMU's package version and so into HELLO's
# version field, 48 bytes (commit 7), which holds "QEMU VERSION (cm2-qemu "
# and ")" around it; so it must be short and plain, and a commit hash is
# both. Only this tree's own checkout names it, not a repository that
# merely contains the tree.
revision=unknown
top=$(git -C "$src" rev-parse --show-toplevel 2>/dev/null) || top=
if [ "$top" = "$src" ]; then
	revision=$(git -C "$src" describe --always --dirty --abbrev=12 \
	    --exclude='*') || fail "git describe failed"
fi
case $revision in
*[!0-9a-z-]*|'') fail "unexpected revision \"$revision\"" ;;
esac
fixed="QEMU $(cat "$src/VERSION") (cm2-qemu )"
limit=$((48 - ${#fixed}))
[ ${#revision} -le $limit ] ||
	fail "revision $revision is over $limit characters"

# The installation is assembled beside PREFIX, on the same file system, so
# the final mv is a rename and PREFIX only ever appears complete.
stage=$(mktemp -d "$(dirname "$prefix")/.cm2-qemu.XXXXXX")
trap 'rm -rf "$stage"' EXIT
trap 'exit 1' HUP INT TERM

mkdir "$builddir"
(
	cd "$builddir"
	"$src/configure" --target-list=sparc-softmmu \
	    --prefix="$prefix" --with-suffix=cm2-qemu --enable-relocatable \
	    --disable-docs --disable-guest-agent --disable-werror \
	    --enable-slirp \
	    --with-pkgversion="cm2-qemu $revision"
	ninja qemu-system-sparc qemu-img
)

chmod 755 "$stage"
install -d "$stage/bin" "$stage/share/cm2-qemu"
install -m 755 "$builddir/qemu-system-sparc" "$builddir/qemu-img" \
    "$stage/bin/"
install -m 644 "$src/pc-bios/openbios-sparc32" \
    "$src/docs/interop/vme-remote.rst" "$stage/share/cm2-qemu/"
printf '%s\n' "$revision" > "$stage/share/cm2-qemu/REVISION"
chmod 644 "$stage/share/cm2-qemu/REVISION"
# mv into an existing directory would move the stage inside it.
if [ -e "$prefix" ] || [ -L "$prefix" ]; then
	fail "$prefix appeared during the build"
fi
mv "$stage" "$prefix"
echo "build.sh: cm2-qemu $revision installed in $prefix"
