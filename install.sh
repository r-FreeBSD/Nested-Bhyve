#!/bin/sh
# Copy a finished stage/ onto the system.
# Run as root. Sources are stage/ next to this script. The bhyve prefix is
# the path build.sh recorded in stage/PREFIX, because that path is the rpath
# linked into bhyve. Do not run this script through pkexec.
set -eu

ROOT=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
STAGE=${STAGE:-$ROOT/stage}
KO="$STAGE/vmm-restore.ko"
HELPER="$STAGE/libexec/nested-vmm-load"
POLICY="$STAGE/share/polkit-1/actions/org.nestedbhyve.load.policy"
BOOT=0

if [ "$(id -u)" -ne 0 ]; then
	echo "install.sh: writes /boot/modules and the prefix from stage/PREFIX; run it as root" >&2
	exit 1
fi
if [ "${1:-}" = "--boot" ]; then
	BOOT=1
elif [ -n "${1:-}" ]; then
	echo "usage: install.sh [--boot]" >&2
	exit 2
fi

[ -f "$KO" ] || { echo "install.sh: missing $KO (run build.sh first)" >&2; exit 1; }
[ -x "$STAGE/bin/bhyve" ] || { echo "install.sh: missing $STAGE/bin/bhyve (run build.sh first)" >&2; exit 1; }
[ -x "$STAGE/bin/bhyvectl" ] || { echo "install.sh: missing $STAGE/bin/bhyvectl (run build.sh first)" >&2; exit 1; }
[ -e "$STAGE/lib/libvmmapi.so" ] || { echo "install.sh: missing $STAGE/lib/libvmmapi.so (run build.sh first)" >&2; exit 1; }
[ -f "$HELPER" ] || { echo "install.sh: missing $HELPER (run build.sh first)" >&2; exit 1; }
[ -f "$POLICY" ] || { echo "install.sh: missing $POLICY (run build.sh first)" >&2; exit 1; }
[ -f "$STAGE/PREFIX" ] || { echo "install.sh: missing $STAGE/PREFIX (run build.sh first)" >&2; exit 1; }

PREFIX=$(awk 'NR == 1 { print; exit }' "$STAGE/PREFIX")
case "$PREFIX" in
/*) ;;
*)
	echo "install.sh: stage/PREFIX is not an absolute path" >&2
	exit 1
	;;
esac
case "$PREFIX" in
*..*|*' '*|*'	'*|'')
	echo "install.sh: refusing PREFIX '$PREFIX'" >&2
	exit 1
	;;
esac

# 15.1 ships no vmm group. The module's device nodes use gid 978.
if pw groupshow vmm >/dev/null 2>&1; then
	gid=$(pw groupshow vmm | awk -F: 'NR == 1 { print $3; exit }')
	if [ "$gid" != 978 ]; then
		echo "install.sh: group vmm has gid $gid; this module uses 978" >&2
		exit 1
	fi
else
	taken=$(awk -F: '$3 == 978 { print $1; exit }' /etc/group)
	if [ -n "$taken" ]; then
		echo "install.sh: gid 978 belongs to group $taken, not vmm" >&2
		exit 1
	fi
	pw groupadd -n vmm -g 978
fi

install -d -o root -g wheel -m 755 \
	/boot/modules \
	/usr/local/libexec \
	/usr/local/share/polkit-1/actions \
	"$PREFIX/bin" \
	"$PREFIX/lib"
install -o root -g wheel -m 555 "$KO" /boot/modules/vmm-restore.ko
# Earlier versions installed into /boot/kernel, which the loader searches
# first and installkernel/freebsd-update replace. Drop that stale copy.
if [ -e /boot/kernel/vmm-restore.ko ]; then
	rm -f /boot/kernel/vmm-restore.ko
	echo "removed old /boot/kernel/vmm-restore.ko"
fi
install -o root -g wheel -m 555 "$HELPER" /usr/local/libexec/nested-vmm-load
install -o root -g wheel -m 444 "$POLICY" \
	/usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy
install -o root -g wheel -m 555 "$STAGE/bin/bhyve" "$PREFIX/bin/bhyve"
install -o root -g wheel -m 555 "$STAGE/bin/bhyvectl" "$PREFIX/bin/bhyvectl"
cp -a "$STAGE/lib"/libvmmapi.so* "$PREFIX/lib/"
chown -h root:wheel "$PREFIX/lib"/libvmmapi.so*
chmod -h 444 "$PREFIX/lib"/libvmmapi.so*

echo "installed:"
echo "  /boot/modules/vmm-restore.ko"
echo "  /usr/local/libexec/nested-vmm-load"
echo "  /usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy"
echo "  $PREFIX/bin/bhyve"
echo "  $PREFIX/bin/bhyvectl"
echo "  $PREFIX/lib/libvmmapi.so*"

if [ "$BOOT" -eq 1 ]; then
	CONF=/boot/loader.conf
	[ -f "$CONF" ] || : > "$CONF"
	for line in \
		'vmm_load="YES"' \
		'vmm_name="vmm-restore"' \
		'hw.vmm.vmx.vept_keep=1'
	do
		key=${line%%=*}
		val=${line#*=}
		# Match "key=val", "key = val" and indented forms; skip comments.
		if cur=$(awk -v key="$key" '
			{ l = $0; sub(/^[ \t]+/, "", l) }
			index(l, key) == 1 {
				r = substr(l, length(key) + 1)
				if (r !~ /^[ \t]*=/) next
				sub(/^[ \t]*=[ \t]*/, "", r); sub(/[ \t]*(#.*)?$/, "", r)
				v = r; found = 1
			}
			END { if (found) print v; exit found ? 0 : 1 }' "$CONF"); then
			if [ "$cur" = "$val" ]; then
				continue
			fi
			echo "install.sh: $CONF already sets $key to something else; not changing it" >&2
			exit 1
		fi
		printf '%s\n' "$line" >> "$CONF"
		echo "added to $CONF: $line"
	done
fi

echo "An administrator can now load the module with: sh $ROOT/load.sh"
echo "A user in group vmm runs: $PREFIX/bin/bhyve -M -o x86.nested_virt=true ..."
