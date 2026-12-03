#!/bin/sh
# Build vmm-restore.ko, libvmmapi, bhyve, bhyvectl, and the polkit load helper.
# Output stays in stage/. install.sh is what copies it onto the system.
# Run on the FreeBSD host.
set -eu

ROOT=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
SRC=$ROOT/src
STAGE=${STAGE:-$ROOT/stage}
PREFIX=${PREFIX:-/usr/local/nested-vmm}
MAKEOBJDIRPREFIX=${MAKEOBJDIRPREFIX:-$ROOT/obj}
KERNBUILDDIR=${KERNBUILDDIR:-/usr/obj/usr/src/amd64.amd64/sys/GENERIC}
SYSDIR=${SYSDIR:-/usr/src/sys}

if [ "$(uname -s 2>/dev/null || echo not-freebsd)" != "FreeBSD" ]; then
	echo "build.sh: run this on the FreeBSD host (this machine is $(uname -s 2>/dev/null || echo unknown))" >&2
	exit 1
fi
[ "$(uname -m)" = "amd64" ] || {
	echo "build.sh: this nested VMX code is Intel/amd64 only" >&2
	exit 1
}
case "$PREFIX" in
/*) ;;
*)
	echo "build.sh: PREFIX must be an absolute path" >&2
	exit 1
	;;
esac
case "$PREFIX" in
*..*|*' '*|*'	'*)
	echo "build.sh: PREFIX must not contain '..' or whitespace" >&2
	exit 1
	;;
esac
[ -f "$SYSDIR/kern/genassym.sh" ] || {
	echo "build.sh: kernel source not found at $SYSDIR" >&2
	echo "Point SYSDIR at the sys tree that matches the running kernel." >&2
	exit 1
}
[ -f "$KERNBUILDDIR/opt_global.h" ] || {
	echo "build.sh: $KERNBUILDDIR is not a finished kernel build (no opt_global.h)" >&2
	echo "Set KERNBUILDDIR to /usr/obj/usr/src/amd64.amd64/sys/<KERNCONF> for the running kernel." >&2
	exit 1
}

export MAKESYSPATH=$SRC/share/mk
export MAKEOBJDIRPREFIX
# src.sys.env.mk would run sys/conf/newvers.sh, which this partial tree does not have.
export OS_REVISION=${OS_REVISION:-15}

JOBS=$(sysctl -n hw.ncpu)
echo "module  KERNBUILDDIR=$KERNBUILDDIR"
make -C "$SRC/sys/modules/vmm" -j"$JOBS" \
	SYSDIR="$SYSDIR" KERNBUILDDIR="$KERNBUILDDIR" DEBUG_FLAGS=-g

echo "libvmmapi"
make -C "$SRC/lib/libvmmapi" -j"$JOBS"

OBJ="$MAKEOBJDIRPREFIX$SRC/amd64.amd64"
VMAPI_OBJ=$OBJ/lib/libvmmapi
[ -e "$VMAPI_OBJ/libvmmapi.so" ] || {
	echo "build.sh: libvmmapi.so not found in $VMAPI_OBJ" >&2
	exit 1
}

# rpath is the install location, not stage/. The binary finds libvmmapi only
# after install.sh has copied it to $PREFIX/lib.
LINKFLAGS="-L$VMAPI_OBJ -Wl,-rpath,$PREFIX/lib"
echo "bhyve  PREFIX=$PREFIX"
make -C "$SRC/usr.sbin/bhyve" -j"$JOBS" SYSDIR="$SYSDIR" LDFLAGS="$LINKFLAGS"
echo "bhyvectl"
make -C "$SRC/usr.sbin/bhyvectl" -j"$JOBS" LDFLAGS="$LINKFLAGS"

mkdir -p "$STAGE/lib" "$STAGE/bin" "$STAGE/libexec" "$STAGE/share/polkit-1/actions"
cc -O2 -o "$STAGE/libexec/nested-vmm-load" "$ROOT/load/nested-vmm-load.c"
cp "$ROOT/load/org.nestedbhyve.load.policy" "$STAGE/share/polkit-1/actions/"
cp "$OBJ/sys/modules/vmm/vmm-restore.ko" "$STAGE/vmm-restore.ko"
cp "$OBJ/usr.sbin/bhyve/bhyve" "$STAGE/bin/bhyve"
cp "$OBJ/usr.sbin/bhyvectl/bhyvectl" "$STAGE/bin/bhyvectl"
cp -a "$VMAPI_OBJ"/libvmmapi.so* "$STAGE/lib/"
if [ -f "$VMAPI_OBJ/libvmmapi.a" ]; then
	cp -a "$VMAPI_OBJ/libvmmapi.a" "$STAGE/lib/"
fi
printf '%s\n' "$PREFIX" > "$STAGE/PREFIX"

echo
echo "Built into $STAGE"
echo "  vmm-restore.ko"
echo "  bin/bhyve  bin/bhyvectl  (rpath $PREFIX/lib)"
echo "  lib/libvmmapi.so*"
echo "  libexec/nested-vmm-load"
echo
echo "As root:  sh $ROOT/install.sh"
echo "Then:     sh $ROOT/load.sh"
