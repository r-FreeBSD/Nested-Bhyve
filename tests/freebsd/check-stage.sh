#!/bin/sh
# Checks on a finished stage/ on a FreeBSD 15.1 host, after build.sh.
# Never loads the module and never installs anything.
#
#   sh tests/freebsd/check-stage.sh            (as any user)
#
# Run as root it also checks that the helper refuses bad arguments; those
# checks happen before the helper calls kldload, so nothing is loaded.
set -u

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
STAGE=${STAGE:-$ROOT/stage}
KERNEL=${KERNEL:-$(sysctl -n kern.bootfile)}
fail=0
ok() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n' "$1"; fail=1; }

for f in vmm-restore.ko bin/bhyve bin/bhyvectl lib/libvmmapi.so \
    libexec/nested-vmm-load share/polkit-1/actions/org.nestedbhyve.load.policy \
    PREFIX; do
	[ -e "$STAGE/$f" ] && ok "stage/$f present" || bad "stage/$f missing"
done

# Every symbol the module needs must be exported by the running kernel or
# by the module itself. Missing ones make kldload fail with "Unsupported
# file type" / "link_elf_obj: symbol ... undefined".
KO=$STAGE/vmm-restore.ko
if [ -f "$KO" ]; then
	tmp=$(mktemp -d)
	nm -u "$KO" | awk '{print $NF}' | sort -u > "$tmp/need"
	nm -D --defined-only "$KERNEL" 2>/dev/null | awk '{print $NF}' > "$tmp/have"
	nm --defined-only "$KERNEL" 2>/dev/null | awk '{print $NF}' >> "$tmp/have"
	sort -u -o "$tmp/have" "$tmp/have"
	comm -23 "$tmp/need" "$tmp/have" > "$tmp/missing"
	if [ -s "$tmp/missing" ]; then
		bad "module needs symbols the kernel does not export:"
		sed 's/^/       /' "$tmp/missing"
	else
		ok "all $(wc -l < "$tmp/need" | tr -d ' ') undefined module symbols resolve in $KERNEL"
	fi
	readelf -n "$KO" 2>/dev/null | grep -q FreeBSD && ok "module has a FreeBSD ELF note" ||
	    printf 'note module ELF note not found (informational)\n'
	rm -rf "$tmp"
fi

# Userland links against stage/lib (rpath points at the install prefix).
for b in bhyve bhyvectl; do
	p=$STAGE/bin/$b
	[ -x "$p" ] || continue
	if LD_LIBRARY_PATH=$STAGE/lib ldd "$p" | grep -q 'not found'; then
		bad "$b has unresolved libraries"
		LD_LIBRARY_PATH=$STAGE/lib ldd "$p" | grep 'not found'
	else
		ok "$b libraries resolve"
	fi
done
if [ -x "$STAGE/bin/bhyve" ]; then
	LD_LIBRARY_PATH=$STAGE/lib "$STAGE/bin/bhyve" -h > /dev/null 2>&1
	rc=$?
	[ "$rc" -le 1 ] && ok "bhyve -h runs (rc=$rc)" || bad "bhyve -h failed (rc=$rc)"
fi
if [ -x "$STAGE/bin/bhyve" ]; then
	readelf -d "$STAGE/bin/bhyve" | grep -q "$(cat "$STAGE/PREFIX")/lib" &&
	    ok "bhyve rpath is $(cat "$STAGE/PREFIX")/lib" || bad "bhyve rpath"
fi

# Root helper: argument handling only. Every case below exits before kldload.
H=$STAGE/libexec/nested-vmm-load
if [ -x "$H" ]; then
	if [ "$(id -u)" -ne 0 ]; then
		"$H" load > /dev/null 2>&1
		[ $? -eq 1 ] && ok "helper refuses to run unprivileged" || bad "helper unprivileged exit code"
	else
		"$H" > /dev/null 2>&1
		[ $? -eq 2 ] && ok "helper rejects no arguments" || bad "helper no-arg exit code"
		"$H" unload > /dev/null 2>&1
		[ $? -eq 2 ] && ok "helper rejects 'unload'" || bad "helper 'unload' exit code"
		"$H" load extra > /dev/null 2>&1
		[ $? -eq 2 ] && ok "helper rejects extra arguments" || bad "helper extra-arg exit code"
		"$H" /boot/kernel/vmm.ko > /dev/null 2>&1
		[ $? -eq 2 ] && ok "helper rejects a path" || bad "helper path exit code"
	fi
fi

exit $fail
