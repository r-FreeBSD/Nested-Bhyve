#!/bin/sh
# Ask polkit to load vmm-restore and set hw.vmm.vmx.vept_keep=1.
# The privileged program is the installed helper, not this script.
set -eu

HELPER=/usr/local/libexec/nested-vmm-load

if [ "$#" -ne 0 ]; then
	echo "usage: load.sh" >&2
	exit 2
fi
[ -x "$HELPER" ] || {
	echo "load.sh: $HELPER is not installed; run install.sh as root first" >&2
	exit 1
}
command -v pkexec >/dev/null 2>&1 || {
	echo "load.sh: pkexec not found; install the polkit package" >&2
	exit 1
}

exec pkexec "$HELPER" load
