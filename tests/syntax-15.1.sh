#!/bin/sh
# Compile-check every source file against FreeBSD 15.1 headers with
# gcc -fsyntax-only, on any Linux or FreeBSD machine. This finds missing
# functions, wrong prototypes, int/pointer mixups and missing headers. It
# does NOT produce a module, does not link, and does not prove the code
# works. The real build is build.sh on a FreeBSD 15.1 host.
#
#   FREEBSD_SRC=/path/to/releng-15.1  sh tests/syntax-15.1.sh
#
# Without FREEBSD_SRC a sparse, shallow clone of releng/15.1 is made in
# $WORK (default: a temporary directory).
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
T=$ROOT/src
WORK=${WORK:-$(mktemp -d)}
CC=${CC:-gcc}
BRANCH=${FREEBSD_BRANCH:-releng/15.1}

if [ -z "${FREEBSD_SRC:-}" ]; then
	FREEBSD_SRC=$WORK/freebsd-src
	if [ ! -d "$FREEBSD_SRC/.git" ]; then
		git clone -q --depth 1 --branch "$BRANCH" --filter=blob:none \
		    --sparse https://git.freebsd.org/src.git "$FREEBSD_SRC"
		git -C "$FREEBSD_SRC" sparse-checkout set \
		    sys/sys sys/bsm sys/vm sys/kern sys/conf sys/amd64 sys/x86 sys/tools \
		    sys/dev/vmm sys/dev/pci sys/dev/acpica sys/dev/io sys/dev/ic \
		    sys/dev/evdev sys/dev/nvmf sys/dev/mmc sys/dev/nvme \
		    sys/dev/virtio sys/dev/usb sys/dev/e1000 sys/dev/mii sys/isa sys/net sys/netinet \
		    sys/netinet6 sys/netgraph sys/cam sys/crypto sys/opencrypto \
		    sys/security sys/libkern sys/fs sys/geom sys/contrib/ck \
		    sys/contrib/dev/acpica sys/contrib/zlib \
		    include lib/libc lib/libutil lib/libmd lib/libcam \
		    lib/libnetgraph lib/libcapsicum lib/libcasper lib/msun/src \
		    contrib/libxo/libxo contrib/libc-vis
	fi
fi
F=$FREEBSD_SRC
S=$F/sys
printf 'FreeBSD source: %s (%s)\n' "$F" \
    "$(sed -n 's/^REVISION="\(.*\)"/\1/p' "$S/conf/newvers.sh")"

FAIL=0

# ---- kernel module -------------------------------------------------------
KB=$WORK/kbuild
rm -rf "$KB"; mkdir -p "$KB"
ln -s "$S/amd64/include" "$KB/machine"
ln -s "$S/x86/include" "$KB/x86"
( cd "$KB"
  for m in kern/bus_if.m kern/device_if.m dev/pci/pci_if.m dev/pci/pcib_if.m \
      dev/acpica/acpi_if.m; do
	awk -f "$S/tools/makeobjops.awk" "$S/$m" -h
  done
  awk -f "$S/tools/makeobjops.awk" "$T/sys/amd64/vmm/amd/ivhd_if.m" -h
  for o in -h -p -q; do awk -f "$S/tools/vnode_if.awk" "$S/kern/vnode_if.src" $o; done
  # Release GENERIC: SMP and KDTRACE_HOOKS on, INVARIANTS off.
  printf '#define SMP 1\n#define KDTRACE_HOOKS 1\n' > opt_global.h
  : > opt_acpi.h; : > opt_bhyve_snapshot.h; : > opt_ddb.h
  echo '#include <sys/stdarg.h>' > stdarg.h )

KFL="-fsyntax-only -fno-pic -fno-pie -std=gnu99 -nostdinc -D_KERNEL
 -DKLD_MODULE -DHAVE_KERNEL_OPTION_HEADERS -DVMM_KEEP_STATS
 -include $KB/opt_global.h -mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse
 -msoft-float -ffreestanding -fno-common -U__linux__ -Ulinux -U__gnu_linux__
 -D__FreeBSD__=15 -Werror=implicit-function-declaration
 -Werror=incompatible-pointer-types -Werror=int-conversion -Wno-attributes
 -Wno-address-of-packed-member -Werror=unused-function
 -Werror=unused-variable -Werror=unused-but-set-variable"
KINC="-I$T/include -I$T/sys -I$T/sys/amd64/vmm -I$T/sys/amd64/vmm/io
 -I$T/sys/amd64/vmm/intel -I$T/sys/amd64/vmm/amd -I$KB -I$S
 -I$S/contrib/ck/include"

# Exactly the SRCS of src/sys/modules/vmm/Makefile for amd64.
KSRCS="dev/vmm/vmm_dev.c dev/vmm/vmm_mem.c dev/vmm/vmm_stat.c dev/vmm/vmm_vm.c
 amd64/vmm/vmm.c amd64/vmm/vmm_dev_machdep.c amd64/vmm/vmm_instruction_emul.c
 amd64/vmm/vmm_host.c amd64/vmm/vmm_ioport.c amd64/vmm/vmm_lapic.c
 amd64/vmm/vmm_mem_machdep.c amd64/vmm/vmm_util.c amd64/vmm/x86.c
 amd64/vmm/io/iommu.c amd64/vmm/io/ppt.c amd64/vmm/io/vatpic.c
 amd64/vmm/io/vatpit.c amd64/vmm/io/vhpet.c amd64/vmm/io/vioapic.c
 amd64/vmm/io/vlapic.c amd64/vmm/io/vpmtmr.c amd64/vmm/io/vrtc.c
 amd64/vmm/intel/ept.c amd64/vmm/intel/vmcs.c amd64/vmm/intel/vmx_msr.c
 amd64/vmm/intel/vmx.c amd64/vmm/intel/vmx_nested.c amd64/vmm/intel/vmx_vept.c
 amd64/vmm/intel/vtd.c amd64/vmm/amd/vmcb.c amd64/vmm/amd/amdviiommu.c
 amd64/vmm/amd/svm.c amd64/vmm/amd/npt.c amd64/vmm/amd/ivrs_drv.c
 amd64/vmm/amd/amdvi_hw.c amd64/vmm/amd/svm_msr.c
 amd64/vmm/intel/vmx_genassym.c amd64/vmm/amd/svm_genassym.c"

for f in $KSRCS; do
	# shellcheck disable=SC2086
	if out=$($CC $KFL $KINC "$T/sys/$f" 2>&1) && ! printf '%s' "$out" | grep -q 'error'; then
		printf 'ok   kernel %s\n' "$f"
	else
		printf 'FAIL kernel %s\n%s\n' "$f" "$(printf '%s\n' "$out" | grep -E 'error' | head -5)"
		FAIL=1
	fi
done

# ---- userland: libvmmapi, bhyve, bhyvectl --------------------------------
U=$WORK/uinc
rm -rf "$U"; mkdir -p "$U/casper" "$U/libxo"
for d in sys vm net netinet netinet6 netgraph cam crypto opencrypto dev geom fs; do
	[ -d "$S/$d" ] && ln -s "$S/$d" "$U/$d"
done
ln -s "$S/amd64/include" "$U/machine"
ln -s "$S/x86/include" "$U/x86"
cp -rs "$F/include/." "$U/" 2>/dev/null || cp -r "$F/include/." "$U/"
for h in errno fcntl poll syslog ucontext sched stdint semaphore; do
	[ -f "$S/sys/$h.h" ] && ln -sf "$S/sys/$h.h" "$U/$h.h"
done
for h in lib/libutil/libutil.h lib/libutil/login_cap.h lib/libmd/md5.h \
    sys/crypto/sha2/sha256.h lib/libcam/camlib.h lib/libnetgraph/netgraph.h \
    sys/contrib/zlib/zlib.h sys/contrib/zlib/zconf.h \
    lib/libcasper/libcasper/libcasper.h lib/libcapsicum/capsicum_helpers.h \
    contrib/libc-vis/vis.h lib/msun/src/math.h; do
	[ -f "$F/$h" ] && ln -sf "$F/$h" "$U/"
done
ln -sf "$F/contrib/libxo/libxo/xo.h" "$U/libxo/xo.h"
for h in "$F"/lib/libcasper/services/cap_*/cap_*.h; do
	[ -f "$h" ] && ln -sf "$h" "$U/casper/"
done
echo '#define __FreeBSD_version 1501000' > "$U/osreldate.h"
GI=$($CC -print-file-name=include)

UFL="-fsyntax-only -std=gnu99 -nostdinc -U__linux__ -Ulinux -U__gnu_linux__
 -U__unix__ -D__FreeBSD__=15 -D__FreeBSD_cc_version=1500001 -fno-pic
 -Werror=implicit-function-declaration -Werror=incompatible-pointer-types
 -Werror=int-conversion -Wno-attributes -Wno-format"

ucheck() {	# label file flags...
	l=$1; f=$2; shift 2
	# shellcheck disable=SC2086,SC2068
	if out=$($CC $UFL $@ -I"$U" -isystem "$GI" "$f" 2>&1) && ! printf '%s' "$out" | grep -q 'error'; then
		printf 'ok   %s %s\n' "$l" "${f#"$T"/}"
	else
		printf 'FAIL %s %s\n%s\n' "$l" "${f#"$T"/}" "$(printf '%s\n' "$out" | grep -E 'error' | head -5)"
		FAIL=1
	fi
}

for f in "$T"/lib/libvmmapi/vmmapi.c "$T"/lib/libvmmapi/ppt.c "$T"/lib/libvmmapi/amd64/vmmapi_machdep.c; do
	ucheck libvmmapi "$f" -I"$T/include" -I"$T/sys" -I"$T/lib/libvmmapi"
done

# bhyve: the same include order as usr.sbin/bhyve/Makefile with SYSDIR=$S.
B=$T/usr.sbin/bhyve
BINC="-I$T/include -I$T/lib/libvmmapi -I$B -I$T/contrib/lib9p -I$T/sys -I$S
 -I$S/dev/e1000 -I$S/dev/mii -I$S/dev/usb/controller"
for f in "$B"/*.c "$B"/amd64/*.c; do
	case $f in
	*/snapshot.c) continue ;;	# only with WITH_BHYVE_SNAPSHOT (off)
	*/rfb.c) continue ;;		# needs generated OpenSSL headers
	esac
	extra=""
	[ "${f##*/}" = kernemu_dev.c ] && extra="-I$T/sys/amd64"
	# shellcheck disable=SC2086
	ucheck bhyve "$f" -DBHYVE_GDB -DGDB_LOG $BINC $extra
done

for f in "$T"/usr.sbin/bhyvectl/bhyvectl.c "$T"/usr.sbin/bhyvectl/amd64/bhyvectl_machdep.c; do
	ucheck bhyvectl "$f" -I"$T/include" -I"$T/lib/libvmmapi" -I"$T/sys" \
	    -I"$T/usr.sbin/bhyvectl" -I"$T/sys/amd64/vmm" -I"$T/usr.sbin/bhyve"
done

ucheck helper "$ROOT/load/nested-vmm-load.c"

[ "$FAIL" -eq 0 ] && echo "all syntax checks passed" || echo "some syntax checks FAILED"
exit "$FAIL"
