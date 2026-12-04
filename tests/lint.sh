#!/bin/sh
# Static checks that run anywhere (Linux or FreeBSD). No root, no build.
# Exit status is non-zero if any check fails.
set -u

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
fail=0
ok() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n' "$1"; fail=1; }

for s in build.sh install.sh load.sh tests/lint.sh tests/syntax-15.1.sh \
    tests/freebsd/check-stage.sh; do
	if sh -n "$ROOT/$s"; then ok "sh -n $s"; else bad "sh -n $s"; fi
done

if command -v shellcheck >/dev/null 2>&1; then
	if shellcheck -s sh -S warning "$ROOT/build.sh" "$ROOT/install.sh" \
	    "$ROOT/load.sh"; then
		ok "shellcheck"
	else
		bad "shellcheck"
	fi
else
	printf 'skip shellcheck (not installed)\n'
fi

POLICY=$ROOT/load/org.nestedbhyve.load.policy
if command -v xmllint >/dev/null 2>&1; then
	if xmllint --noout "$POLICY"; then ok "policy is well-formed XML"; else bad "policy XML"; fi
else
	printf 'skip xmllint (not installed)\n'
fi

# Privilege boundary: polkit runs only the helper, and only with "load".
grep -q '<annotate key="org.freedesktop.policykit.exec.path">/usr/local/libexec/nested-vmm-load</annotate>' "$POLICY" &&
    ok "policy exec.path is the installed helper" || bad "policy exec.path"
grep -q '<annotate key="org.freedesktop.policykit.exec.argv1">load</annotate>' "$POLICY" &&
    ok "policy argv1 is load" || bad "policy argv1"
for k in allow_any allow_inactive allow_active; do
	grep -q "<$k>auth_admin</$k>" "$POLICY" && ok "policy $k is auth_admin" || bad "policy $k"
done
if grep -v '^[[:space:]]*#' "$ROOT/build.sh" "$ROOT/install.sh" | grep -n 'pkexec'; then
	bad "build.sh/install.sh must not use pkexec"
else
	ok "no pkexec in build.sh/install.sh"
fi
grep -q '"$KO" /boot/modules/vmm-restore.ko' "$ROOT/install.sh" &&
    ok "module installs to /boot/modules" || bad "module install path"
grep -q 'exec pkexec "$HELPER" load' "$ROOT/load.sh" &&
    ok "load.sh runs only the helper with 'load'" || bad "load.sh pkexec line"

HELPER=$ROOT/load/nested-vmm-load.c
grep -q 'strcmp(argv\[1\], "load")' "$HELPER" && ok "helper accepts only 'load'" || bad "helper argument check"
if grep -nE 'kldunload|getenv|system\(|popen|exec[lv]' "$HELPER"; then
	bad "helper must not unload, read env, or exec"
else
	ok "helper has no unload/env/exec"
fi
n=$(grep -c 'sysctlbyname' "$HELPER")
[ "$n" -eq 1 ] && grep -q '"hw.vmm.vmx.vept_keep"' "$HELPER" &&
    ok "helper sets only hw.vmm.vmx.vept_keep" || bad "helper sysctl use"

# 15.1 constraints: local substitutes, not the missing kernel symbols.
SRC=$ROOT/src
grep -q 'define	GID_VMM			978' "$SRC/sys/dev/vmm/vmm_dev.c" && ok "GID_VMM 978" || bad "GID_VMM"
grep -q 'define	PRIV_VMM_CREATE		711' "$SRC/sys/dev/vmm/vmm_dev.c" && ok "PRIV_VMM_CREATE 711" || bad "PRIV_VMM_CREATE"
grep -q 'define	PRIV_VMM_DESTROY	712' "$SRC/sys/dev/vmm/vmm_dev.c" && ok "PRIV_VMM_DESTROY 712" || bad "PRIV_VMM_DESTROY"
if grep -rn 'VM_PAGE_TO_DMAP\|EXTERR_CAT_VMM' "$SRC/sys" --include='*.c' --include='*.h'; then
	bad "uses interfaces missing from 15.1"
else
	ok "no VM_PAGE_TO_DMAP / EXTERR_CAT_VMM"
fi
grep -q '0660, "vmmctl"' "$SRC/sys/dev/vmm/vmm_dev.c" && ok "/dev/vmmctl is 0660" || bad "/dev/vmmctl mode"
grep -q 'OS_REVISION=${OS_REVISION:-15}' "$ROOT/build.sh" && ok "OS_REVISION 15" || bad "OS_REVISION"

# Security fixes and scope (see README "Security"). Each line is one invariant.
X86=$SRC/sys/amd64/vmm/x86.c
NESTED=$SRC/sys/amd64/vmm/intel/vmx_nested.c
grep -q 'bhyve_id\[12\] = "bhyve bhyve ";' "$X86" &&
    ok "CPUID signature is bhyve's" || bad "CPUID signature"
grep -q '(val >> 32) == 0' "$SRC/sys/amd64/vmm/intel/vmx_msr.c" &&
    ok "TSC_AUX reserved bits rejected (FreeBSD-SA-26:84.vmm)" || bad "TSC_AUX check"
grep -q 'if (wr && !nested_msr_val_ok(idx, \*val))' "$NESTED" &&
    ok "L1 MSR-load lists are validated" || bad "nested MSR-load list validation"
grep -q 'static int nested_hcall_reg = 0;' "$NESTED" &&
    ok "hypercall recorder off by default" || bad "hypercall recorder default"
# Every sysctl handler in vmx_nested.c that returns a string dumps guest state:
# it must start with the privilege check.
missing=$(awk '
	/SYSCTL_PROC\(/ { proc = 1; buf = "" }
	proc { buf = buf $0; if ($0 ~ /\);[[:space:]]*$/) { proc = 0
		if (buf ~ /CTLTYPE_STRING/) { split(buf, a, ","); h = a[7]
		    gsub(/[[:space:]]/, "", h); want[h] = 1 } } }
	/^sysctl_[a-z0-9_]*\(SYSCTL_HANDLER_ARGS\)/ { cur = $0; sub(/\(.*/, "", cur) }
	cur != "" && /nested_diag_sysctl_priv/ { has[cur] = 1 }
	/^}/ { cur = "" }
	END { for (h in want) if (!(h in has)) print h }' "$NESTED")
[ -z "$missing" ] && ok "string sysctls in vmx_nested.c check privilege" ||
    bad "no privilege check in: $missing"
if grep -rnE 'VM_OP_F_|VM_SET_FLAGS|VM_RESET_INPLACE|VM_LAPIC_(SET|GET)_STATE|VM_LAPIC_CLEAR_IRR' \
    "$SRC/sys" "$SRC/lib" --include='*.c' --include='*.h'; then
	bad "QEMU accelerator mode is out of scope"
else
	ok "no QEMU accelerator mode"
fi
for d in sys/dev/e1000 sys/dev/mii sys/dev/usb; do
	[ ! -e "$SRC/$d" ] && ok "$d not vendored" || bad "$d is vendored (use SYSDIR)"
done

# No Italian left in comments, string literals or identifiers.
if command -v python3 >/dev/null 2>&1; then
	if python3 - "$SRC" <<'PYEOF'
import re, sys, glob
src = sys.argv[1]
W = re.compile(r"\b(della|delle|degli|dello|nella|nelle|negli|perche'|gia'|puo'|piu'|cosi'|"
               r"parere|diagnosi|radice|radici|foglia|foglie|uscita|uscite|ingresso|ingressi|"
               r"tabella|voce|voci|vecchi[oa]|nuov[oa]|episodio|anello|registratore|fermo|"
               r"riflessa|riflesse|sonda|dall'|dell'|nell'|l'L[012])\b", re.I)
I = re.compile(r"(?:^|_)(vecchi[ao]|rientro|foglie?|conteso|livello|voci?|scritture|letture|"
               r"senza|altr[oia]|tolt[oa]|attiv[oi]|liber[oa]|carica(?:to)?|stadio|valide|"
               r"codici|anello|azzera|durata|maschere|fatale|segnala|stampe)(?:_|$)", re.I)
files = []
for pat in ("sys/amd64/vmm/**/*.[ch]", "sys/dev/vmm/*.[ch]", "sys/amd64/include/*.h",
            "usr.sbin/bhyve*/**/*.c", "lib/libvmmapi/**/*.[ch]"):
    files += glob.glob(src + "/" + pat, recursive=True)
bad = 0
for p in files:
    s = open(p, errors="replace").read()
    for m in re.finditer(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"', s, re.S):
        for w in W.finditer(m.group(0)):
            print("%s:%d: %s" % (p, s.count("\n", 0, m.start() + w.start()) + 1, w.group(0)))
            bad = 1
    code = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"', ' ', s, flags=re.S)
    for t in sorted(set(re.findall(r'[A-Za-z_][A-Za-z0-9_]*', code))):
        if I.search(t):
            print("%s: identifier %s" % (p, t))
            bad = 1
sys.exit(bad)
PYEOF
	then ok "no Italian text in comments or strings"; else bad "Italian text in comments or strings"; fi
else
	printf 'skip Italian check (python3 not installed)\n'
fi

exit $fail
