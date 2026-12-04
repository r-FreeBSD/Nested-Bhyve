/*-
 * Copyright (C) 2021-2022 Intel Corporation.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Derived from projectacrn/acrn-hypervisor (hypervisor/arch/x86/guest/vept.c).
 * ACRN's header and 3-clause license are retained.
 *
 * Copyright (c) 2026 Marietto.
 *
 * Shadow EPT for nested VMX. When the VMCS12 enables EPT, an EPT violation
 * in L2 is resolved by walking EPT12 (in L1 memory) for the L2 GPA ->
 * L1-GPA + permissions, translating the L1-GPA through EPT01
 * (pmap_extract) -> HPA, and installing a shadow leaf with permissions
 * EPT12 ∩ EPT01. The shadow EPTP (root) becomes the VMCS02's EPTP.
 *
 * A bug here silently corrupts the nested guest's memory. Limits: only 4K
 * leaves in the shadow (EPT12 large pages are mirrored at 4K for the
 * faulting address). Memtype and IPAT of RAM leaves come from EPT12,
 * except with vm.pmap.ept_ipat=1 (WB+IPAT forced); MMIO is handled
 * (passthrough BARs brought into EPT01 with vm_fault, MMIO emulated by L0
 * or by L1).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/sdt.h>
#include <sys/sysctl.h>

#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/vm_param.h>
#include <vm/vm_page.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <machine/clock.h>	/* tsc_freq */
#include <machine/vmparam.h>
#include <machine/vmm.h>
#include <dev/vmm/vmm_mem.h>
#include <machine/pte.h>

#include "vmx_cpufunc.h"
#include "vmx_controls.h"
#include "vmx.h"
#include "vmx_nested.h"
#include "ept.h"
#include "io/ppt.h"

MALLOC_DEFINE(M_VMX_VEPT, "vmx_vept", "Intel VMX nested shadow EPT");

#define	EPT_RWX		(EPT_PG_READ | EPT_PG_WRITE | EPT_PG_EXECUTE)
#define	EPT_ADDR(e)	((e) & 0x000ffffffffff000ULL)
#define	EPT_PG_AD_ENABLE	(1ULL << 6)	/* in the EPTP: enables the A/D flags (A2) */
#define	EPT_IDX(gpa, lvl)	(((gpa) >> (12 + 9 * (lvl))) & 0x1ff)

/*
 * Shadow EPT diagnostics (phase C). Question: when L1
 * executes INVEPT on a root, how many of the EPT12 tables used to build its
 * shadow translations DIFFER from the version used to build them? MEASURE
 * ONLY: the root is emptied as before regardless (31b286d).
 *
 * Per root: the EPT12 tables walked by vmx_vept_fault, with a snapshot
 * (4 KB) taken at the FIRST traversal. The snapshot is never updated until
 * the root is emptied: a later walk that finds the used entry different
 * from the snapshot counts a "mismatch during walk" (the counterexample in
 * Updating it would hide the change from a following
 * INVEPT). At INVEPT every table is re-read and the 512 entries are
 * compared: per level and per kind of change. Off by default
 * (hw.vmm.vmx.vept_diag).
 */
SYSCTL_DECL(_hw_vmm_vmx);
static int vept_diag = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_diag, CTLFLAG_RWTUN, &vept_diag, 0,
    "nested: EPT12 table diagnostics at INVEPT (0 = off)");

/*
 * veptdiag(vcpuid, eptp12, tracked tables, changed tables, changed
 * entries, scan ns) and veptdiag2(vcpuid, changed entries per level
 * (4 x 16 bits, level 0 lowest), per kind (6 x 10 bits: address,
 * permissions, page size, attributes, A/D, other), mismatches during
 * walks, unreadable | cap exceeded << 32).
 */
SDT_PROVIDER_DECLARE(vmm);
SDT_PROBE_DEFINE6(vmm, vmx, nested, veptdiag, "int", "uint64_t", "int", "int",
    "int", "uint64_t");
SDT_PROBE_DEFINE5(vmm, vmx, nested, veptdiag2, "int", "uint64_t", "uint64_t",
    "uint64_t", "uint64_t");
/* veptdiag3(vcpuid, live shadow translations in the root, i.e. the 4K
 * leaves that a B0 would keep or a B1 would have to judge) */
SDT_PROBE_DEFINE2(vmm, vmx, nested, veptdiag3, "int", "uint64_t");

/*
 * B1. With hw.vmm.vmx.vept_keep=1 (read when each
 * vCPU's nested state is created) an INVEPT no longer empties the root: it
 * re-reads the tracked EPT12 tables, invalidates in the shadow only the
 * L2-GPA ranges of the changed entries, and updates those entries in the
 * snapshots. Any doubt (ambiguous table, PML4 entry, cap, table unreadable
 * or changed between the two passes, root not keepable) empties the root
 * as before.
 *
 * TLB contract: the shadow is modified ONLY in
 * the slow path (vmx_nested_exit, vCPU FROZEN). Afterwards vm_run restarts
 * with a new vmx_run which, if in L2, executes a single-context INVEPT of
 * the shadow EPTP on the current CPU BEFORE the first entry; vmx_run runs
 * entirely under vm_run's critical_enter, so there is no migration between
 * the INVEPT and the entries. On another CPU where the vCPU had run, stale
 * translations of the same root remain, but the vCPU only re-enters there
 * through another vmx_run, i.e. through another INVEPT. Roots are per
 * vCPU. B1 never detaches the shadow's intermediate tables (it zeroes the
 * leaves): they are freed only when the root is emptied, as before B1.
 */
static int vept_keep = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_keep, CTLFLAG_RWTUN, &vept_keep, 0,
    "nested: B1, keep the shadow EPT across INVEPT (read when the "
    "nested vCPU is created)");
/*
 * A kept shadow root is marked at INVEPT and revalidated on the next L2
 * entry. Checking it only at INVEPT left the previous frame mapped if L1
 * changed EPT12 before that entry. That choice is not a tunable.
 */
static const int vept_keep_reentry = 2;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_keep_reentry, CTLFLAG_RD,
    __DECONST(int *, &vept_keep_reentry), 0,
    "nested: kept shadow EPT is revalidated on the next L2 entry (fixed)");
static int vept_verify_hpa = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_verify_hpa, CTLFLAG_RWTUN,
    &vept_verify_hpa, 0,
    "nested: B1, spot-check the kept leaves (0 = no)");
/*
 * Phase A: offer L1 the EPT A/D flags, as KVM does.
 * Read ONCE when the VM is created (vmx_vminit -> vmx->nested_ad), uniform
 * across vCPUs; requires the host to use A/D for its own EPT
 * (ept_ad_bits_enabled). Off by default: until the walker sets A/D (step
 * A2) the capability must NOT be exposed to L1.
 */
static int nested_ept_ad = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_ept_ad, CTLFLAG_RWTUN, &nested_ept_ad,
    0, "nested: offer the EPT A/D flags to L1 (read when the VM is created)");

#define	VEPT_CTR(name, descr)						\
	static u_long name;						\
	SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, name, CTLFLAG_RD, &name, 0, descr)
VEPT_CTR(vept_keep_partial_invepts, "B1: INVEPTs with the root kept");
VEPT_CTR(vept_keep_retained_leaves, "B1: leaves kept (sum)");
VEPT_CTR(vept_keep_invalidated_leaves, "B1: leaves invalidated (sum)");
VEPT_CTR(vept_keep_full_fallbacks, "B1: INVEPTs with a full flush");
VEPT_CTR(vept_keep_scan_race_fallbacks,
    "B1: flushes because a table changed between the two passes");
VEPT_CTR(vept_keep_shadow_flushes,
    "B1: hardware INVEPTs due to a reduced shadow");
VEPT_CTR(vept_keep_walk_zaps, "B1: changed entries seen by a walk");
VEPT_CTR(vept_keep_verify_checked, "B1: leaves re-verified");
VEPT_CTR(vept_keep_verify_mismatch, "B1: re-verified leaves that MISMATCHED");
VEPT_CTR(vept_ram_pat_ept12,
    "EPT02 RAM leaves with memtype/IPAT taken from EPT12 (L2 PAT honored)");
VEPT_CTR(vept_mmio_faulted_in,
    "passthrough BARs brought into EPT01 by an L2 fault (vm_fault)");
VEPT_CTR(vept_memgen_changes_detected,
    "B1: mapping generation changes seen by a vCPU");
VEPT_CTR(vept_ptp_write_retry_xlate,
    "H1: walks restarted, the table's EPT12 entry no longer valid");
VEPT_CTR(vept_ptp_write_retry_remap,
    "H1: walks restarted, table remapped to another L1 page");
VEPT_CTR(vept_h2_viol_final,
    "H2: emulator EPT violations on the final address (recorded)");
VEPT_CTR(vept_h2_viol_ptp,
    "H2: emulator EPT violations on an L2 page table (recorded)");
VEPT_CTR(vept_h2_misconf,
    "H2: EPT misconfigurations found by the emulator (recorded)");
VEPT_CTR(vept_h2_unread,
    "H2: EPT12 table unreadable in the emulator (recorded as a violation)");
VEPT_CTR(vept_h2_already,
    "H2: violation already recorded and not delivered (must be 0)");
VEPT_CTR(vept_memgen_roots_invalidated,
    "B1: roots emptied because the generation changed");
VEPT_CTR(vept_stale_root_enters,
    "B1: entries into L2 with a root from an old generation (must be 0)");
VEPT_CTR(vept_shadow_pages, "nested: shadow EPT table pages allocated");
/* vept_keep_reentry counters */
VEPT_CTR(vept_reentry_marked, "re-entry: slots marked for validation at INVEPT");
VEPT_CTR(vept_reentry_validations, "re-entry: validations at the first entry after an INVEPT");
VEPT_CTR(vept_reentry_fallback, "re-entry: validations that ended in a full flush");
VEPT_CTR(vept_reentry_entries_harmful, "re-entry: EPT12 entries changed after the INVEPT, harmful (absent, address, permission lost, memtype/IPAT/PS)");
VEPT_CTR(vept_reentry_entries_harmless, "re-entry: EPT12 entries changed after the INVEPT, harmless (previously absent, permission added, ignored bits)");
VEPT_CTR(vept_reentry_leaves_harmful, "re-entry: live shadow leaves under harmful entries (would have been used stale)");
VEPT_CTR(vept_reentry_not_validated, "re-entry: entries into L2 with the slot still to be validated (must be 0)");
/* L2 accesses that with value 0 would have used a stale leaf */
VEPT_CTR(vept_stale_inserted, "stale: pages whose leaf was removed at re-entry (value 1) under a harmful entry");
VEPT_CTR(vept_stale_overflow, "stale: pages not recorded (set full)");
VEPT_CTR(vept_stale_reads, "stale: reads that with value 0 would have used the stale leaf");
VEPT_CTR(vept_stale_execs, "stale: executions that with value 0 would have used the stale leaf");
VEPT_CTR(vept_stale_writes_address, "stale: writes that with value 0 would have landed in the old frame (address changed or entry removed)");
VEPT_CTR(vept_stale_writes_w_removed, "stale: writes that with value 0 Hyper-V would not have seen (W removed)");
VEPT_CTR(vept_stale_writes_other, "stale: writes to pages with another change (R/X removed, memtype, PS)");
VEPT_CTR(vept_stale_expired, "stale: pages never touched before the next INVEPT or flush");
VEPT_CTR(vept_stale_acc_lt1ms, "stale: accesses within 1 ms of re-entry");
VEPT_CTR(vept_stale_acc_1_10ms, "stale: accesses between 1 and 10 ms after re-entry");
VEPT_CTR(vept_stale_acc_10_100ms, "stale: accesses between 10 and 100 ms after re-entry");
VEPT_CTR(vept_stale_acc_100ms_1s, "stale: accesses between 100 ms and 1 s after re-entry");
VEPT_CTR(vept_stale_acc_gt1s, "stale: accesses more than 1 s after re-entry");
VEPT_CTR(vept_stale_fin_lt1ms, "stale: window from re-entry to the next INVEPT (with value 0) under 1 ms");
VEPT_CTR(vept_stale_fin_1_10ms, "stale: re-entry -> INVEPT window between 1 and 10 ms");
VEPT_CTR(vept_stale_fin_10_100ms, "stale: re-entry -> INVEPT window between 10 and 100 ms");
VEPT_CTR(vept_stale_fin_100ms_1s, "stale: re-entry -> INVEPT window between 100 ms and 1 s");
VEPT_CTR(vept_stale_fin_gt1s, "stale: re-entry -> INVEPT window over 1 s");
/*
 * An access to a page in the set is classified after the new path, comparing the HPA of the
 * stale leaf with the new one: a) different frame (or no longer RAM): a write with value 0 would have landed in the
 * old frame; b) page removed: no new translation; c) W removed with the same frame: write hidden from Hyper-V;
 * d) harmless: same frame and permissions that cover the access. Split by level of the changed entry (PT / PD-PDPT).
 */
#define	VV_CTR4(pref, descr)							\
	VEPT_CTR(pref##_pt, descr " (PT entry)");					\
	VEPT_CTR(pref##_pd, descr " (PD or PDPT entry)")
VV_CTR4(vept_vf_wr_frame, "stale: writes, different frame");
VV_CTR4(vept_vf_wr_removed, "stale: writes, page removed");
VV_CTR4(vept_vf_wr_wremoved, "stale: writes, same frame but W removed");
VV_CTR4(vept_vf_wr_harmless, "stale: harmless writes (same frame, permissions ok)");
VV_CTR4(vept_vf_rd_frame, "stale: reads/executions, different frame");
VV_CTR4(vept_vf_rd_removed, "stale: reads/executions, page removed");
VV_CTR4(vept_vf_rd_wremoved, "stale: reads/executions, same frame but W removed");
VV_CTR4(vept_vf_rd_harmless, "stale: harmless reads/executions");
static u_int vept_vf_prints;
static u_int vept_reentry_prints;

/*
 * An EPT12 entry change is HARMFUL if a stale translation still in use would be wrong:
 * the old one was present and the new one is not, the address changes, an R/W/X permission is lost (W removed =
 * dirty page tracking), memtype (bits 5:3), IPAT (6) or PS (7) changes. Harmless: old one absent, only permissions
 * added, only ignored bits (8-11, 52-63: Hyper-V software bits, for example 0x371 in the high bits).
 */
static bool
vept_entry_harmful(uint64_t oldval, uint64_t newval)
{
	if ((oldval & EPT_RWX) == 0)
		return (false);
	if ((newval & EPT_RWX) == 0)
		return (true);
	if (EPT_ADDR(oldval) != EPT_ADDR(newval))
		return (true);
	if (((oldval & ~newval) & EPT_RWX) != 0)
		return (true);
	return (((oldval ^ newval) & 0xf8) != 0);
}
/*
 * By reason. Each removed leaf
 * lands in exactly ONE counter. partial = changed ranges of an INVEPT that
 * keeps the root; walk = changed entry seen by a walk; race, alias,
 * capacity (cap, too many changes, memory), backing (MMIO/not wired), force
 * (untracked walk), other (PML4, unreadable, verification) = full B1
 * flushes; memgen = mapping generation; keep0 = INVEPT with vept_keep=0;
 * lru = slot reclaimed for another EPTP12.
 */
VEPT_CTR(vept_leaves_zapped_partial, "B1: leaves removed by keeping INVEPTs");
VEPT_CTR(vept_leaves_zapped_walk, "B1: leaves removed for entries changed in walks");
VEPT_CTR(vept_leaves_zapped_race, "B1: leaves lost to a race between the passes");
VEPT_CTR(vept_leaves_zapped_alias, "B1: leaves lost to an ambiguous table");
VEPT_CTR(vept_leaves_zapped_capacity, "B1: leaves lost to caps or memory (sum of nomem, overflow, nrng)");
/* Le tre cause separate */
VEPT_CTR(vept_leaves_zapped_nomem, "B1: leaves lost because a snapshot could not be allocated (vept_diag_maxmb cap; must stay 0)");
VEPT_CTR(vept_leaves_zapped_overflow, "B1: leaves lost to more than VEPT_OBS_MAX tracked tables (correct flush)");
VEPT_CTR(vept_leaves_zapped_nrng, "B1: leaves lost to too many changed ranges");
VEPT_CTR(vept_snap_allocate, "B1: EPT12 table snapshots allocated now (instantaneous value)");
VEPT_CTR(vept_snap_free, "B1: snapshots allocated now in the slots' free lists (instantaneous value)");
VEPT_CTR(vept_leaves_zapped_backing, "B1: leaves lost to MMIO or unwired RAM");
VEPT_CTR(vept_leaves_zapped_force, "B1: leaves lost to an untracked walk");
VEPT_CTR(vept_leaves_zapped_walkfull,
    "B1: leaves lost to a walk on an ambiguous table or changed PML4");
VEPT_CTR(vept_keep_walk_wipes,
    "B1: roots emptied immediately by a walk (ambiguous or changed PML4)");
VEPT_CTR(vept_leaves_zapped_other, "B1: leaves lost to PML4, unreadable, verification");
VEPT_CTR(vept_leaves_zapped_memgen, "nested: leaves lost to the mapping generation");
VEPT_CTR(vept_leaves_zapped_keep0, "nested: leaves lost to INVEPT with vept_keep=0");
VEPT_CTR(vept_leaves_zapped_lru, "nested: leaves lost reclaiming a slot");
/* L1 INVEPTs and roots processed. Invariant:
 * roots_matched = roots_kept + roots_fallback. */
VEPT_CTR(vept_invept_single, "nested: L1 single-context INVEPTs");
VEPT_CTR(vept_invept_all, "nested: L1 all-context INVEPTs");
VEPT_CTR(vept_invept_roots_matched, "nested: roots hit by an INVEPT");
VEPT_CTR(vept_invept_roots_kept, "nested: roots hit and kept");
VEPT_CTR(vept_invept_roots_fallback, "nested: roots hit and emptied");
VEPT_CTR(vept_invept_roots_unmatched, "nested: existing roots not hit");
VEPT_CTR(vept_shadow_pages_high, "nested: peak vept_shadow_pages");

/*
 * veptkeep(vcpu, eptp12, live leaves before, leaves invalidated, ranges |
 * changed entries << 32, flush reasons (16 bits) | tracked tables
 * << 16 (16 bits) | ns << 32). Reasons 0 = root kept.
 */
SDT_PROBE_DEFINE6(vmm, vmx, nested, veptkeep, "int", "uint64_t", "uint64_t",
    "uint64_t", "uint64_t", "uint64_t");
#define	VEPT_KEEP_A5(fb, ntr, t0)	((uint64_t)(fb) |		\
	(uint64_t)MIN((ntr), 0xffff) << 16 |				\
	(uint64_t)MIN(sbttons(sbinuptime() - (t0)), 0xffffffff) << 32)
/* veptmemgen(vcpu, new generation, roots emptied) */
SDT_PROBE_DEFINE3(vmm, vmx, nested, veptmemgen, "int", "uint64_t", "int");
/* veptverify(vcpu, l2gpa, shadow leaf, expected: hpa | permissions, result) */
SDT_PROBE_DEFINE5(vmm, vmx, nested, veptverify, "int", "uint64_t",
    "uint64_t", "uint64_t", "int");

bool
vmx_vept_keep_enabled(void)
{
	return (vept_keep != 0);
}

int
vmx_vept_ad_policy(void)
{
	return (nested_ept_ad != 0 && ept_ad_bits_enabled());
}

/*
 * Shadow table page (may sleep) and its release, with accounting.
 *
 * A physical page used through the direct map, like pmap's tables: child
 * tables are found from the physical address written in the EPT
 * (PHYS_TO_DMAP) and freed through that pointer, so the page pointer MUST
 * be the direct-map address. It used to be malloc_aligned(): on amd64 UMA
 * usually returns direct-map pages and it worked by accident; with KASAN
 * (UMA on kernel KVA) free() received the DMAP alias: "Unaligned free ...
 * malloc-4096" in vept_free_level.
 *
 */
static uint64_t *
vept_page_alloc(void)
{
	vm_page_t pg;
	u_long m;

	m = atomic_fetchadd_long(&vept_shadow_pages, 1) + 1;
	if (m > vept_shadow_pages_high)
		vept_shadow_pages_high = m;		/* approximate */
	pg = vm_page_alloc_noobj(VM_ALLOC_WIRED | VM_ALLOC_ZERO |
	    VM_ALLOC_WAITOK);
	return ((uint64_t *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(pg)));
}

static void
vept_page_free(uint64_t *p)
{
	vm_page_t pg;

	pg = PHYS_TO_VM_PAGE(DMAP_TO_PHYS((vm_offset_t)p));
	vm_page_unwire_noq(pg);
	vm_page_free(pg);
	atomic_subtract_long(&vept_shadow_pages, 1);
}

/*
 * zero the shadow leaves of subtree tbl (level lvl, covering from tb)
 * within [s, e); intermediate tables remain. Returns the leaves removed.
 */
static uint64_t
vept_zap_range(uint64_t *tbl, int lvl, uint64_t tb, uint64_t s, uint64_t e)
{
	uint64_t span = 1ULL << (12 + 9 * lvl), lo, n = 0;
	int i, i0, i1;

	KASSERT(curthread->td_critnest == 0,
	    ("%s: shadow modified in a critical section", __func__));
	if (e <= tb)
		return (0);
	i0 = s > tb ? (int)((s - tb) / span) : 0;
	i1 = (int)MIN((e - tb + span - 1) / span, 512);
	for (i = i0; i < i1; i++) {
		if ((tbl[i] & EPT_RWX) == 0)
			continue;
		lo = tb + (uint64_t)i * span;
		if (lvl == 0) {
			tbl[i] = 0;
			n++;
		} else
			n += vept_zap_range((uint64_t *)PHYS_TO_DMAP(
			    EPT_ADDR(tbl[i])), lvl - 1, lo, MAX(s, lo),
			    MIN(e, lo + span));
	}
	return (n);
}

/* Leaves present in the shadow subtree (level 0 = leaf table). */
static uint64_t
vept_count_leaves(const uint64_t *tbl, int level)
{
	uint64_t n = 0;
	int i;

	for (i = 0; i < 512; i++) {
		if ((tbl[i] & EPT_RWX) == 0)
			continue;
		if (level == 0)
			n++;
		else
			n += vept_count_leaves((const uint64_t *)PHYS_TO_DMAP(
			    EPT_ADDR(tbl[i])), level - 1);
	}
	return (n);
}

#define	VEPT_OBS_MAX	2048		/* tables tracked per root */
#define	VEPT_OBS_HASH	4096		/* buckets (power of 2, > MAX) */

/*
 * diagnostic memory with a global count and cap.
 * Snapshots are allocated one per table, when needed, with M_NOWAIT: if the
 * cap is reached or the allocation fails, the root's measurement becomes
 * incomplete (overflow); the INVEPT does not change.
 */
/*
 * The name is misleading: this is B1's WORKING memory (the EPT12 table snapshots): without
 * snapshots B1 keeps nothing and every validation empties the root. With snapshot reuse (per-slot free list,
 * vept_obs_reset) there are never more than VEPT_OBS_MAX snapshots (8 MB) per slot: 8 vCPUs x 4 slots = 256 MB plus
 * the structures. 320 MB: the cap is a safety, not a working limit.
 *
 */
static int vept_diag_maxmb = 320;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_diag_maxmb, CTLFLAG_RWTUN,
    &vept_diag_maxmb, 0, "nested: cap on B1 working memory and EPT12 diagnostics (MB)");
static u_long vept_diag_mem, vept_diag_mem_high;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_diag_mem, CTLFLAG_RD,
    &vept_diag_mem, 0, "nested: EPT12 diagnostics memory (bytes)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_diag_mem_high, CTLFLAG_RD,
    &vept_diag_mem_high, 0, "nested: peak EPT12 diagnostics memory");
static u_long vept_diag_dist_ovf;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_diag_dist_ovf, CTLFLAG_RD,
    &vept_diag_dist_ovf, 0, "nested: distinct tables not recorded (set full)");

static void *
vept_diag_alloc(size_t sz)
{
	void *p;
	u_long m;

	if (atomic_fetchadd_long(&vept_diag_mem, sz) + sz >
	    (u_long)vept_diag_maxmb << 20) {
		atomic_subtract_long(&vept_diag_mem, sz);
		return (NULL);
	}
	p = malloc(sz, M_VMX_VEPT, M_NOWAIT | M_ZERO);
	if (p == NULL) {
		atomic_subtract_long(&vept_diag_mem, sz);
		return (NULL);
	}
	m = vept_diag_mem;
	if (m > vept_diag_mem_high)
		vept_diag_mem_high = m;		/* approximate: no CAS */
	return (p);
}

static void
vept_diag_free(void *p, size_t sz)
{
	if (p == NULL)
		return;
	free(p, M_VMX_VEPT);
	atomic_subtract_long(&vept_diag_mem, sz);
}

/*
 * CUMULATIVE set of the distinct EPT12 tables of a root (i.e. of an
 * EPTP12), which is NOT reset at INVEPT: with B1 roots will live long and
 * snapshots will accumulate. Key (GPA, level, L2-GPA base), time of last
 * use, epoch (= number of root flushes) when it was last seen: a table that
 * reappears after a flush is a "reuse". Reset only when the slot moves to
 * another EPTP12.
 */
#define	VEPT_DIST_HASH	16384
struct vept_dent {
	uint64_t	gpa;		/* 0 = empty */
	uint64_t	base;
	sbintime_t	last;
	uint32_t	epoch;
	int		level;
};
SDT_PROBE_DEFINE6(vmm, vmx, nested, veptdiag5, "int", "uint64_t", "uint64_t",
    "uint64_t", "uint64_t", "uint64_t");
/* veptdiag5(vcpu, eptp12, distinct in 1 s | 10 s << 21 | 60 s << 42,
 * total distinct, reuses after a flush, tables tracked now) */

struct vept_obs_ent {
	uint64_t	gpa;		/* EPT12 table (L1 GPA); 0 = empty */
	int		level;		/* 3 = PML4 ... 0 = PT */
	uint64_t	*snap;		/* 512 entries at the first traversal */
	uint64_t	base;		/* L2-GPA covered by entry 0 */
	bool		ambiguous;	/* reached from several bases or levels */
	int		chg_first;	/* its changed entries in obs->chg */
	int		chg_n;
};

/* changed EPT12 entry, found by the first INVEPT pass */
struct vept_chg {
	uint64_t	val;		/* value read */
	uint32_t	ent;		/* table: index in obs->ent[] */
	uint32_t	j;		/* entry */
};

/* L2-GPA range [start, end) to invalidate in a B1 */
struct vept_rng {
	uint64_t	start, end;
};
#define	VEPT_RNG_MAX	8192

/* Reference to a table's page, from pass 1 to pass 2 */
struct vept_pk {
	uint64_t	*page;
	void		*cookie;
};

/*
 * Pages (L2 GPA) whose shadow leaves value 1 removed at re-entry because they
 * were under an EPT12 entry changed after the INVEPT (harmful). With value 0 those stale leaves would have stayed until
 * the vCPU's next INVEPT on this root: every L2 access to one of these pages before that INVEPT now arrives in
 * vmx_vept_fault and is counted as an access that value 0 would have made with a stale leaf.
 */
#define	VEPT_VV_HASH	16384		/* table slots (power of 2) */
#define	VEPT_VV_MAX	8192		/* maximum live pages */
#define	VEPT_VV_TOMBSTONE	1ULL		/* freed slot (the GPA is aligned: 1 is not a page) */
#define	VV_ABSENT	1		/* entry no longer present */
#define	VV_ADDRESS	2		/* address changed */
#define	VV_W_REMOVED	3		/* W removed (dirty page tracking) */
#define	VV_OTHER	4		/* R or X removed, memtype, IPAT, PS */
struct vept_vv_ent {
	uint64_t	gpa;		/* 0 = free, VEPT_VV_TOMBSTONE = freed */
	sbintime_t	t_reentry;
	sbintime_t	t_invept;	/* INVEPT preceding the re-entry */
	uint64_t	other_eptp12;	/* last other EPTP12 run between INVEPT and re-entry */
	uint32_t	others_n;	/* entries into other slots between INVEPT and re-entry */
	uint64_t	leafent;		/* removed EPT02 shadow leaf (HPA and permissions) */
	uint8_t		kind;
	uint8_t		readval;
	uint8_t		ptlevel;	/* Level of the changed EPT12 entry (0 = PT) */
};
struct vept_vv {
	struct vept_vv_ent ent[VEPT_VV_HASH];
	int		n;		/* live pages */
	sbintime_t	t_reentry;	/* last fill */
};

struct vept_obs {
	struct vept_vv	*vv;		/* Allocated at the first re-entry with value 1 */
	/* The slot's free snapshots (the first uint64_t of each page points to the next) */
	uint64_t	*freelist;
	int		nfree;
	bool		nomem;		/* a snapshot could not be allocated (cap) */
	struct vept_obs_ent ent[VEPT_OBS_HASH];
	int		n;		/* tracked tables */
	uint64_t	walk_mismatch;	/* entry used != snapshot */
	bool		overflow;	/* cap exceeded: incomplete measurement */
	struct vept_rng	*rng;		/* range buffer */
	struct vept_dent *dist;		/* cumulative set */
	uint32_t	epoch;		/* root flushes */
	uint64_t	dtotal, reuse;	/* C2.1 */
	sbintime_t	dreport;	/* last summary */
	struct vmx_nested *nested;	/* owner and slot of the root */
	int		slot;
	struct vept_chg	*chg;		/* VEPT_RNG_MAX changed entries */
	struct vept_pk	*pk;		/* References between the passes */
	int		pk_live;	/* references held now */
};

static struct vept_obs *
vept_obs_get(struct vmx_nested *n, uint64_t *root)
{
	int i;

	for (i = 0; i < VEPT_NROOTS; i++)
		if (n->vept_slot[i].root == root) {
			if (n->vept_obs[i] == NULL &&
			    (n->vept_obs[i] = vept_diag_alloc(
			    sizeof(struct vept_obs))) != NULL) {
				n->vept_obs[i]->nested = n;
				n->vept_obs[i]->slot = i;
			}
			return (n->vept_obs[i]);
		}
	return (NULL);
}

/* Empty the observations (snapshots stay allocated and are reused). */
static void
vept_obs_reset(struct vept_obs *o)
{
	int i;

	if (o == NULL)
		return;
	for (i = 0; i < VEPT_OBS_HASH; i++) {
		o->ent[i].gpa = 0;
		o->ent[i].ambiguous = false;
		/*
		 * A snapshot used to stay attached to its position, and with EPT12 tables at
		 * different GPAs (Hyper-V splits and rebuilds 2 MB pages) the positions with a snapshot grew until all
		 * 4096 had one. Now it goes to the slot's free list: never more than VEPT_OBS_MAX snapshots per slot.
		 */
		if (o->ent[i].snap != NULL) {
			*(uint64_t **)o->ent[i].snap = o->freelist;
			o->freelist = o->ent[i].snap;
			o->ent[i].snap = NULL;
			o->nfree++;
			atomic_add_long(&vept_snap_free, 1);
		}
	}
	o->epoch++;		/* the cumulative set stays */
	o->n = 0;
	o->walk_mismatch = 0;
	o->overflow = false;
	o->nomem = false;
}

/* the slot moves to another EPTP12: the cumulative set starts over. */
static void
vept_dist_clear(struct vept_obs *o)
{
	if (o == NULL || o->dist == NULL)
		return;
	memset(o->dist, 0, VEPT_DIST_HASH * sizeof(struct vept_dent));
	o->dtotal = o->reuse = 0;
}

static void
vept_obs_free(struct vept_obs *o)
{
	int i;

	if (o == NULL)
		return;
	for (i = 0; i < VEPT_OBS_HASH; i++) {
		if (o->ent[i].snap != NULL)
			atomic_subtract_long(&vept_snap_allocate, 1);
		vept_diag_free(o->ent[i].snap, PAGE_SIZE);
	}
	while (o->freelist != NULL) {		/* the free list */
		uint64_t *pl = o->freelist;

		o->freelist = *(uint64_t **)pl;
		atomic_subtract_long(&vept_snap_free, 1);
		atomic_subtract_long(&vept_snap_allocate, 1);
		vept_diag_free(pl, PAGE_SIZE);
	}
	vept_diag_free(o->rng, VEPT_RNG_MAX * sizeof(struct vept_rng));
	vept_diag_free(o->chg, VEPT_RNG_MAX * sizeof(struct vept_chg));
	vept_diag_free(o->dist, VEPT_DIST_HASH * sizeof(struct vept_dent));
	KASSERT(o->pk_live == 0, ("%s: %d EPT12 references still held",
	    __func__, o->pk_live));
	vept_diag_free(o->pk, VEPT_OBS_HASH * sizeof(struct vept_pk));
	vept_diag_free(o->vv, sizeof(struct vept_vv));
	vept_diag_free(o, sizeof(struct vept_obs));
}

/* update the cumulative set of distinct tables. */
static void
vept_dist_note(struct vept_obs *o, uint64_t gpa, int level, uint64_t base)
{
	struct vept_dent *d;
	uint32_t h;
	int i;

	if (o->dist == NULL && (o->dist = vept_diag_alloc(VEPT_DIST_HASH *
	    sizeof(struct vept_dent))) == NULL) {
		vept_diag_dist_ovf++;
		return;
	}
	h = (uint32_t)(((gpa >> 12) ^ (base >> 21) ^ (uint64_t)level) *
	    2654435761U);
	for (i = 0; i < 64; i++) {	/* bounded probing */
		d = &o->dist[(h + i) & (VEPT_DIST_HASH - 1)];
		if (d->gpa == gpa && d->level == level && d->base == base) {
			if (d->epoch != o->epoch) {
				o->reuse++;	/* reappears after a flush */
				d->epoch = o->epoch;
			}
			d->last = sbinuptime();
			return;
		}
		if (d->gpa == 0) {
			d->gpa = gpa;
			d->level = level;
			d->base = base;
			d->epoch = o->epoch;
			d->last = sbinuptime();
			o->dtotal++;
			return;
		}
	}
	vept_diag_dist_ovf++;
}

/* at most once per second, distinct tables used in the last
 * 1, 10 and 60 seconds. */
static void
vept_dist_report(struct vmx_vcpu *vcpu, struct vept_obs *o, uint64_t eptp12)
{
	sbintime_t now = sbinuptime(), age;
	uint64_t d1 = 0, d10 = 0, d60 = 0;
	int i;

	if (o->dist == NULL || now - o->dreport < SBT_1S)
		return;
	o->dreport = now;
	for (i = 0; i < VEPT_DIST_HASH; i++) {
		if (o->dist[i].gpa == 0)
			continue;
		age = now - o->dist[i].last;
		if (age < SBT_1S)
			d1++;
		if (age < 10 * SBT_1S)
			d10++;
		if (age < 60 * SBT_1S)
			d60++;
	}
	SDT_PROBE6(vmm, vmx, nested, veptdiag5, vcpu->vcpuid, eptp12,
	    MIN(d1, 0x1fffff) | MIN(d10, 0x1fffff) << 21 |
	    MIN(d60, 0x1fffff) << 42, o->dtotal, o->reuse, o->n);
}

static void vept_walk_changed(struct vept_obs *o, struct vept_obs_ent *e,
    int idx, uint64_t val);

/*
 * EPT12 table walked by vmx_vept_fault: first time, snapshot; later times,
 * compare only the entry used. Without B1 the snapshot is not updated;
 * with B1 vept_walk_changed invalidates the stale entry's leaves and
 * updates that single entry.
 */
static void
vept_obs_note(struct vept_obs *o, uint64_t gpa, int level, const uint64_t *page,
    int idx, uint64_t pte, uint64_t base)
{
	struct vept_obs_ent *e;
	uint32_t h;
	int i;

	if (o == NULL || gpa == 0)
		return;
	if (vept_diag)
		vept_dist_note(o, gpa, level, base);
	h = (uint32_t)((gpa >> 12) * 2654435761U);
	for (i = 0; i < VEPT_OBS_HASH; i++) {
		e = &o->ent[(h + i) & (VEPT_OBS_HASH - 1)];
		if (e->gpa == gpa) {
			if (e->base != base || e->level != level)
				e->ambiguous = true;	/* aliasing */
			if (e->snap[idx] != pte) {
				o->walk_mismatch++;
				if (o->nested != NULL && o->nested->vept_keep)
					vept_walk_changed(o, e, idx, pte);
			}
			return;
		}
		if (e->gpa == 0)
			break;
	}
	if (i == VEPT_OBS_HASH || o->n >= VEPT_OBS_MAX) {
		o->overflow = true;
		return;
	}
	if (e->snap == NULL && o->freelist != NULL) {	/* Free list first */
		e->snap = o->freelist;
		o->freelist = *(uint64_t **)e->snap;
		o->nfree--;
		atomic_subtract_long(&vept_snap_free, 1);
	}
	if (e->snap == NULL) {
		if ((e->snap = vept_diag_alloc(PAGE_SIZE)) == NULL) {
			o->overflow = true;	/* memory cap: incomplete */
			o->nomem = true;	/* counted separately */
			return;
		}
		atomic_add_long(&vept_snap_allocate, 1);
	}
	memcpy(e->snap, page, PAGE_SIZE);
	/* the entry the walk uses is the one the walk read ONCE;
	 * another L1 LP may have changed it before the copy */
	e->snap[idx] = pte;
	e->gpa = gpa;
	e->level = level;
	e->base = base;
	e->ambiguous = false;
	o->n++;
}

/*
 * B1 simulation. Each EPT12 entry changed at level
 * L of a table with base B would invalidate the L2-GPA range
 * [B + j * 2^(12+9L), + 2^(12+9L)); level 3 = the whole root. Count the live
 * shadow leaves that fall in the (merged) ranges, and the reasons why a B1
 * would have to empty everything instead. The shadow has only 4K leaves
 * (vept_install): no shadow superpages to split.
 */
#define	VEPT_FB_AMBIG	0x01	/* changed table reached from several bases */
#define	VEPT_FB_L3	0x02	/* PML4 entry changed */
#define	VEPT_FB_OVERFL	0x04	/* table cap exceeded */
#define	VEPT_FB_UNREAD	0x08	/* table unreadable */
#define	VEPT_FB_WALK	0x10	/* mismatch already seen in walks */
#define	VEPT_FB_NRNG	0x20	/* too many ranges */
#define	VEPT_FB_RACE	0x40	/* table changed between the two passes */
#define	VEPT_FB_NOKEEP	0x80	/* root not keepable */
#define	VEPT_FB_NOMEM	0x100	/* observations or buffers not allocated */
#define	VEPT_FB_FORCE	0x200	/* untracked walk (memory, or 2 flushes) */
#define	VEPT_FB_VERIFY	0x400	/* spot check mismatched */

SDT_PROBE_DEFINE6(vmm, vmx, nested, veptdiag4, "int", "uint64_t", "uint64_t",
    "int", "int", "uint64_t");	/* vcpu, live, hit, ranges, reasons, ns */

static int
vept_rng_cmp(const void *a, const void *b)
{
	const struct vept_rng *x = a, *y = b;

	return (x->start < y->start ? -1 : x->start > y->start);
}

/* Live leaves of subtree tbl (level lvl, covering from tb) within
 * [s, e). Only descends where there is overlap. */
static uint64_t
vept_count_range(const uint64_t *tbl, int lvl, uint64_t tb, uint64_t s,
    uint64_t e)
{
	uint64_t span = 1ULL << (12 + 9 * lvl), lo, n = 0;
	int i, i0, i1;

	if (e <= tb)
		return (0);
	i0 = s > tb ? (int)((s - tb) / span) : 0;
	i1 = (int)MIN((e - tb + span - 1) / span, 512);
	for (i = i0; i < i1; i++) {
		if ((tbl[i] & EPT_RWX) == 0)
			continue;
		lo = tb + (uint64_t)i * span;
		if (lvl == 0)
			n++;
		else
			n += vept_count_range((const uint64_t *)PHYS_TO_DMAP(
			    EPT_ADDR(tbl[i])), lvl - 1, lo, MAX(s, lo),
			    MIN(e, lo + span));
	}
	return (n);
}

/* ---- set of pages whose stale leaf was removed at re-entry ---- */
static int
vept_vv_class(sbintime_t d)
{
	int64_t us = sbttous(d);

	return (us < 1000 ? 0 : us < 10000 ? 1 : us < 100000 ? 2 : us < 1000000 ? 3 : 4);
}

static int
vept_vv_type(uint64_t oldval, uint64_t newval)
{
	if ((newval & EPT_RWX) == 0)
		return (VV_ABSENT);
	if (EPT_ADDR(oldval) != EPT_ADDR(newval))
		return (VV_ADDRESS);
	if ((oldval & EPT_PG_WRITE) != 0 && (newval & EPT_PG_WRITE) == 0)
		return (VV_W_REMOVED);
	return (VV_OTHER);
}

static struct vept_vv_ent *
vept_vv_find(struct vept_vv *v, uint64_t gpa)
{
	uint32_t h = (uint32_t)((gpa >> 12) * 2654435761U);
	struct vept_vv_ent *x;
	int i;

	for (i = 0; i < VEPT_VV_HASH; i++) {
		x = &v->ent[(h + i) & (VEPT_VV_HASH - 1)];
		if (x->gpa == gpa)
			return (x);
		if (x->gpa == 0)
			return (NULL);
	}
	return (NULL);
}

static void
vept_vv_add(struct vept_vv *v, uint64_t gpa, int kind, struct vept_kslot *k, sbintime_t now, uint64_t leafent,
    int ptlevel)
{
	uint32_t h = (uint32_t)((gpa >> 12) * 2654435761U);
	struct vept_vv_ent *x;
	int i;

	if (vept_vv_find(v, gpa) != NULL)
		return;
	if (v->n >= VEPT_VV_MAX) {
		atomic_add_long(&vept_stale_overflow, 1);
		return;
	}
	for (i = 0; i < VEPT_VV_HASH; i++) {
		x = &v->ent[(h + i) & (VEPT_VV_HASH - 1)];
		if (x->gpa == 0 || x->gpa == VEPT_VV_TOMBSTONE) {
			x->gpa = gpa;
			x->t_reentry = now;
			x->t_invept = k->t_invept;
			x->other_eptp12 = k->other_eptp12;
			x->others_n = k->others_n;
			x->kind = (uint8_t)kind;
			x->readval = 0;
			x->leafent = leafent;
			x->ptlevel = (uint8_t)ptlevel;
			v->n++;
			atomic_add_long(&vept_stale_inserted, 1);
			return;
		}
	}
	atomic_add_long(&vept_stale_overflow, 1);
}

/* List the 4K leaves present in the shadow in [s, e) (like vept_count_range) and record them. */
static void
vept_vv_list_range(struct vept_vv *v, const uint64_t *tbl, int lvl, uint64_t tb, uint64_t s, uint64_t e, int kind,
    struct vept_kslot *k, sbintime_t now, int ptlevel)
{
	uint64_t span = 1ULL << (12 + 9 * lvl), lo;
	int i, i0, i1;

	if (e <= tb)
		return;
	i0 = s > tb ? (int)((s - tb) / span) : 0;
	i1 = (int)MIN((e - tb + span - 1) / span, 512);
	for (i = i0; i < i1; i++) {
		if ((tbl[i] & EPT_RWX) == 0)
			continue;
		lo = tb + (uint64_t)i * span;
		if (lvl == 0)
			vept_vv_add(v, lo, kind, k, now, tbl[i], ptlevel);
		else
			vept_vv_list_range(v, (const uint64_t *)PHYS_TO_DMAP(EPT_ADDR(tbl[i])), lvl - 1, lo, MAX(s, lo),
			    MIN(e, lo + span), kind, k, now, ptlevel);
	}
}

/* Empty the set: at INVEPT on this slot (invept = true: closes the value-0 window) or at a flush. */
static void
vept_vv_flush(struct vept_vv *v, bool invept)
{
	static u_long *fin[5] = { &vept_stale_fin_lt1ms, &vept_stale_fin_1_10ms, &vept_stale_fin_10_100ms,
	    &vept_stale_fin_100ms_1s, &vept_stale_fin_gt1s };
	u_long scad = 0;
	int i;

	if (v == NULL || v->n == 0)
		return;
	for (i = 0; i < VEPT_VV_HASH; i++)
		if (v->ent[i].gpa > VEPT_VV_TOMBSTONE && !v->ent[i].readval)
			scad++;
	atomic_add_long(&vept_stale_expired, scad);
	if (invept)
		atomic_add_long(fin[vept_vv_class(sbinuptime() - v->t_reentry)], 1);
	memset(v->ent, 0, sizeof(v->ent));
	v->n = 0;
}

/*
 * vmx_vept_fault: L2 accesses a page in the set (with value 0 the access would have used the stale leaf).
 * Returns true for a read or an execution: the caller installs the new leaf WITHOUT W even if EPT12 grants it
 *, so the next write faults, is counted, and the leaf is reinstalled with W. That fault
 * is never reflected to L1: *perm stays the real one, as for ad_clean_now.
 */
static struct vept_vv_ent *
vept_vv_access(struct vmx_vcpu *vcpu, struct vept_vv *v, uint64_t l2gpa, uint64_t qual, uint64_t eptp12,
    bool *no_w)
{
	static u_long *acc[5] = { &vept_stale_acc_lt1ms, &vept_stale_acc_1_10ms, &vept_stale_acc_10_100ms,
	    &vept_stale_acc_100ms_1s, &vept_stale_acc_gt1s };
	static const char *nome[5] = { "?", "absent", "address", "W removed", "other" };
	struct vept_vv_ent *x;
	sbintime_t now;

	x = vept_vv_find(v, l2gpa & ~(uint64_t)PAGE_MASK);
	if (x == NULL)
		return (NULL);
	now = sbinuptime();
	atomic_add_long(acc[vept_vv_class(now - x->t_reentry)], 1);
	if ((qual & 0x2) == 0) {
		atomic_add_long((qual & 0x4) ? &vept_stale_execs : &vept_stale_reads, 1);
		x->readval = 1;		/* stays: a later write is counted too */
		*no_w = true;
		return (x);
	}
	atomic_add_long(x->kind == VV_W_REMOVED ? &vept_stale_writes_w_removed :
	    (x->kind == VV_ADDRESS || x->kind == VV_ABSENT) ? &vept_stale_writes_address :
	    &vept_stale_writes_other, 1);
	(void)nome;			/* Printing is in vept_vv_frame, only for classes a, b, c */
	return (x);			/* the page leaves the set in vept_vv_frame, after classification */
}

/*
 * Classify the access after the new path. result 0 = new translation present (hpa, perm
 * valid), 1 = absent or unreadable, 2 = not RAM. A write removes the page from the set.
 */
#define	VV_FRAME	0
#define	VV_REMOVED	1
#define	VV_WREMOVED	2
#define	VV_HARMLESS	3
static void
vept_vv_frame(struct vmx_vcpu *vcpu, struct vept_vv *v, struct vept_vv_ent *x, uint64_t l2gpa, uint64_t qual,
    int outcome, uint64_t hpa, uint64_t perm, uint64_t eptp12)
{
	static const char *nome[4] = { "different frame", "page removed", "W removed", "harmless" };
	static u_long *scr[4][2] = {
	    { &vept_vf_wr_frame_pt, &vept_vf_wr_frame_pd }, { &vept_vf_wr_removed_pt, &vept_vf_wr_removed_pd },
	    { &vept_vf_wr_wremoved_pt, &vept_vf_wr_wremoved_pd }, { &vept_vf_wr_harmless_pt, &vept_vf_wr_harmless_pd } };
	static u_long *let[4][2] = {
	    { &vept_vf_rd_frame_pt, &vept_vf_rd_frame_pd }, { &vept_vf_rd_removed_pt, &vept_vf_rd_removed_pd },
	    { &vept_vf_rd_wremoved_pt, &vept_vf_rd_wremoved_pd }, { &vept_vf_rd_harmless_pt, &vept_vf_rd_harmless_pd } };
	bool iswrite = (qual & 0x2) != 0;
	int class, lv;

	/* the entry may have been zeroed by a flush inside the same fault */
	if (v == NULL || x == NULL || x->gpa != (l2gpa & ~(uint64_t)PAGE_MASK))
		return;
	if (outcome == 1)
		class = VV_REMOVED;
	else if (outcome == 2 || EPT_ADDR(x->leafent) != (hpa & ~(uint64_t)PAGE_MASK))
		class = VV_FRAME;
	else if ((x->leafent & EPT_PG_WRITE) != 0 && (perm & EPT_PG_WRITE) == 0)
		class = VV_WREMOVED;
	else
		class = VV_HARMLESS;
	lv = x->ptlevel == 0 ? 0 : 1;
	atomic_add_long(iswrite ? scr[class][lv] : let[class][lv], 1);
	if (!iswrite)
		return;
	if (class != VV_HARMLESS && atomic_fetchadd_int(&vept_vf_prints, 1) < 8)
		printf("vept stale: write %s vcpu%d eptp12=%#lx l2gpa=%#lx level=%d hpa_old=%#lx "
		    "hpa_new=%#lx perm_old=%#lx perm_new=%#lx ms_since_reentry=%ld entries_elsewhere=%u\n",
		    nome[class], vcpu->vcpuid, (u_long)eptp12, (u_long)x->gpa, x->ptlevel,
		    (u_long)EPT_ADDR(x->leafent), (u_long)(outcome == 0 ? (hpa & ~(uint64_t)PAGE_MASK) : 0),
		    (u_long)(x->leafent & EPT_RWX), (u_long)(perm & EPT_RWX),
		    (long)(sbttous(sbinuptime() - x->t_reentry) / 1000), x->others_n);
	x->gpa = VEPT_VV_TOMBSTONE;		/* after a write the page leaves the set */
	v->n--;
}

/* At INVEPT on a root: compare and report. Changes nothing. */
static void
vept_obs_scan(struct vmx_vcpu *vcpu, struct vept_obs *o, uint64_t eptp12,
    const uint64_t *root)
{
	struct vept_obs_ent *e;
	uint64_t *page, x, levels = 0, kinds = 0;
	uint64_t lv[4] = { 0 }, k[6] = { 0 };
	sbintime_t t0 = sbinuptime();
	void *cookie;
	int i, j, tch = 0, ech = 0, unread = 0, c;

	int nr = 0, fb = 0;
	uint64_t live, hit = 0, span;
	sbintime_t t1;

	if (o == NULL)
		return;
	if (o->rng == NULL &&
	    (o->rng = vept_diag_alloc(VEPT_RNG_MAX * sizeof(struct vept_rng))) ==
	    NULL)
		return;			/* memory cap: no measurement */
	if (o->overflow)
		fb |= VEPT_FB_OVERFL;
	if (o->walk_mismatch != 0)
		fb |= VEPT_FB_WALK;
	for (i = 0; i < VEPT_OBS_HASH; i++) {
		e = &o->ent[i];
		if (e->gpa == 0)
			continue;
		page = vm_gpa_hold(vcpu->vcpu, e->gpa, PAGE_SIZE, VM_PROT_READ,
		    &cookie);
		if (page == NULL) {
			unread++;
			fb |= VEPT_FB_UNREAD;
			continue;
		}
		c = 0;
		span = 1ULL << (12 + 9 * (e->level & 3));
		for (j = 0; j < 512; j++) {
			x = page[j] ^ e->snap[j];
			if (x == 0)
				continue;
			c++;
			/* range B1 would invalidate */
			if (e->ambiguous)
				fb |= VEPT_FB_AMBIG;
			else if (e->level >= 3)
				fb |= VEPT_FB_L3;
			else if (nr >= VEPT_RNG_MAX)
				fb |= VEPT_FB_NRNG;
			else {
				o->rng[nr].start = e->base + (uint64_t)j * span;
				o->rng[nr].end = o->rng[nr].start + span;
				nr++;
			}
			if (x & 0x000ffffffffff000ULL)
				k[0]++;			/* address */
			else if (x & 0x407ULL)
				k[1]++;			/* R/W/X, user X */
			else if (x & EPT_PG_PS)
				k[2]++;			/* page size */
			else if (x & 0x78ULL)
				k[3]++;			/* memtype, ignore PAT */
			else if (x & 0x300ULL)
				k[4]++;			/* accessed/dirty */
			else
				k[5]++;
		}
		vm_gpa_release(cookie);
		if (c != 0) {
			tch++;
			ech += c;
			lv[e->level & 3] += c;
		}
	}
	for (i = 0; i < 4; i++)
		levels |= MIN(lv[i], 0xffff) << (16 * i);
	for (i = 0; i < 6; i++)
		kinds |= MIN(k[i], 0x3ff) << (10 * i);
	SDT_PROBE6(vmm, vmx, nested, veptdiag, vcpu->vcpuid, eptp12, o->n, tch,
	    ech, (uint64_t)sbttons(sbinuptime() - t0));
	SDT_PROBE5(vmm, vmx, nested, veptdiag2, vcpu->vcpuid, levels, kinds,
	    o->walk_mismatch, (uint64_t)unread | ((uint64_t)o->overflow << 32));
	live = vept_count_leaves(root, 3);
	SDT_PROBE2(vmm, vmx, nested, veptdiag3, vcpu->vcpuid, live);
	/* merged ranges, live leaves hit */
	t1 = sbinuptime();
	if (nr > 1) {
		qsort(o->rng, nr, sizeof(struct vept_rng), vept_rng_cmp);
		for (i = 0, j = 1; j < nr; j++) {
			if (o->rng[j].start <= o->rng[i].end) {
				if (o->rng[j].end > o->rng[i].end)
					o->rng[i].end = o->rng[j].end;
			} else
				o->rng[++i] = o->rng[j];
		}
		nr = i + 1;
	}
	for (i = 0; i < nr; i++)
		hit += vept_count_range(root, 3, 0, o->rng[i].start,
		    o->rng[i].end);
	SDT_PROBE6(vmm, vmx, nested, veptdiag4, vcpu->vcpuid, live, hit, nr,
	    fb, (uint64_t)sbttons(sbinuptime() - t1));
	vept_dist_report(vcpu, o, eptp12);
}


/*
 * a walk found entry idx of table e different from the snapshot (the
 * counterexample above). The shadow leaves built from the old
 * entry all lie in its L2-GPA range, because the table is reached from a
 * single base: they are zeroed FIRST, then that single snapshot entry is
 * updated, and the walk continues and installs the new translation.
 * Without the update an A -> B -> A would leave a kept leaf built from B.
 * Ambiguous table or PML4 entry: the shadow can no longer be certified and
 * is emptied IMMEDIATELY, not at L1's next INVEPT:
 * wipe_now, executed by vmx_vept_fault after the walk finishes (mid-walk
 * the snapshots of the tables already recorded would be lost), before any
 * re-entry into L2.
 */
static void
vept_walk_changed(struct vept_obs *o, struct vept_obs_ent *e, int idx,
    uint64_t val)
{
	struct vmx_nested *n = o->nested;
	struct vept_kslot *k = &n->vept_ks[o->slot];
	uint64_t span, st, z;

	if (e->ambiguous || e->level >= 3) {
		k->wipe_now = true;
		return;
	}
	span = 1ULL << (12 + 9 * e->level);
	st = e->base + (uint64_t)idx * span;
	z = vept_zap_range(n->vept_slot[o->slot].root, 3, 0, st, st + span);
	k->leaves -= z;
	if (z != 0) {
		n->vept_flush_pending = true;
		n->vept_flush_cause |= 2;	/* changed EPT12 entries */
	}
	e->snap[idx] = val;
	atomic_add_long(&vept_keep_walk_zaps, 1);
	atomic_add_long(&vept_keep_invalidated_leaves, z);
	atomic_add_long(&vept_leaves_zapped_walk, z);
}

static struct vept_obs_ent *
vept_obs_find(struct vept_obs *o, uint64_t gpa)
{
	struct vept_obs_ent *e;
	uint32_t h = (uint32_t)((gpa >> 12) * 2654435761U);
	int i;

	for (i = 0; i < VEPT_OBS_HASH; i++) {
		e = &o->ent[(h + i) & (VEPT_OBS_HASH - 1)];
		if (e->gpa == gpa)
			return (e);
		if (e->gpa == 0)
			break;
	}
	return (NULL);
}

/*
 * B1, verification: the same walk as ept12_translate but over the
 * SNAPSHOTS, i.e. over what keeping assumes. -1 if a table on the walk is
 * not tracked: a leaf that depends on it should not exist.
 */
static int
vept_snap_translate(struct vept_obs *o, uint64_t eptp12, uint64_t l2gpa,
    uint64_t *l1gpa, uint64_t *perm)
{
	struct vept_obs_ent *e;
	uint64_t tbl_gpa = EPT_ADDR(eptp12), pte, acc = EPT_RWX, mask;
	int level;

	for (level = 3; level >= 0; level--) {
		if ((e = vept_obs_find(o, tbl_gpa)) == NULL)
			return (-1);
		pte = e->snap[EPT_IDX(l2gpa, level)];
		if ((pte & EPT_RWX) == 0)
			return (VEPT_VIOL);
		acc &= pte;
		if (level == 0 || (pte & EPT_PG_PS) != 0) {
			mask = (1ULL << (12 + 9 * level)) - 1;
			*l1gpa = (EPT_ADDR(pte) & ~mask) | (l2gpa & mask);
			*perm = acc & EPT_RWX;
			return (VEPT_OK);
		}
		tbl_gpa = EPT_ADDR(pte);
	}
	return (VEPT_VIOL);
}

/*
 * B1, hw.vmm.vmx.vept_verify_hpa: after an INVEPT that keeps the root, up
 * to VEPT_VERIFY_MAX leaves are re-checked against the walk over the
 * snapshots and against the HPA from vm_gpa_hold of the L1-GPA.
 * Returns the mismatches; the caller then empties the root.
 *
 * Candidates are no longer found by walking the whole root
 * (up to 26 ms with ~628 k leaves) but in a reservoir of VEPT_VS_N L2-GPAs
 * per root, a uniform sample of the leaves installed since the last flush
 * (algorithm R), reset at every flush, hence also at every mapping
 * generation change. Logical addresses only: at verification the walk is
 * redone from the root (depth 4) and a leaf no longer present is skipped.
 * Cost O(K x D), not O(live leaves). Candidates rotate from one INVEPT to
 * the next.
 */
#define	VEPT_VERIFY_MAX	64

static void vept_time_note(u_long *sum, u_long *max, sbintime_t from);
VEPT_CTR(vept_keep_verify_stale, "B1: verification candidates without a leaf");
VEPT_CTR(vept_t_verify_ns, "B1: HPA verification time (ns)");
static u_long vept_t_verify_max_ns;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_t_verify_max_ns, CTLFLAG_RW,
    &vept_t_verify_max_ns, 0, "B1: maximum HPA verification time (ns)");
/*
 * Detector test, TESTS ONLY: with
 * hw.vmm.vmx.vept_test_verify_corrupt=1 the next verification compares, for
 * the first candidate, an HPA altered by one page instead of the leaf's.
 * The real leaf is not touched and L2 never runs with a wrong mapping: the
 * mismatch must be seen and the root emptied.
 */
static int vept_test_verify_corrupt = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_test_verify_corrupt, CTLFLAG_RW,
    &vept_test_verify_corrupt, 0,
    "nested: TESTS ONLY, one simulated mismatch in the next HPA verification");
VEPT_CTR(vept_test_verify_injected, "B1: simulated mismatches in the verification");

/* Candidate reservoir: called for every new leaf (algorithm R). */
static void
vept_vs_note(struct vept_kslot *k, uint64_t l2gpa)
{
	uint64_t x, r;

	k->vs_n++;
	if (k->vs_n <= VEPT_VS_N) {
		k->vs_gpa[k->vs_n - 1] = l2gpa;
		return;
	}
	x = k->vs_rng != 0 ? k->vs_rng :
	    0x9e3779b97f4a7c15ULL ^ (uint64_t)(uintptr_t)k;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	k->vs_rng = x;
	r = x % k->vs_n;
	if (r < VEPT_VS_N)
		k->vs_gpa[r] = l2gpa;
}

/* Shadow leaf entry for l2gpa in the root, 0 if absent. */
static uint64_t
vept_leaf_get(uint64_t *tbl, uint64_t l2gpa)
{
	int level;

	for (level = 3; level > 0; level--) {
		if ((tbl[EPT_IDX(l2gpa, level)] & EPT_RWX) == 0)
			return (0);
		tbl = (uint64_t *)PHYS_TO_DMAP(EPT_ADDR(
		    tbl[EPT_IDX(l2gpa, level)]));
	}
	return (tbl[EPT_IDX(l2gpa, 0)]);
}

static int
vept_verify(struct vmx_vcpu *vcpu, struct vept_obs *o, uint64_t eptp12,
    uint64_t *root, struct vept_kslot *k)
{
	uint64_t l2gpa, l1gpa, perm, exp, leaf, v;
	sbintime_t t0 = sbinuptime();
	int i, n, checked = 0, bad = 0, stale = 0, r;
	static int printed;
	void *p, *ck;

	n = (int)MIN(k->vs_n, VEPT_VS_N);
	for (i = 0; i < n && checked < VEPT_VERIFY_MAX; i++) {
		l2gpa = k->vs_gpa[(k->vs_start + i) % n];
		if (((leaf = vept_leaf_get(root, l2gpa)) & EPT_RWX) == 0) {
			stale++;
			continue;
		}
		checked++;
		r = vept_snap_translate(o, eptp12, l2gpa, &l1gpa, &perm);
		exp = 0;
		if (r == VEPT_OK && (p = vm_gpa_hold(vcpu->vcpu,
		    l1gpa & ~(uint64_t)PAGE_MASK, PAGE_SIZE, VM_PROT_READ,
		    &ck)) != NULL) {
			exp = DMAP_TO_PHYS((vm_offset_t)p) | (perm & EPT_RWX);
			vm_gpa_release(ck);
		}
		v = leaf & (EPT_ADDR(~0ULL) | EPT_RWX);
		if (vept_test_verify_corrupt != 0) {
			vept_test_verify_corrupt = 0;
			v ^= PAGE_SIZE;		/* altered HPA, only in the comparison */
			atomic_add_long(&vept_test_verify_injected, 1);
		}
		if (exp != 0 && v == exp)
			continue;
		bad++;
		SDT_PROBE5(vmm, vmx, nested, veptverify, vcpu->vcpuid, l2gpa, leaf,
		    exp, r);
		if (printed++ < 8)
			printf("nested: B1 verify vcpu%d l2gpa %#lx leaf %#lx "
			    "expected %#lx (r=%d)\n", vcpu->vcpuid, (u_long)l2gpa,
			    (u_long)leaf, (u_long)exp, r);
	}
	if (n > 0)
		k->vs_start = (k->vs_start + VEPT_VERIFY_MAX) % n;
	atomic_add_long(&vept_keep_verify_checked, checked);
	atomic_add_long(&vept_keep_verify_stale, stale);
	atomic_add_long(&vept_keep_verify_mismatch, bad);
	vept_time_note(&vept_t_verify_ns, &vept_t_verify_max_ns, t0);
	return (bad);
}

static void vept_root_wipe(struct vmx_nested *n, int i);

/*
 * B1, retries of the two passes. vept_scan_retries: extra
 * attempts after a race, 0..VEPT_MAX_SCAN_RETRIES (0 = as in 0d5bd14).
 * vept_scan_budget_us: beyond this time since the start of the INVEPT
 * there are no more retries.
 */
#define	VEPT_MAX_SCAN_RETRIES	2
static int vept_scan_retries = 1;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_scan_retries, CTLFLAG_RWTUN,
    &vept_scan_retries, 0,
    "nested: B1, extra attempts of the two passes after a race (0..2)");
static int vept_scan_budget_us = 2000;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_scan_budget_us, CTLFLAG_RWTUN,
    &vept_scan_budget_us, 0,
    "nested: B1, no retries beyond this many us since the start of the INVEPT");
VEPT_CTR(vept_scan_first_pass_ok, "B1: validation succeeded on the first attempt");
VEPT_CTR(vept_scan_retry_1_success, "B1: validation succeeded on the 1st retry");
VEPT_CTR(vept_scan_retry_2_success, "B1: validation succeeded on the 2nd retry");
VEPT_CTR(vept_scan_retry_exhausted, "B1: flush because of a race after the retries");
VEPT_CTR(vept_scan_retry_nonrace_fallback,
    "B1: flush for another reason during a retry");
VEPT_CTR(vept_scan_retry_budget_fallback,
    "B1: flush because the time budget ran out");
VEPT_CTR(vept_scan_retries_done, "B1: retries executed");
VEPT_CTR(vept_scan_bytes_read, "B1: EPT12 bytes read by the two passes");
/*
 * Time per phase (sums in ns, resettable maxima) and, per
 * attempt, the time of the two passes and the leaves kept by successes:
 * the leaves saved by retry n are those retry n-1 would have lost. The
 * vept_scan_budget_us budget caps the TOTAL time since the start of the
 * INVEPT, checked before each new attempt: it is not multiplied by the
 * attempts, but it does not interrupt an attempt already started.
 */
VEPT_CTR(vept_t_scan_ns, "B1: time in the two passes, all attempts (ns)");
VEPT_CTR(vept_t_partial_ns, "B1: partial invalidation and commit time (ns)");
VEPT_CTR(vept_t_full_ns, "B1: flush time in fallbacks (ns)");
VEPT_CTR(vept_t_attempt0_ns, "B1: pass time, first attempt (ns)");
VEPT_CTR(vept_t_attempt1_ns, "B1: pass time, 1st retry (ns)");
VEPT_CTR(vept_t_attempt2_ns, "B1: pass time, 2nd retry (ns)");
VEPT_CTR(vept_retry_1_leaves_saved, "B1: leaves kept by successes on the 1st retry");
VEPT_CTR(vept_retry_2_leaves_saved, "B1: leaves kept by successes on the 2nd retry");
VEPT_CTR(vept_retry_1_leaves_invalidated,
    "B1: leaves invalidated by successes on the 1st retry");
VEPT_CTR(vept_retry_2_leaves_invalidated,
    "B1: leaves invalidated by successes on the 2nd retry");
static u_long vept_t_scan_max_ns, vept_t_partial_max_ns, vept_t_full_max_ns;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_t_scan_max_ns, CTLFLAG_RW,
    &vept_t_scan_max_ns, 0, "B1: maximum of the two passes (ns)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_t_partial_max_ns, CTLFLAG_RW,
    &vept_t_partial_max_ns, 0, "B1: maximum partial invalidation (ns)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_t_full_max_ns, CTLFLAG_RW,
    &vept_t_full_max_ns, 0, "B1: maximum flush (ns)");

static void
vept_time_note(u_long *sum, u_long *max, sbintime_t from)
{
	u_long ns = (u_long)sbttons(sbinuptime() - from);

	atomic_add_long(sum, ns);
	if (max != NULL && ns > *max)
		*max = ns;			/* approximate: no CAS */
}
static u_long vept_scan_max_ns;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vept_scan_max_ns, CTLFLAG_RW,
    &vept_scan_max_ns, 0, "B1: maximum duration of an INVEPT (ns, 0 to reset)");

static void
vept_scan_note_ns(sbintime_t t0)
{
	u_long ns = (u_long)sbttons(sbinuptime() - t0);

	if (ns > vept_scan_max_ns)
		vept_scan_max_ns = ns;		/* approximate: no CAS */
}

/*
 * Deterministic race test, TESTS ONLY:
 * hw.vmm.vmx.vept_test_race = 1 once, 2 on every attempt. Between the first
 * and second pass L0 does what another L1 LP would do: it flips the W bit
 * of an unchanged, writable level-0 EPT12 entry that has a live shadow
 * leaf. The second pass must see the race; the retry must incorporate the
 * change (leaf invalidated, the others kept).
 */
static int vept_test_race = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_test_race, CTLFLAG_RW,
    &vept_test_race, 0,
    "nested: TESTS ONLY, EPT12 write between the passes (1 once, 2 always)");
VEPT_CTR(vept_test_race_injected, "B1: writes injected between the passes");

/*
 * Counters for the EPT02 path (faults, EPT12
 * walks) and the EPT12 table holds, counted per vCPU in
 * vmx_nested.st_vept[] (no shared variables on the hot path) and added here
 * from the slow path (nested_stats_flush). Balance: vst_h_release == sum of
 * counted holds - vst_h_null.
 */
CTASSERT(VST_N <= nitems(((struct vmx_nested *)0)->st_vept));
static u_long vept_st_tot[VST_N];
static u_long vept_st_pk_peak;
#define	VST_SYSCTL(i, name, descr)					\
	SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, name, CTLFLAG_RD,		\
	    &vept_st_tot[i], 0, descr)
VST_SYSCTL(VST_FAULT, vst_fault, "EPT02: faults reaching vmx_vept_fault");
VST_SYSCTL(VST_F_RAM, vst_f_ram, "EPT02: RAM leaves installed");
VST_SYSCTL(VST_F_MMIO, vst_f_mmio, "EPT02: MMIO (BAR) leaves installed");
VST_SYSCTL(VST_F_VIOL_MISSING, vst_f_viol_missing, "EPT02: EPT12 does not map (reflected)");
VST_SYSCTL(VST_F_VIOL_PERM, vst_f_viol_perm, "EPT02: EPT12 denies the access (reflected)");
VST_SYSCTL(VST_F_MISCONF, vst_f_misconf, "EPT02: EPT12 malformed (reflected)");
VST_SYSCTL(VST_F_EMUL, vst_f_emul, "EPT02: L1 MMIO, emulation");
VST_SYSCTL(VST_F_UNREAD, vst_f_unread, "EPT02: EPT12 table unreadable");
VST_SYSCTL(VST_F_REINSTALL, vst_f_reinstall, "EPT02: leaf already present rewritten");
VST_SYSCTL(VST_WALK, vst_walk, "EPT12: walks (fault and emulation)");
VST_SYSCTL(VST_WALK_D1, vst_walk_d1, "EPT12: walks stopped at the 1st level");
VST_SYSCTL(VST_WALK_D2, vst_walk_d2, "EPT12: walks stopped at the 2nd level");
VST_SYSCTL(VST_WALK_D3, vst_walk_d3, "EPT12: walks stopped at the 3rd level");
VST_SYSCTL(VST_WALK_D4, vst_walk_d4, "EPT12: walks down to the 4th level");
VST_SYSCTL(VST_H_WALK3, vst_h_walk3, "EPT12 walk holds, level 3 (PML4)");
VST_SYSCTL(VST_H_WALK2, vst_h_walk2, "EPT12 walk holds, level 2");
VST_SYSCTL(VST_H_WALK1, vst_h_walk1, "EPT12 walk holds, level 1");
VST_SYSCTL(VST_H_WALK0, vst_h_walk0, "EPT12 walk holds, level 0");
VST_SYSCTL(VST_H_L1PAGE, vst_h_l1page, "holds of the L1-GPA page (fault)");
VST_SYSCTL(VST_H_SCAN1, vst_h_scan1, "holds of B1 pass 1");
VST_SYSCTL(VST_H_SCAN2, vst_h_scan2, "holds of B1 pass 2");
VST_SYSCTL(VST_H_SCAN2_REUSE, vst_h_scan2_reuse,
    "B1 pass 2: pass 1 reference reused (holds avoided)");
VST_SYSCTL(VST_H_NULL, vst_h_null, "counted holds that failed (NULL)");
VST_SYSCTL(VST_H_RELEASE, vst_h_release, "counted releases");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vst_pk_peak, CTLFLAG_RD, &vept_st_pk_peak, 0,
    "B1: maximum references held between the passes by one handler");
VST_SYSCTL(VST_T_EXIT_L1, vst_t_exit_l1, "vmx_run: cycles with interrupts disabled after an exit from L1");
VST_SYSCTL(VST_T_EXIT_L1_N, vst_t_exit_l1_n, "vmx_run: exits from L1 measured");
VST_SYSCTL(VST_T_EXIT_L2, vst_t_exit_l2, "vmx_run: cycles with interrupts disabled after an exit from L2");
VST_SYSCTL(VST_T_EXIT_L2_N, vst_t_exit_l2_n, "vmx_run: exits from L2 measured");
VST_SYSCTL(VST_T_ENT_L1, vst_t_ent_l1, "vmx_run: cycles with interrupts disabled before entering L1");
VST_SYSCTL(VST_T_ENT_L1_N, vst_t_ent_l1_n, "vmx_run: entries into L1 measured");
VST_SYSCTL(VST_T_ENT_L2, vst_t_ent_l2, "vmx_run: cycles with interrupts disabled before entering L2");
VST_SYSCTL(VST_T_ENT_L2_N, vst_t_ent_l2_n, "vmx_run: entries into L2 measured");
VST_SYSCTL(VST_T_EXIT_B0, vst_t_exit_b0, "exit stretch < 1 us");
VST_SYSCTL(VST_T_EXIT_B1, vst_t_exit_b1, "exit stretch 1-5 us");
VST_SYSCTL(VST_T_EXIT_B2, vst_t_exit_b2, "exit stretch 5-20 us");
VST_SYSCTL(VST_T_EXIT_B3, vst_t_exit_b3, "exit stretch >= 20 us");
VST_SYSCTL(VST_T_ENT_B0, vst_t_ent_b0, "entry stretch < 1 us");
VST_SYSCTL(VST_T_ENT_B1, vst_t_ent_b1, "entry stretch 1-5 us");
VST_SYSCTL(VST_T_ENT_B2, vst_t_ent_b2, "entry stretch 5-20 us");
VST_SYSCTL(VST_T_ENT_B3, vst_t_ent_b3, "entry stretch >= 20 us");
VST_SYSCTL(VST_T_RDTSC, vst_t_rdtsc, "cycles of two back-to-back rdtsc (1/256 sample)");
VST_SYSCTL(VST_T_RDTSC_N, vst_t_rdtsc_n, "vst_t_rdtsc samples");
static u_long vept_st_tmax[4];
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vst_tmax_exit_l1, CTLFLAG_RD, &vept_st_tmax[0], 0,
    "vmx_run: maximum exit stretch from L1 (cycles)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vst_tmax_exit_l2, CTLFLAG_RD, &vept_st_tmax[1], 0,
    "vmx_run: maximum exit stretch from L2 (cycles)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vst_tmax_ent_l1, CTLFLAG_RD, &vept_st_tmax[2], 0,
    "vmx_run: maximum entry stretch into L1 (cycles)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, vst_tmax_ent_l2, CTLFLAG_RD, &vept_st_tmax[3], 0,
    "vmx_run: maximum entry stretch into L2 (cycles)");

/*
 * One stretch of vmx_run with interrupts disabled, per vCPU (runs with
 * interrupts off, on the vCPU itself: no atomics). base = sum, base+1 =
 * count; bucket0 = first of the four classes; imax = index of the maximum.
 */
static uint64_t vst_cycles_us;		/* TSC cycles per microsecond, at first use */

void
vst_span(struct vmx_nested *n, int base, int bucket0, int imax, uint64_t c)
{
	uint64_t f = vst_cycles_us;

	if (__predict_false(f == 0))
		f = vst_cycles_us = MAX(tsc_freq / 1000000, 1);
	n->st_vept[base] += c;
	n->st_vept[base + 1]++;
	n->st_vept[bucket0 + (c < f ? 0 : c < 5 * f ? 1 : c < 20 * f ? 2 : 3)]++;
	if (c > n->st_tmax[imax])
		n->st_tmax[imax] = c;
}

void
vept_stats_flush(struct vmx_nested *n)
{
	u_long p;
	int i;

	for (i = 0; i < VST_N; i++) {
		if (n->st_vept[i] != 0) {
			atomic_add_long(&vept_st_tot[i], n->st_vept[i]);
			n->st_vept[i] = 0;
		}
	}
	while ((p = vept_st_pk_peak) < n->st_vept_pk_peak &&
	    !atomic_cmpset_long(&vept_st_pk_peak, p, n->st_vept_pk_peak))
		;
	for (i = 0; i < 4; i++) {
		while ((p = vept_st_tmax[i]) < n->st_tmax[i] &&
		    !atomic_cmpset_long(&vept_st_tmax[i], p, n->st_tmax[i]))
			;
	}
}

/* COUNTED hold and release (the only counted sites): see the balance above. */
static uint64_t *
vept_hold(struct vmx_vcpu *vcpu, uint64_t gpa, void **cookie, int site)
{
	uint64_t *p;

	p = vm_gpa_hold(vcpu->vcpu, gpa, PAGE_SIZE, VM_PROT_READ, cookie);
	vcpu->nested->st_vept[site]++;
	if (p == NULL)
		vcpu->nested->st_vept[VST_H_NULL]++;
	return (p);
}

static void
vept_rel(struct vmx_vcpu *vcpu, void *cookie)
{
	vm_gpa_release(cookie);
	vcpu->nested->st_vept[VST_H_RELEASE]++;
}

/*
 * With vept_scan_hold_keep=1 B1 pass 1 keeps the reference
 * to each table's page and pass 2 reuses it instead of holding again. There
 * are still TWO passes, complete and separate, and the second one RE-READS
 * the entries (atomic_load_64 on the page): only the hold is saved. The page
 * is the one a new hold would return: the table's GPA (e->gpa) changes only
 * in walks of the same vCPU, which do not run during the handler, and the
 * GPA->HPA mapping changes only with all vCPUs IDLE (mapping generation).
 * All references are released at the end of EVERY attempt, even on a race,
 * budget or error; a retry takes them again from scratch. If the reference
 * buffer cannot be allocated, the handler works as with 0.
 */
static int vept_scan_hold_keep = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, vept_scan_hold_keep, CTLFLAG_RWTUN,
    &vept_scan_hold_keep, 0,
    "nested: B1, pass 2 reuses pass 1's reference (0 = no)");

/* release the references held by pass 1 and not yet consumed */
static void
vept_pk_release(struct vmx_vcpu *vcpu, struct vept_obs *o)
{
	int t;

	for (t = 0; t < VEPT_OBS_HASH; t++) {
		if (o->pk[t].cookie != NULL) {
			vept_rel(vcpu, o->pk[t].cookie);
			o->pk[t].cookie = NULL;
			o->pk[t].page = NULL;
		}
	}
	o->pk_live = 0;
}

static bool
vept_leaf_present(uint64_t *tbl, uint64_t l2gpa)
{
	int level;

	for (level = 3; level > 0; level--) {
		if ((tbl[EPT_IDX(l2gpa, level)] & EPT_RWX) == 0)
			return (false);
		tbl = (uint64_t *)PHYS_TO_DMAP(EPT_ADDR(
		    tbl[EPT_IDX(l2gpa, level)]));
	}
	return ((tbl[EPT_IDX(l2gpa, 0)] & EPT_RWX) != 0);
}

static void
vept_test_race_inject(struct vmx_vcpu *vcpu, struct vept_obs_ent *e, int j)
{
	uint64_t *page;
	void *ck;

	page = vm_gpa_hold(vcpu->vcpu, e->gpa, PAGE_SIZE,
	    VM_PROT_READ | VM_PROT_WRITE, &ck);
	if (page == NULL)
		return;
	if (atomic_load_64(&page[j]) & EPT_PG_WRITE)
		atomic_clear_64(&page[j], EPT_PG_WRITE);
	else
		atomic_set_64(&page[j], EPT_PG_WRITE);
	vm_gpa_release(ck);
	atomic_add_long(&vept_test_race_injected, 1);
	if (vept_test_race == 1)
		vept_test_race = 0;
}

/*
 * L1 INVEPT that hits slot i's root. Returns true if the root was
 * kept, false if emptied.
 *  1. first pass: for every tracked table, the entries that differ from the
 *     snapshot; each gives an L2-GPA range (2^(12+9L) at the table's base)
 *     and goes in the change list, with the value read;
 *  2. second pass: ALL tracked tables are re-read, including those found
 *     unchanged, and must equal snapshot + changes; otherwise another L1
 *     LP is writing while we read (a conservative detector,
 *     not a proof of atomicity): 1 and 2 are redone up to
 *     vept_scan_retries times, then everything is emptied;
 *  3. ranges sorted and merged, shadow leaves zeroed, hw INVEPT due;
 *  4. only then, in the snapshots, only the changed entries.
 * NOT TRUE: "a write after the second pass will be seen by the next
 * INVEPT, which L1 has to do anyway". After an INVEPT on an LP that LP has no translations for that EPTP, and L1 may
 * change EPT12 as often as it likes without another INVEPT on that LP until the LP re-enters the partition: a
 * hypervisor that sends the shootdown only to the LPs currently running the partition is correct by construction. That
 * is why the kept root is revalidated at the first entry (hw.vmm.vmx.vept_keep_reentry, vmx_vept_prepare): with 1 here
 * and at re-entry, with 2 only at re-entry.
 *
 */
/* re-entry: 0 at INVEPT; 1 at the first entry after an INVEPT (classifies the changed entries). */
static bool
vept_keep_invept(struct vmx_vcpu *vcpu, int i, int reentry)
{
	struct vmx_nested *n = vcpu->nested;
	struct vept_slot *s = &n->vept_slot[i];
	struct vept_kslot *k = &n->vept_ks[i];
	struct vept_obs *o = n->vept_obs[i];
	struct vept_obs_ent *e;
	uint64_t *page, span, expect, v, live = k->leaves, inval = 0, bytes = 0;
	sbintime_t t0 = sbinuptime(), ts, ta, tp;
	void *cookie;
	int fb = 0, nr = 0, nc = 0, t, j, c, m, ntr = 0;
	int attempt = 0, retries, inj_t, inj_j;
	bool keep_ref = false;

	KASSERT(curthread->td_critnest == 0,
	    ("%s: shadow modified in a critical section", __func__));
	if (k->nokeep)
		fb |= VEPT_FB_NOKEEP;
	if (k->force_full)
		fb |= VEPT_FB_FORCE;
	if (o == NULL)
		fb |= VEPT_FB_NOMEM;
	else {
		ntr = o->n;
		if (o->nomem)			/* memory cap, not too many tables */
			fb |= VEPT_FB_NOMEM;
		else if (o->overflow)
			fb |= VEPT_FB_OVERFL;
		if (o->rng == NULL)
			o->rng = vept_diag_alloc(VEPT_RNG_MAX *
			    sizeof(struct vept_rng));
		if (o->chg == NULL)
			o->chg = vept_diag_alloc(VEPT_RNG_MAX *
			    sizeof(struct vept_chg));
		if (o->rng == NULL || o->chg == NULL)
			fb |= VEPT_FB_NOMEM;
	}
	if (fb != 0)
		goto full;

	/*
	 * 1 + 2, repeated at most vept_scan_retries times if the second pass
	 * finds a race. Each attempt starts again from the
	 * PERSISTENT snapshots, which no attempt modifies: snapshot A, first
	 * read B, second C -> the next attempt sees A -> C, not B -> C. Shadow
	 * and snapshots are touched only after a successful validation. Past
	 * the time budget, flush.
	 */
	retries = MIN(MAX(vept_scan_retries, 0), VEPT_MAX_SCAN_RETRIES);
	/* Decided once per handler, the same for every attempt */
	keep_ref = vept_scan_hold_keep != 0;
	if (keep_ref && o->pk == NULL &&
	    (o->pk = vept_diag_alloc(VEPT_OBS_HASH * sizeof(struct vept_pk))) == NULL)
		keep_ref = false;
	KASSERT(o->pk == NULL || o->pk_live == 0,
	    ("%s: EPT12 references left over from a previous handler", __func__));
	ts = sbinuptime();
	for (attempt = 0;; attempt++) {
		ta = sbinuptime();
		nc = 0;
		inj_t = -1;
		inj_j = 0;
		/* 1. changed entries */
		for (t = 0; t < VEPT_OBS_HASH && fb == 0; t++) {
			e = &o->ent[t];
			e->chg_first = nc;
			e->chg_n = 0;
			if (e->gpa == 0)
				continue;
			page = vept_hold(vcpu, e->gpa, &cookie, VST_H_SCAN1);
			if (page == NULL) {
				fb |= VEPT_FB_UNREAD;
				break;
			}
			bytes += PAGE_SIZE;
			span = 1ULL << (12 + 9 * (e->level & 3));
			for (j = 0; j < 512; j++) {
				v = atomic_load_64(&page[j]);
				if (v == e->snap[j]) {
					if (vept_test_race != 0 && inj_t < 0 &&
					    e->level == 0 && !e->ambiguous &&
					    (v & EPT_PG_WRITE) != 0 &&
					    vept_leaf_present(s->root, e->base +
					    (uint64_t)j * PAGE_SIZE)) {
						inj_t = t;
						inj_j = j;
					}
					continue;
				}
				if (e->ambiguous)
					fb |= VEPT_FB_AMBIG;
				else if (e->level >= 3)
					fb |= VEPT_FB_L3;
				else if (nc >= VEPT_RNG_MAX)
					fb |= VEPT_FB_NRNG;
				if (fb != 0)
					break;
				o->chg[nc].val = v;
				o->chg[nc].ent = t;
				o->chg[nc].j = j;
				o->rng[nc].start = e->base + (uint64_t)j * span;
				o->rng[nc].end = o->rng[nc].start + span;
				nc++;
			}
			if (keep_ref) {
				/* the reference passes to pass 2 (or to the release) */
				o->pk[t].page = page;
				o->pk[t].cookie = cookie;
				if (++o->pk_live > (int)n->st_vept_pk_peak)
					n->st_vept_pk_peak = o->pk_live;
			} else
				vept_rel(vcpu, cookie);
			e->chg_n = nc - e->chg_first;
		}
		if (fb != 0) {
			if (keep_ref)
				vept_pk_release(vcpu, o);	/* no pass 2 */
			break;
		}

		/* test: an "other LP" writes between the passes */
		if (inj_t >= 0)
			vept_test_race_inject(vcpu, &o->ent[inj_t], inj_j);

		/* 2. re-read all tables (entries are ALWAYS re-read) */
		for (t = 0; t < VEPT_OBS_HASH && fb == 0; t++) {
			e = &o->ent[t];
			if (e->gpa == 0)
				continue;
			if (keep_ref && o->pk[t].cookie != NULL) {
				page = o->pk[t].page;
				cookie = o->pk[t].cookie;
				o->pk[t].page = NULL;
				o->pk[t].cookie = NULL;
				o->pk_live--;
				n->st_vept[VST_H_SCAN2_REUSE]++;
			} else
				page = vept_hold(vcpu, e->gpa, &cookie, VST_H_SCAN2);
			if (page == NULL) {
				fb |= VEPT_FB_UNREAD;
				break;
			}
			bytes += PAGE_SIZE;
			c = e->chg_first;
			m = c + e->chg_n;
			for (j = 0; j < 512; j++) {
				expect = (c < m && o->chg[c].j == (uint32_t)j) ?
				    o->chg[c++].val : e->snap[j];
				if (atomic_load_64(&page[j]) != expect) {
					fb |= VEPT_FB_RACE;
					break;
				}
			}
			vept_rel(vcpu, cookie);
		}
		/* end of attempt: unconsumed references (race midway through
		 * pass 2, unreadable table) are released HERE, always */
		if (keep_ref)
			vept_pk_release(vcpu, o);
		vept_time_note(attempt == 0 ? &vept_t_attempt0_ns :
		    attempt == 1 ? &vept_t_attempt1_ns : &vept_t_attempt2_ns,
		    NULL, ta);
		if (fb != VEPT_FB_RACE || attempt >= retries)
			break;
		if (sbttons(sbinuptime() - t0) > (int64_t)vept_scan_budget_us *
		    1000) {
			atomic_add_long(&vept_scan_retry_budget_fallback, 1);
			break;
		}
		atomic_add_long(&vept_scan_retries_done, 1);
		fb = 0;			/* new transaction from the snapshots */
	}
	atomic_add_long(&vept_scan_bytes_read, bytes);
	vept_time_note(&vept_t_scan_ns, &vept_t_scan_max_ns, ts);
	tp = sbinuptime();
	if (fb != 0) {
		if (fb == VEPT_FB_RACE && attempt > 0)
			atomic_add_long(&vept_scan_retry_exhausted, 1);
		else if (attempt > 0)
			atomic_add_long(&vept_scan_retry_nonrace_fallback, 1);
		goto full;
	}
	atomic_add_long(attempt == 0 ? &vept_scan_first_pass_ok :
	    attempt == 1 ? &vept_scan_retry_1_success :
	    &vept_scan_retry_2_success, 1);

	/*
	 * At re-entry every changed entry is a change made AFTER the last INVEPT on this vCPU and
	 * never invalidated here. Old = snapshot (not yet updated, step 4), new = value read. For harmful entries the live
	 * shadow leaves in their range are counted BEFORE removing them (step 3): they are the leaves the VP would have
	 * used stale. The first eight are printed.
	 */
	if (reentry) {
		uint64_t vec, nuo, fd;

		for (c = 0; c < nc; c++) {
			e = &o->ent[o->chg[c].ent];
			vec = e->snap[o->chg[c].j];
			nuo = o->chg[c].val;
			if (!vept_entry_harmful(vec, nuo)) {
				atomic_add_long(&vept_reentry_entries_harmless, 1);
				continue;
			}
			atomic_add_long(&vept_reentry_entries_harmful, 1);
			fd = vept_count_range(s->root, 3, 0, o->rng[c].start, o->rng[c].end);
			atomic_add_long(&vept_reentry_leaves_harmful, fd);
			/*
			 * Only for a slot marked with value 1 (also validated at INVEPT) is a change
			 * seen here necessarily later than the INVEPT. The pages of the live leaves are recorded BEFORE
			 * removing them (step 3): their next faults are the accesses value 0 would have made stale.
			 */
			if (reentry == 1 && fd != 0) {
				if (o->vv == NULL)
					o->vv = vept_diag_alloc(sizeof(struct vept_vv));
				if (o->vv != NULL) {
					o->vv->t_reentry = sbinuptime();
					vept_vv_list_range(o->vv, s->root, 3, 0, o->rng[c].start, o->rng[c].end,
					    vept_vv_type(vec, nuo), k, o->vv->t_reentry, e->level);
				} else
					atomic_add_long(&vept_stale_overflow, fd);
			}
			if (atomic_fetchadd_int(&vept_reentry_prints, 1) < 8)
				printf("vept reentry: vcpu%d eptp12=%#lx table=%#lx lvl=%d idx=%u old=%#lx new=%#lx "
				    "l2gpa=[%#lx,%#lx) leaves_live=%lu ms_since_invept=%ld entries_elsewhere=%u other_eptp12=%#lx\n",
				    vcpu->vcpuid, (u_long)s->eptp12, (u_long)e->gpa, e->level, o->chg[c].j, (u_long)vec,
				    (u_long)nuo, (u_long)o->rng[c].start, (u_long)o->rng[c].end, (u_long)fd,
				    (long)(sbttons(sbinuptime() - k->t_invept) / 1000000), k->others_n,
				    (u_long)k->other_eptp12);
		}
	}

	/* 3. merged ranges, leaves zeroed */
	nr = nc;
	if (nr > 1) {
		qsort(o->rng, nr, sizeof(struct vept_rng), vept_rng_cmp);
		for (c = 0, j = 1; j < nr; j++) {
			if (o->rng[j].start <= o->rng[c].end) {
				if (o->rng[j].end > o->rng[c].end)
					o->rng[c].end = o->rng[j].end;
			} else
				o->rng[++c] = o->rng[j];
		}
		nr = c + 1;
	}
	for (j = 0; j < nr; j++)
		inval += vept_zap_range(s->root, 3, 0, o->rng[j].start,
		    o->rng[j].end);
	k->leaves -= inval;
	if (inval != 0) {
		n->vept_flush_pending = true;
		n->vept_flush_cause |= 1;	/* L1 INVEPT */
	}

	/* 4. snapshots: only the changed entries, after the invalidations */
	for (c = 0; c < nc; c++)
		o->ent[o->chg[c].ent].snap[o->chg[c].j] = o->chg[c].val;

	if (vept_verify_hpa && vept_verify(vcpu, o, s->eptp12, s->root, k) != 0) {
		fb |= VEPT_FB_VERIFY;
		goto full;
	}
	vept_time_note(&vept_t_partial_ns, &vept_t_partial_max_ns, tp);
	if (attempt == 1) {
		atomic_add_long(&vept_retry_1_leaves_saved, k->leaves);
		atomic_add_long(&vept_retry_1_leaves_invalidated, inval);
	} else if (attempt == 2) {
		atomic_add_long(&vept_retry_2_leaves_saved, k->leaves);
		atomic_add_long(&vept_retry_2_leaves_invalidated, inval);
	}
	atomic_add_long(&vept_keep_partial_invepts, 1);
	atomic_add_long(&vept_keep_retained_leaves, k->leaves);
	atomic_add_long(&vept_keep_invalidated_leaves, inval);
	atomic_add_long(&vept_leaves_zapped_partial, inval);
	SDT_PROBE6(vmm, vmx, nested, veptkeep, vcpu->vcpuid, s->eptp12, live,
	    inval, (uint64_t)nr | (uint64_t)nc << 32, VEPT_KEEP_A5(0, ntr, t0));
	vept_scan_note_ns(t0);
	return (true);

full:
	atomic_add_long(&vept_keep_full_fallbacks, 1);
	if (fb & VEPT_FB_RACE)
		atomic_add_long(&vept_keep_scan_race_fallbacks, 1);
	atomic_add_long(&vept_keep_invalidated_leaves, live);
	atomic_add_long((fb & VEPT_FB_RACE) ? &vept_leaves_zapped_race :
	    (fb & VEPT_FB_AMBIG) ? &vept_leaves_zapped_alias :
	    (fb & (VEPT_FB_OVERFL | VEPT_FB_NRNG | VEPT_FB_NOMEM)) ?
	    &vept_leaves_zapped_capacity :
	    (fb & VEPT_FB_NOKEEP) ? &vept_leaves_zapped_backing :
	    (fb & VEPT_FB_FORCE) ? &vept_leaves_zapped_force :
	    &vept_leaves_zapped_other, live);
	/* The "capacity" counter split into its three causes */
	if ((fb & (VEPT_FB_RACE | VEPT_FB_AMBIG)) == 0) {
		if (fb & VEPT_FB_NOMEM)
			atomic_add_long(&vept_leaves_zapped_nomem, live);
		else if (fb & VEPT_FB_OVERFL)
			atomic_add_long(&vept_leaves_zapped_overflow, live);
		else if (fb & VEPT_FB_NRNG)
			atomic_add_long(&vept_leaves_zapped_nrng, live);
	}
	SDT_PROBE6(vmm, vmx, nested, veptkeep, vcpu->vcpuid, s->eptp12, live,
	    live, (uint64_t)nr | (uint64_t)nc << 32, VEPT_KEEP_A5(fb, ntr, t0));
	tp = sbinuptime();
	vept_root_wipe(n, i);
	vept_time_note(&vept_t_full_ns, &vept_t_full_max_ns, tp);
	vept_scan_note_ns(t0);
	return (false);
}


/*
 * Prepare the shadow root for the current EPTP12: reuse the one already
 * built for the same EPTP12, otherwise allocate an EMPTY one (or empty the
 * least recently used, beyond VEPT_NROOTS). MAY SLEEP (malloc/free): it must
 * be called in the slow path BEFORE the VMCS02's VMPTRLD, because VMPTRLD
 * does critical_enter (panic "malloc: called with spinlock or critical
 * section held", kvm-unit-tests 'EPT A/D disabled'). With a valid root L2
 * enters and the shadow is filled on demand in vmx_vept_fault; returning an
 * invalid EPTP would make every entry fail (chicken and egg).
 */
static void vept_wipe(uint64_t *root);

void
vmx_vept_prepare(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c = nested_current_cache(n);
	uint64_t eptp12 = (c != NULL) ? vmcs12_read_field(c, VMCS_EPTP) : 0;
	struct vept_slot *s, *pick = NULL;
	int i;

	if (n->vept_keep)
		vmx_vept_memgen_sync(vcpu);	/* before reusing a root */
	/*
	 * Root already built for this EPTP12 (Hyper-V VTL switch): it is
	 * reused AS IS. Its entries are valid until L1 executes INVEPT, which
	 * empties them all (vmx_vept_invept); vmx_run invalidates the root's
	 * TLB at every entry into L2.
	 */
	for (i = 0; i < VEPT_NROOTS; i++) {
		s = &n->vept_slot[i];
		if (s->root != NULL && s->eptp12 == eptp12) {
			pick = s;
			break;
		}
	}
	if (pick == NULL) {
		/* free slot, otherwise the least recently used (emptied) */
		for (i = 0; i < VEPT_NROOTS; i++) {
			s = &n->vept_slot[i];
			if (s->root == NULL) {
				pick = s;
				break;
			}
			if (pick == NULL || s->used < pick->used)
				pick = s;
		}
		if (pick->root == NULL) {
			pick->root = vept_page_alloc();
			n->vept_ks[pick - n->vept_slot].to_validate = false;
		} else {
			atomic_add_long(&vept_leaves_zapped_lru,
			    n->vept_ks[pick - n->vept_slot].leaves);
			vept_root_wipe(n, pick - n->vept_slot);
			vept_dist_clear(n->vept_obs[pick - n->vept_slot]);
		}
		pick->eptp12 = eptp12;
	}
	pick->used = ++n->vept_tick;
	n->vept_root = pick->root;
	n->vept_eptp12 = eptp12;
	/*
	 * Phase A2: A/D on the shadow root ONLY if the VM
	 * offers them (vmx->nested_ad, frozen) and L1 has enabled them in its
	 * EPTP12 (bit 6). Roots are distinct per full EPTP12 (prepare compares
	 * the whole eptp12), so the same address with a different A/D mode uses
	 * a different slot.
	 */
	n->vept_ad = vcpu->vmx->nested_ad && (eptp12 & EPT_PG_AD_ENABLE) != 0;
	/*
	 * First entry into L2 with a root an INVEPT has kept -> validation (the two passes of
	 * vept_keep_invept with reentry=1: every changed entry is a change made after the INVEPT). We are in the slow
	 * path, before the VMPTRLD: sleeping is allowed. The other slots still to be validated count this as an entry
	 * elsewhere.
	 */
	if (n->vept_keep) {
		int pi = (int)(pick - n->vept_slot), j;
		struct vept_kslot *pk = &n->vept_ks[pi];

		for (j = 0; j < VEPT_NROOTS; j++) {
			if (j != pi && n->vept_ks[j].to_validate) {
				n->vept_ks[j].others_n++;
				n->vept_ks[j].other_eptp12 = eptp12;
			}
		}
		if (pk->to_validate) {
			pk->to_validate = false;
			atomic_add_long(&vept_reentry_validations, 1);
			if (!vept_keep_invept(vcpu, pi, pk->marked_mode == 2 ? 2 : 1))
				atomic_add_long(&vept_reentry_fallback, 1);
		}
	}
}

/* Shadow EPTP (root) to write into the VMCS02: WB, 4 levels. Does not
 * sleep: vmx_vept_prepare has already prepared the root. */
uint64_t
vmx_vept_eptp(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;

	KASSERT(n->vept_root != NULL, ("%s: shadow root not prepared",
	    __func__));
	/*
	 * EPTP format (SDM 24.6.11): bits 2:0 memory type (6 = WB), bits 5:3
	 * walk length - 1 (3). NOT EPT_PG_MEMORY_TYPE, which is for leaf
	 * entries (bits 5:3): it gave 0x38 = UC with walk length 8, an invalid
	 * EPTP (INVEPT -> VM-instruction error 28, kvm-unit-tests EPT A/D
	 * disabled).
	 */
	return (vtophys(n->vept_root) | 6UL | (3UL << 3) |
	    (n->vept_ad ? EPT_PG_AD_ENABLE : 0));	/* A2: A/D if L1 enabled them */
}

/* Empty the root's subtables (not the root itself) and zero it. */
static void vept_free_level(uint64_t *tbl, int level);

/* Empty a root while KEEPING it, so an EPTP already written in the VMCS02
 * stays valid. */
static void
vept_wipe(uint64_t *root)
{
	int i;

	for (i = 0; i < 512; i++) {
		if ((root[i] & EPT_RWX) != 0 && (root[i] & EPT_PG_PS) == 0)
			vept_free_level((uint64_t *)PHYS_TO_DMAP(
			    EPT_ADDR(root[i])), 2);
		root[i] = 0;
	}
}

/* Empty slot i's root and its observations (the cumulative diagnostic set
 * stays: it is reset only if the slot changes EPTP12). */
static void
vept_root_wipe(struct vmx_nested *n, int i)
{
	vept_wipe(n->vept_slot[i].root);
	if (n->vept_obs[i] != NULL)	/* Empty root, even with value 0 no stale leaves */
		vept_vv_flush(n->vept_obs[i]->vv, false);
	vept_obs_reset(n->vept_obs[i]);
	n->vept_ks[i].leaves = 0;
	n->vept_ks[i].nokeep = false;
	n->vept_ks[i].force_full = false;
	n->vept_ks[i].wipe_now = false;
	n->vept_ks[i].to_validate = false;	/* Empty root, nothing to validate */
	n->vept_ks[i].vs_n = 0;		/* verification reservoir */
	n->vept_ks[i].vs_start = 0;
}

/*
 * L1 INVEPT. All-context (type 2): empty all roots. Single-context (type 1,
 * Only the roots built for
 * an EPTP12 with the same PHYSICAL BASE (bits 51:12) as the descriptor's
 * -- all of them, if more than one -- because the SDM associates
 * translations with bits 51:12 and not with the EPTP attributes. The
 * others (the other VTL, the other partition) stay: previously they were
 * all emptied on every Hyper-V single-context INVEPT (~50/s), with
 * ~150 000 EPT violations/s to rebuild them (phase A). Emptying the whole
 * root is enough: single-context is not single-address.
 * The TLB for the shadow EPTP is invalidated by vmx_run at every re-entry
 * into L2 (single-context INVEPT on the current root; the others get it
 * when they become current again), as before. Roots are per vCPU
 * (vmx_nested): nothing is shared between vCPUs. Returns the number of
 * roots emptied.
 */
#define	VEPT_EPTP_BASE	0x000ffffffffff000ULL	/* bit 51:12 */

int
vmx_vept_invept(struct vmx_vcpu *vcpu, uint64_t type, uint64_t eptp, int *kept)
{
	struct vmx_nested *n = vcpu->nested;
	struct vept_slot *s;
	int i, wiped = 0;

	*kept = 0;
	atomic_add_long(type == 1 ? &vept_invept_single : &vept_invept_all, 1);
	for (i = 0; i < VEPT_NROOTS; i++) {
		s = &n->vept_slot[i];
		if (s->root == NULL)
			continue;
		if (type == 1 && (s->eptp12 & VEPT_EPTP_BASE) !=
		    (eptp & VEPT_EPTP_BASE)) {
			atomic_add_long(&vept_invept_roots_unmatched, 1);
			continue;
		}
		atomic_add_long(&vept_invept_roots_matched, 1);
		/* The INVEPT closes the window value 0 would have had */
		if (n->vept_obs[i] != NULL)
			vept_vv_flush(n->vept_obs[i]->vv, true);
		if (vept_diag)		/* phase C: measure only, BEFORE emptying */
			vept_obs_scan(vcpu, n->vept_obs[i], s->eptp12,
			    s->root);
		if (n->vept_keep) {
			/*
			 * Mark the slot and revalidate it on the next L2 entry.
			 * Do not keep a leaf checked only at INVEPT: L1 can change
			 * EPT12 before that entry.
			 */
			n->vept_ks[i].marked_mode = vept_keep_reentry;
			n->vept_ks[i].to_validate = true;
			n->vept_ks[i].t_invept = sbinuptime();
			n->vept_ks[i].others_n = 0;
			n->vept_ks[i].other_eptp12 = 0;
			atomic_add_long(&vept_reentry_marked, 1);
			(*kept)++;
			atomic_add_long(&vept_invept_roots_kept, 1);
			continue;
		}
		atomic_add_long(&vept_leaves_zapped_keep0, n->vept_ks[i].leaves);
		atomic_add_long(&vept_invept_roots_fallback, 1);
		vept_root_wipe(n, i);
		wiped++;
	}
	return (wiped);
}

/* Free the shadow tables (recursive over the inner levels). */
static void
vept_free_level(uint64_t *tbl, int level)
{
	int i;

	if (level > 0) {
		for (i = 0; i < 512; i++) {
			if ((tbl[i] & EPT_RWX) != 0 && (tbl[i] & EPT_PG_PS) == 0) {
				uint64_t *sub =
				    (uint64_t *)PHYS_TO_DMAP(EPT_ADDR(tbl[i]));
				vept_free_level(sub, level - 1);
			}
		}
	}
	vept_page_free(tbl);
}

void
vmx_vept_flush(struct vmx_nested *n)
{
	int i;

	for (i = 0; i < VEPT_NROOTS; i++) {
		if (n->vept_slot[i].root != NULL) {
			vept_free_level(n->vept_slot[i].root, 3);
			n->vept_slot[i].root = NULL;
		}
		n->vept_slot[i].eptp12 = 0;
		n->vept_slot[i].used = 0;
		vept_obs_free(n->vept_obs[i]);
		n->vept_obs[i] = NULL;
		memset(&n->vept_ks[i], 0, sizeof(n->vept_ks[i]));
	}
	n->vept_flush_pending = false;
	n->vept_root = NULL;
	n->vept_eptp12 = 0;
}

/*
 * Walk EPT12 (in L1 memory) for l2gpa. Returns VEPT_OK with l1gpa and
 * perm (R/W/X, intersection of the levels); VEPT_VIOL if an entry is not
 * present (perm = those accumulated so far, for the qualification);
 * VEPT_MISCONF for a malformed entry (SDM 28.3.3.1: writable without being
 * readable, or a leaf with reserved memory type 2/3/7); -1 if an L1 table
 * is not readable.
 */
static int
ept12_translate(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa,
    uint64_t *l1gpa, uint64_t *perm, struct vept_obs *obs)
{
	uint64_t tbl_gpa, pte, acc, mt;
	uint64_t *page;
	void *cookie;
	int level, idx;

	tbl_gpa = EPT_ADDR(eptp12);
	acc = EPT_RWX;
	*perm = 0;
	vcpu->nested->st_vept[VST_WALK]++;
	for (level = 3; level >= 0; level--) {
		idx = EPT_IDX(l2gpa, level);
		page = vept_hold(vcpu, tbl_gpa, &cookie, VST_H_WALK3 + (3 - level));
		if (page == NULL)
			return (-1);
		/* Depth = tables read, counted at the last one */
		if (level == 0)
			vcpu->nested->st_vept[VST_WALK_D4]++;
		/* a single read: L1 memory can change underneath */
		pte = atomic_load_64(&page[idx]);
		vept_obs_note(obs, tbl_gpa, level, page, idx, pte, level >= 3 ?
		    0 : l2gpa & ~((1ULL << (12 + 9 * (level + 1))) - 1));
		vept_rel(vcpu, cookie);
		if (level > 0 && ((pte & EPT_RWX) == 0 || (pte & 0x3) == 0x2 ||
		    (pte & EPT_PG_PS) != 0))
			vcpu->nested->st_vept[VST_WALK_D1 + (3 - level)]++;
		if ((pte & EPT_RWX) == 0)
			return (VEPT_VIOL);		/* not present */
		if ((pte & 0x3) == 0x2)
			return (VEPT_MISCONF);		/* W without R */
		acc &= pte;				/* ∩ R/W/X permissions */
		if (level == 0 || (pte & EPT_PG_PS) != 0) {
			uint64_t mask = (1ULL << (12 + 9 * level)) - 1;

			mt = (pte >> 3) & 0x7;
			if (mt == 2 || mt == 3 || mt == 7)
				return (VEPT_MISCONF);	/* reserved type */
			*l1gpa = (EPT_ADDR(pte) & ~mask) | (l2gpa & mask);
			/* bits 0-2 permissions; bits 3-6 the leaf's memtype and IPAT
			 * (VEPT_PERM_ATTR): every consumer masks with EPT_RWX */
			*perm = (acc & EPT_RWX) | (pte & VEPT_PERM_ATTR);
			return (VEPT_OK);
		}
		tbl_gpa = EPT_ADDR(pte);
	}
	return (VEPT_VIOL);
}

/*
 * L2 GPA -> L1 GPA with a given EPTP12, for the hypercall recorder (input and
 * output pages). Reads EPT12 only, no snapshot; may sleep.
 */
int
vmx_vept_l2_a_l1(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa, uint64_t *l1gpa)
{
	uint64_t perm;

	if (ept12_translate(vcpu, eptp12, l2gpa, l1gpa, &perm, NULL) != VEPT_OK || (perm & EPT_PG_READ) == 0)
		return (-1);
	return (0);
}

/*
 * Phase A2: set the A/D flags in L1's EPT12 entries,
 * as the hardware does when L1 enables A/D in its EPTP (like KVM in
 * update_accessed_dirty_bits). Walks the same tables as ept12_translate,
 * but holding each page for WRITING, and writes with compare-and-exchange
 * on the value read: A at every level walked, D on the leaf if the access
 * is a write. If the CAS fails (L1 changed the entry) it returns 1 and the
 * caller redoes the walk. *leaf_dirty receives the leaf's D state after the
 * update (for protect_clean_gpte: clean leaf -> shadow without W). Slow
 * path only (vm_gpa_hold may sleep). Does not touch the keeping snapshots:
 * our A/D writes stay visible to the comparison at INVEPT, which treats
 * them as a change (conservative invalidation).
 * Returns 0 ok, -1 unreadable table, 1 start over.
 */
static int
nested_ept12_ad_mark(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa,
    bool write, bool *leaf_dirty)
{
	uint64_t tbl_gpa, pte, want;
	uint64_t *page;
	void *cookie;
	int level, idx;

	*leaf_dirty = false;
	tbl_gpa = EPT_ADDR(eptp12);
	for (level = 3; level >= 0; level--) {
		idx = EPT_IDX(l2gpa, level);
		page = vm_gpa_hold(vcpu->vcpu, tbl_gpa, PAGE_SIZE,
		    VM_PROT_READ | VM_PROT_WRITE, &cookie);
		if (page == NULL)
			return (-1);
		pte = atomic_load_64(&page[idx]);
		if ((pte & EPT_RWX) == 0) {	/* became not present */
			vm_gpa_release(cookie);
			return (1);		/* redo the walk */
		}
		if (level == 0 || (pte & EPT_PG_PS) != 0) {
			/* leaf: A always, D if a write */
			want = pte | EPT_PG_A | (write ? EPT_PG_M : 0);
			if (want != pte &&
			    !atomic_cmpset_64(&page[idx], pte, want)) {
				vm_gpa_release(cookie);
				return (1);
			}
			*leaf_dirty = (want & EPT_PG_M) != 0;
			vm_gpa_release(cookie);
			return (0);
		}
		/* intermediate table: A only */
		want = pte | EPT_PG_A;
		if (want != pte && !atomic_cmpset_64(&page[idx], pte, want)) {
			vm_gpa_release(cookie);
			return (1);
		}
		vm_gpa_release(cookie);
		tbl_gpa = EPT_ADDR(pte);
	}
	return (1);
}

/* Install a 4K shadow leaf: l2gpa -> hpa with permissions and memtype WB. */
static int
vept_install(struct vmx_nested *n, struct vept_kslot *k, uint64_t l2gpa,
    uint64_t hpa, uint64_t perm, uint64_t attr)
{
	uint64_t *tbl = n->vept_root;
	int level, idx;

	for (level = 3; level > 0; level--) {
		idx = EPT_IDX(l2gpa, level);
		if ((tbl[idx] & EPT_RWX) == 0) {
			uint64_t *np = vept_page_alloc();
			tbl[idx] = vtophys(np) | EPT_RWX;
		}
		tbl = (uint64_t *)PHYS_TO_DMAP(EPT_ADDR(tbl[idx]));
	}
	idx = EPT_IDX(l2gpa, 0);
	if ((tbl[idx] & EPT_RWX) == 0) {
		k->leaves++;
		if (vept_verify_hpa)
			vept_vs_note(k, l2gpa);	/* verification candidates */
	} else
		n->st_vept[VST_F_REINSTALL]++;
	tbl[idx] = (hpa & ~0xfffULL) | (perm & EPT_RWX) | (attr & VEPT_PERM_ATTR);
	return (0);
}

/* Slot of the current root (vept_root not NULL). */
static int
vept_cur_slot(struct vmx_nested *n)
{
	int i;

	for (i = 0; i < VEPT_NROOTS; i++)
		if (n->vept_slot[i].root == n->vept_root)
			return (i);
	panic("%s: current root %p without a slot", __func__, n->vept_root);
}

/*
 * Memory type of an EPT02 RAM leaf = composition EPT12 -> EPT01, as the
 * hardware would do it. EPT01 for RAM is WB; with vm.pmap.ept_ipat=1
 * (default) it also has IPAT and forces WB on everything, and then EPT02
 * forces it too. With ept_ipat=0 (this host: VT-d without snoop control,
 * GPU in passthrough) EPT01 honors the guest PAT and the EPT12 leaf
 * decides (L1's memtype and IPAT): L2's PAT applies as on real hardware.
 * EPT02 used to always force WB+IPAT: the Hyper-V root saw its
 * non-coherent UC/WC DMA buffers as WB, and the RTX 2080 Ti gave code 43
 * without a single interrupt.
 * ept_ipat is a read-only tunable: it is read once (vept_ipat_init).
 */
static int vept_l0_ipat = 1;

/*
 * Read at module load (SYSINIT: kldload or boot context). NOT from the
 * vCPU thread: that is a bhyve thread in capability mode, and the sysctl,
 * without CTLFLAG_CAPRD, would answer ECAPMODE (the first version read it
 * there, the fallback forced WB+IPAT and the fix had no effect).
 */
static void
vept_ipat_init(void *arg __unused)
{
	size_t len;
	int v;

	len = sizeof(v);
	if (kernel_sysctlbyname(curthread, "vm.pmap.ept_ipat", &v, &len, NULL,
	    0, NULL, 0) != 0) {
		printf("vmm: EPT02, vm.pmap.ept_ipat illeggibile: RAM WB+IPAT\n");
		v = 1;
	}
	vept_l0_ipat = v != 0;
	printf("vmm: EPT02, RAM leaves: %s (vm.pmap.ept_ipat=%d)\n",
	    vept_l0_ipat ? "WB+IPAT forced" : "memtype/IPAT from EPT12", v);
}
SYSINIT(vept_ipat, SI_SUB_DRIVERS, SI_ORDER_ANY, vept_ipat_init, NULL);

static uint64_t
vept_ram_attr(uint64_t perm)
{

	if (vept_l0_ipat)
		return (EPT_PG_MEMORY_TYPE(6) | EPT_PG_IGNORE_PAT);
	atomic_add_long(&vept_ram_pat_ept12, 1);
	return (perm & VEPT_PERM_ATTR);
}

/*
 * EPT violation while the vCPU is in L2 (VMCS02 current, VMCS12 uses EPT).
 * Returns 0 if it installed the shadow and L2 can be re-entered; 1 if the
 * access must be reflected to L1 (EPT12 denies it or EPT01 does not map it).
 */
int
vmx_vept_fault(struct vmx_vcpu *vcpu, uint64_t l2gpa, uint64_t qual,
    uint64_t *l1gpa, uint64_t *perm)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c = nested_current_cache(n);
	struct vept_kslot *k;
	struct vept_obs *obs = NULL;
	uint64_t eptp12, hpa, access, host_perm, ram_perm, l1pagegpa;
	void *p, *ck;
	int host_prot, r;
	bool ad_clean_now = false;	/* A2: clean EPT12 leaf -> shadow without W */
	bool vv_no_w = false;	/* Page in the set read -> shadow without W */
	struct vept_vv_ent *x_vv = NULL;	/* Page in the set, to classify */

	/*
	 * SLOW PATH (vCPU FROZEN, no VMCS loaded): sleeping is allowed here
	 * (vm_gpa_hold, malloc M_WAITOK). Outcomes: VEPT_OK shadow installed,
	 * restart in L2; VEPT_VIOL / VEPT_MISCONF to reflect to L1; VEPT_MMIO
	 * L1 maps L2 to one of its addresses that is not RAM; VEPT_HOSTDENY
	 * EPT12 grants but L0 refuses the L1 page (the vCPU is stopped).
	 */
	n->st_vept[VST_FAULT]++;
	if (c == NULL)
		return (VEPT_VIOL);
	eptp12 = vmcs12_read_field(c, VMCS_EPTP);
	if (n->vept_root == NULL || n->vept_eptp12 != eptp12)
		vmx_vept_prepare(vcpu);		/* align root and EPTP12 */
	k = &n->vept_ks[vept_cur_slot(n)];

	/* an untracked walk makes the root unkeepable until the next
	 * flush */
	if (vept_diag || n->vept_keep) {
		obs = vept_obs_get(n, n->vept_root);
		if (obs == NULL && n->vept_keep)
			k->force_full = true;
	}
	/* Before any reflection to L1 (W removed: Hyper-V now sees it) */
	if (obs != NULL && obs->vv != NULL && obs->vv->n > 0)
		x_vv = vept_vv_access(vcpu, obs->vv, l2gpa, qual, eptp12, &vv_no_w);
	r = ept12_translate(vcpu, eptp12, l2gpa, l1gpa, perm, obs);
	if (k->wipe_now) {
		/*
		 * the walk saw a changed entry in an ambiguous table or in
		 * the PML4. Root emptied NOW and the walk redone on the empty
		 * root (its tables are snapshotted again). If it happens again
		 * (table changed between two visits of the same walk) it is
		 * emptied again and the walk stays untracked: force_full.
		 */
		atomic_add_long(&vept_keep_walk_wipes, 1);
		atomic_add_long(&vept_leaves_zapped_walkfull, k->leaves);
		vept_root_wipe(n, vept_cur_slot(n));
		r = ept12_translate(vcpu, eptp12, l2gpa, l1gpa, perm, obs);
		if (k->wipe_now) {
			atomic_add_long(&vept_keep_walk_wipes, 1);
			atomic_add_long(&vept_leaves_zapped_walkfull, k->leaves);
			vept_root_wipe(n, vept_cur_slot(n));
			k->force_full = true;
		}
	}
	if (r < 0) {
		n->st_vept[VST_F_UNREAD]++;
		if (x_vv != NULL)
			vept_vv_frame(vcpu, obs->vv, x_vv, l2gpa, qual, 1, 0, 0, eptp12);
		return (VEPT_VIOL);		/* L1 table unreadable */
	}
	if (r != VEPT_OK) {
		if (x_vv != NULL)
			vept_vv_frame(vcpu, obs->vv, x_vv, l2gpa, qual, 1, 0, 0, eptp12);
		n->st_vept[r == VEPT_MISCONF ? VST_F_MISCONF : VST_F_VIOL_MISSING]++;
		return (r);
	}
	/*
	 * Access type (qualification: bit 0 R, 1 W, 2 X, same bits as the EPT
	 * permissions) against L1's permissions. It used not to be compared:
	 * the entry was installed with L1's permissions, L2 redid the access,
	 * the hardware faulted again and we spun.
	 */
	access = qual & EPT_RWX;
	if ((access & ~*perm) != 0) {
		if (x_vv != NULL) {	/* New HPA for the comparison */
			void *pq, *cq;
			uint64_t hq = 0;

			pq = vept_hold(vcpu, *l1gpa & ~(uint64_t)PAGE_MASK, &cq, VST_H_L1PAGE);
			if (pq != NULL) {
				hq = DMAP_TO_PHYS((vm_offset_t)pq);
				vept_rel(vcpu, cq);
			}
			vept_vv_frame(vcpu, obs->vv, x_vv, l2gpa, qual, pq != NULL ? 0 : 2, hq, *perm, eptp12);
		}
		n->st_vept[VST_F_VIOL_PERM]++;
		return (VEPT_VIOL);
	}
	/*
	 * Phase A2: if L1 uses A/D (current root with bit 6), A is set on the
	 * levels and D on the leaf in the EPT12 entries. A still CLEAN leaf
	 * (D=0) is installed without W (protect_clean_gpte): L2's first write
	 * will redo this fault and set D. *perm keeps EPT12's REAL permissions,
	 * used above for the access check, so the fault caused by removing W in
	 * the shadow is never reflected as an L1 violation.
	 */
	if (n->vept_ad) {
		bool leaf_dirty;
		int ad_r, tries;

		for (tries = 0; tries < 8; tries++) {
			ad_r = nested_ept12_ad_mark(vcpu, eptp12, l2gpa,
			    (qual & 0x2) != 0, &leaf_dirty);
			if (ad_r != 1)
				break;
		}
		if (ad_r == -1) {
			n->st_vept[VST_F_UNREAD]++;
			return (VEPT_VIOL);	/* table unreadable */
		}
		if (ad_r == 1)
			return (VEPT_VIOL);	/* too many conflicts: reflect, L2 retries */
		if ((qual & 0x2) == 0 && !leaf_dirty)
			ad_clean_now = true;	/* clean leaf: shadow without W */
	}
	/*
	 * vm_gpa_hold brings the L1 page into memory if needed. Only retain its
	 * HPA in the shadow EPT when guest memory is wired.
	 *
	 * EPT12 has already granted the access here, so a refusal below is
	 * L0's, not L1's: it must never be reflected to L1 as an EPT
	 * violation (L1 would find nothing to fix and re-enter L2 forever).
	 * Nor is it MMIO: bhyve's device emulation would not reach the mapped
	 * backing (a boot ROM read would return all ones). VEPT_HOSTDENY makes
	 * the caller stop the vCPU (fail-stop).
	 */
	l1pagegpa = trunc_page(*l1gpa);
	p = vept_hold(vcpu, l1pagegpa, &ck, VST_H_L1PAGE);
	if (p != NULL) {
		/* The shadow EPT holds this HPA beyond vm_gpa_release(). */
		host_prot = vm_mem_wired(vcpu->vmx->vm, l1pagegpa) ?
		    vm_mem_prot(vcpu->vmx->vm, l1pagegpa) : -1;
		if (host_prot < 0) {
			vept_rel(vcpu, ck);
			goto host_denied;
		}
		hpa = DMAP_TO_PHYS((vm_offset_t)p);
		vept_rel(vcpu, ck);
		n->st_vept[VST_F_RAM]++;
		host_perm = 0;
		if (host_prot & VM_PROT_READ)
			host_perm |= EPT_PG_READ;
		if (host_prot & VM_PROT_WRITE)
			host_perm |= EPT_PG_WRITE;
		if (host_prot & VM_PROT_EXECUTE)
			host_perm |= EPT_PG_EXECUTE;
		ram_perm = *perm & host_perm;
		if ((access & ~ram_perm) != 0)
			goto host_denied;
		/* A2: EPT12 leaf still clean -> shadow without W (memtype still
		 * comes from the real permissions, vept_ram_attr uses *perm) */
		ram_perm = (ad_clean_now || vv_no_w) ?
		    (ram_perm & ~(uint64_t)EPT_PG_WRITE) : ram_perm;
		if (x_vv != NULL)	/* Compare frames before installing */
			vept_vv_frame(vcpu, obs->vv, x_vv, l2gpa, qual, 0, hpa, *perm, eptp12);
		vept_install(n, k, l2gpa, hpa, ram_perm, vept_ram_attr(*perm));
		return (VEPT_OK);
	}
	goto not_ram;

host_denied:
	if (x_vv != NULL)	/* Nothing installed: different frame */
		vept_vv_frame(vcpu, obs->vv, x_vv, l2gpa, qual, 2, 0, *perm, eptp12);
	return (VEPT_HOSTDENY);

not_ram:
	/*
	 * Not RAM. There is a host page only for a passthrough BAR, and ppt
	 * decides that (ppt_is_mmio), not EPT01: everything else is a device
	 * emulated by L0, as for L1's accesses (the MSI-X table pages stay out
	 * of the segments, emulated by bhyve). pmap_extract at the 4K page
	 * level does NOT look at the PTE's valid bit: with the page table
	 * present (a nearby BAR already mapped in the same 2M region) it
	 * returned the address OFFSET for an empty PTE, not 0, and here host
	 * page 0 was installed in place of the emulated AHCI registers
	 * (the root under Hyper-V lost its disk when the passed-
	 * through device started).
	 * That is why the address is also
	 * aligned to the page.
	 */
	if (x_vv != NULL)	/* The new translation is not RAM: different frame */
		vept_vv_frame(vcpu, obs->vv, x_vv, l2gpa, qual, 2, 0, *perm, eptp12);
	if (!ppt_is_mmio(vcpu->vmx->vm, *l1gpa)) {
		n->st_vept[VST_F_EMUL]++;
		return (VEPT_MMIO);		/* device emulated by L0 */
	}
	hpa = pmap_extract(vcpu->vmx->pmap, trunc_page(*l1gpa));
	if (hpa == 0) {
		/*
		 * A passthrough device's BAR is an OBJT_SG object in the VM's
		 * map, inserted WITHOUT prefault (vmm_mmio_alloc): its EPT01
		 * entry is created at L1's first fault (vm_handle_paging ->
		 * vm_fault). If L2 touches it first, pmap_extract returns 0 and
		 * we used to conclude "device emulated by L1": the access went
		 * to bhyve's emulator, which does not expect it for BAR pages
		 * outside the MSI-X table (it keeps them PROT_NONE on purpose)
		 * -> SIGSEGV in passthru_read_locked on the
		 * first L2 read of a passthrough GPU BAR at
		 * BAR0+0xa00). Here we do the same vm_fault L1 would do (only on
		 * a ppt BAR: the filter is above).
		 */
		WITNESS_WARN(WARN_GIANTOK | WARN_SLEEPOK, NULL,
		    "vmx_vept_fault: vm_fault on a passthrough BAR");
		if (vm_fault(&vm_vmspace(vcpu->vmx->vm)->vm_map,
		    trunc_page(*l1gpa), (qual & 0x2) != 0 ? VM_PROT_WRITE :
		    VM_PROT_READ, VM_FAULT_NORMAL, NULL) == KERN_SUCCESS) {
			hpa = pmap_extract(vcpu->vmx->pmap, trunc_page(*l1gpa));
			if (hpa != 0)
				atomic_add_long(&vept_mmio_faulted_in, 1);
		}
	}
	if (hpa != 0) {
		k->nokeep = true;		/* MMIO never kept */
		n->st_vept[VST_F_MMIO]++;
		/* MMIO: UC like EPT01 (VM_MEMATTR_UNCACHEABLE); at most RW:
		 * EPT01 does not grant X on device memory */

		vept_install(n, k, l2gpa, hpa, (*perm & (EPT_PG_READ |
		    EPT_PG_WRITE)) & (ad_clean_now ? ~(uint64_t)EPT_PG_WRITE :
		    ~0ULL), EPT_PG_MEMORY_TYPE(0) | EPT_PG_IGNORE_PAT);
		return (VEPT_OK);
	}
	n->st_vept[VST_F_EMUL]++;
	return (VEPT_MMIO);			/* device emulated by L1 */
}

/*
 * vmmops nested_gpa (vm_gla2gpa, ptp_hold): L2 GPA -> L1 GPA, to emulate an
 * L2 instruction. Identity outside L2 or if the VMCS12 does not use EPT
 * (then L2-GPA == L1-GPA).
 */
int
vmx_vept_l1gpa(struct vmx_vcpu *vcpu, uint64_t gpa, int prot, uint64_t *out)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint64_t perm;

	*out = gpa;
	if (n == NULL || !n->in_l2 || (c = nested_current_cache(n)) == NULL ||
	    (vmcs12_proc2(c) &
	    PROCBASED2_ENABLE_EPT) == 0)
		return (0);
	if (ept12_translate(vcpu, vmcs12_read_field(c, VMCS_EPTP), gpa, out,
	    &perm, NULL) != VEPT_OK || (prot & ~perm & EPT_RWX) != 0)
		return (EFAULT);
	return (0);
}

/*
 * vmmops nested_gpa for the emulator (ptp_hold, final translation of
 * _vm_gla2gpa). H2 (AUDIT-PTP-HOLD): an EFAULT here used to
 * become a vm_run error and kill the VM, triggerable by L2 with a PTE
 * pointing at one of its GPAs that L1 does not map. The hardware walk would
 * have given L1 an EPT violation (or misconfiguration): with
 * VM_NGPA_RECORD it is recorded in emu_viol, like vmx_vept_ptp_write for
 * H1, and EJUSTRETURN is returned; delivery is the same (vmx_run -> slow
 * path -> nested_ept_emul_reflect), before any new entry into L2.
 * Semantics identical to the hardware path (vmx_vept_fault): unreadable L1
 * table = violation; malformed entry = misconfiguration (reason 49,
 * qualification 0). Violation qualification (SDM, Exit Qualification for
 * EPT Violations): bits 0-2 access type (fetch = bit 2 only; an L2 page
 * table entry is READ: bit 0, with EPTP12[6]=0 the EPT A/D flags are not
 * exposed), bits 3-5 L1's permissions (0 if not present), bit 7 linear
 * address valid, bit 8 = 1 only for the final address, and only then bits
 * 9-11 (advanced information, a capability passed to L1 by
 * nested_msrs_init). Without VM_NGPA_RECORD (vm_gla2gpa_nofault) it stays
 * EFAULT.
 */
/*
 * EPT permissions the access really needs (pure: the userland test bench
 * extracts it from the source). A fetch (vmm_fetch_instruction asks for
 * READ|EXECUTE) needs only X, like the hardware walk: also asking for R
 * would give L1 a FALSE violation on an executable page without R, and a
 * loop (the hardware executes, the emulator denies). Data needs R and/or W
 * as requested; an L2 page table entry is read.
 */
static uint64_t
vept_emul_need(int prot, int flags)
{
	if ((flags & VM_NGPA_FINAL) == 0)
		return (EPT_PG_READ);
	if (prot & VM_PROT_EXECUTE)
		return (EPT_PG_EXECUTE);
	return (((prot & VM_PROT_READ) ? EPT_PG_READ : 0) |
	    ((prot & VM_PROT_WRITE) ? EPT_PG_WRITE : 0));
}

/* Qualification of the emulator's violation (see below); pure: the
 * userland test bench extracts it from the source. Bits 0-2 = the access requested. */
static uint64_t
vept_emul_qual(int prot, int flags, uint64_t perm)
{
	uint64_t need, qual;

	need = vept_emul_need(prot, flags);
	qual = ((need & EPT_PG_READ) ? EPT_VIOLATION_DATA_READ : 0) |
	    ((need & EPT_PG_WRITE) ? EPT_VIOLATION_DATA_WRITE : 0) |
	    ((need & EPT_PG_EXECUTE) ? EPT_VIOLATION_INST_FETCH : 0);
	qual |= ((perm & EPT_RWX) << 3) | EPT_VIOLATION_GLA_VALID;
	if (flags & VM_NGPA_FINAL) {
		qual |= EPT_VIOLATION_XLAT_VALID;
		if (flags & VM_NGPA_LA_US)
			qual |= 1UL << 9;
		if (flags & VM_NGPA_LA_RW)
			qual |= 1UL << 10;
		if (flags & VM_NGPA_LA_XD)
			qual |= 1UL << 11;
	}
	return (qual);
}

int
vmx_vept_l1gpa_emul(struct vmx_vcpu *vcpu, uint64_t gpa, int prot,
    uint64_t gla, int flags, uint64_t *out)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint64_t perm;
	int r;

	*out = gpa;
	if (n == NULL || !n->in_l2 || (c = nested_current_cache(n)) == NULL ||
	    (vmcs12_proc2(c) & PROCBASED2_ENABLE_EPT) == 0)
		return (0);
	r = ept12_translate(vcpu, vmcs12_read_field(c, VMCS_EPTP), gpa, out,
	    &perm, NULL);
	if (r == VEPT_OK && (vept_emul_need(prot, flags) & ~perm) == 0)
		return (0);
	if ((flags & VM_NGPA_RECORD) == 0)
		return (EFAULT);
	/* a single cause: the first in program order (the caller stops at
	 * the first fault, so we never get here with one pending) */
	if (n->emu_viol) {
		atomic_add_long(&vept_h2_already, 1);
		return (EJUSTRETURN);
	}
	n->emu_viol_gpa = gpa;
	n->emu_viol_gla = gla;
	n->emu_viol_vmcs12 = n->current_vmcs12;
	if (r == VEPT_MISCONF) {
		n->emu_viol_reason = EXIT_REASON_EPT_MISCONFIG;
		n->emu_viol_qual = 0;
		atomic_add_long(&vept_h2_misconf, 1);
	} else {
		if (r < 0) {
			atomic_add_long(&vept_h2_unread, 1);
			perm = 0;
		} else if (r != VEPT_OK)
			perm = 0;		/* not present: permissions 0 */
		atomic_add_long((flags & VM_NGPA_FINAL) ? &vept_h2_viol_final :
		    &vept_h2_viol_ptp, 1);
		n->emu_viol_reason = EXIT_REASON_EPT_FAULT;
		n->emu_viol_qual = vept_emul_qual(prot, flags, perm);
	}
	n->emu_viol = true;
	return (EJUSTRETURN);
}

/*
 * vmmops nested_ptp_write (session 1d): before
 * L0's emulator writes A/D into the L2 page table entry at GPA 'ptegpa'.
 * The hardware walk does the same update as a WRITE access to the page
 * table page (with EPTP12[6]=0 the EPT A/D flags are not involved): if L1's
 * EPT does not grant W, L1 sees an EPT violation (cases H/H_D of 1d,
 * qualification RD|WR|permissions|GLA valid, bit 8 = 0, GPA = the entry).
 * Here it is only recorded: the slow path reflects it
 * (nested_ept_emul_reflect), before any new entry into L2. Outside an L2
 * with EPT (including when L0 emulates an L1 instruction) there is nothing
 * to check.
 */
int
vmx_vept_ptp_write(struct vmx_vcpu *vcpu, uint64_t ptegpa, uint64_t l1held,
    uint64_t gla, bool *denied)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint64_t l1gpa, perm;

	*denied = false;
	if (n == NULL || !n->in_l2 || (c = nested_current_cache(n)) == NULL ||
	    (vmcs12_proc2(c) & PROCBASED2_ENABLE_EPT) == 0)
		return (0);
	/*
	 * The page has just been read with R (ptp_hold). VEPT_VIOL (not
	 * present), VEPT_MISCONF or an unreadable L1 table (<0) here mean that
	 * L1 changed EPT12 meanwhile: the walk restarts from the root (EAGAIN).
	 * None of these becomes a violation here (only "W
	 * denied with a valid translation"), and none becomes a new fatal error
	 *: on the next round ptp_hold decides, as before.
	 */
	if (ept12_translate(vcpu, vmcs12_read_field(c, VMCS_EPTP), ptegpa,
	    &l1gpa, &perm, NULL) != VEPT_OK) {
		atomic_add_long(&vept_ptp_write_retry_xlate, 1);
		return (EAGAIN);
	}
	/*
	 * The permission applies to the page being written.
	 * The cmpset will write into the page held by ptp_hold (L1-GPA
	 * 'l1held'); if EPT12 now sends the same L2 GPA to another L1 page,
	 * neither the old nor the new permission authorizes writing into the
	 * held page: no write, no violation, the walk restarts. The L1-GPA is
	 * enough: L1 memory changes mapping (L1-GPA -> HPA) only with all vCPUs
	 * IDLE (vmx_vept_memgen_sync), never with this vCPU FROZEN in emulation;
	 * so the same L1-GPA = the same host page. EPTP12 is the same as
	 * ptp_hold's: only L1 changes it, with VMWRITE and VMRESUME on this
	 * vCPU, which does not run during emulation.
	 */
	if ((l1gpa & ~(uint64_t)PAGE_MASK) != (l1held & ~(uint64_t)PAGE_MASK)) {
		atomic_add_long(&vept_ptp_write_retry_remap, 1);
		return (EAGAIN);
	}
	if ((perm & EPT_PG_WRITE) != 0)
		return (0);
	*denied = true;
	n->emu_viol = true;
	n->emu_viol_reason = EXIT_REASON_EPT_FAULT;
	n->emu_viol_gpa = ptegpa;
	n->emu_viol_gla = gla;
	n->emu_viol_vmcs12 = n->current_vmcs12;
	n->emu_viol_qual = EPT_VIOLATION_DATA_READ | EPT_VIOLATION_DATA_WRITE |
	    ((perm & EPT_RWX) << 3) | EPT_VIOLATION_GLA_VALID;
	return (0);
}

/*
 * Probe 9: shadow EPT leaf entry for l2gpa (0 if absent), to compare the
 * host page the hardware sees with the expected one.
 */
uint64_t
vmx_vept_shadow_entry(struct vmx_vcpu *vcpu, uint64_t l2gpa)
{
	uint64_t *tbl = vcpu->nested->vept_root, e;
	int level;

	if (tbl == NULL)
		return (0);
	for (level = 3; level > 0; level--) {
		e = tbl[EPT_IDX(l2gpa, level)];
		if ((e & EPT_RWX) == 0)
			return (0);
		tbl = (uint64_t *)PHYS_TO_DMAP(EPT_ADDR(e));
	}
	return (tbl[EPT_IDX(l2gpa, 0)]);
}

/*
 * * 4-level paging) seen two ways, for every table and for the final page:
 * (a) as L1 sees it, i.e. EPT12 read LIVE + host page from vm_gpa_hold;
 * (b) as the hardware sees it, i.e. the current root's shadow EPT02 leaf.
 * The PTE is read from both host pages. Path (a) is followed. Slow path
 * only (vm_gpa_hold may sleep), with the shadow root already aligned to
 * the VMCS12's EPTP12 (vmx_vept_prepare).
 */
uint64_t
vmx_vept_diag_walk(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t cr3,
    uint64_t gla, const char *tag)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t tgpa, l1, perm, sh, exp, pte_e, pte_s, *p, m;
	void *ck;
	int lvl, r, idx;

	tgpa = cr3 & 0x000ffffffffff000ULL;
	for (lvl = 3; lvl >= -1; lvl--) {
		idx = lvl >= 0 ? (int)((gla >> (12 + 9 * lvl)) & 0x1ff) : 0;
		l1 = perm = 0;
		r = ept12_translate(vcpu, eptp12, tgpa, &l1, &perm, NULL);
		sh = n->vept_root != NULL ? vept_leaf_get(n->vept_root, tgpa) : 0;
		exp = pte_e = pte_s = 0;
		if (r == VEPT_OK && (p = vm_gpa_hold(vcpu->vcpu,
		    l1 & ~(uint64_t)PAGE_MASK, PAGE_SIZE, VM_PROT_READ,
		    &ck)) != NULL) {
			exp = DMAP_TO_PHYS((vm_offset_t)p);
			if (lvl >= 0)
				pte_e = atomic_load_64(&p[idx]);
			vm_gpa_release(ck);
		}
		if ((sh & EPT_RWX) != 0 && lvl >= 0)
			pte_s = atomic_load_64(&((uint64_t *)PHYS_TO_DMAP(
			    EPT_ADDR(sh)))[idx]);
		printf("nested_diag_pfinj   %s %s l2gpa=%#lx | live EPT12 r=%d "
		    "l1gpa=%#lx perm=%#lx hpa=%#lx | EPT02=%#lx%s | real pte=%#lx "
		    "pte via EPT02=%#lx%s\n", tag, lvl >= 0 ? (lvl == 3 ? "PML4" :
		    lvl == 2 ? "PDPT" : lvl == 1 ? "PD  " : "PT  ") : "PAGE",
		    (u_long)tgpa, r, (u_long)l1, (u_long)perm, (u_long)exp,
		    (u_long)sh, ((sh & EPT_RWX) != 0 && EPT_ADDR(sh) != exp) ?
		    " <-- HPA DIFFERS" : ((sh & EPT_RWX) == 0 ? " (absent)" : ""),
		    (u_long)pte_e, (u_long)pte_s, ((sh & EPT_RWX) != 0 &&
		    lvl >= 0 && pte_s != pte_e) ? " <-- PTE DIFFERS" : "");
		if (lvl < 0)
			return (tgpa);		/* L2-GPA of the final page */
		if (r != VEPT_OK || (pte_e & 1) == 0)
			return (0);
		if (lvl > 0 && (pte_e & 0x80) != 0) {
			m = (1ULL << (12 + 9 * lvl)) - 1;
			tgpa = ((pte_e & 0x000ffffffffff000ULL & ~m) |
			    (gla & m)) & ~(uint64_t)PAGE_MASK;
			lvl = 0;		/* next round: the final page */
			continue;
		}
		tgpa = pte_e & 0x000ffffffffff000ULL;
	}
	return (0);
}

/*
 * SILENT walk of the code at
 * L2's linear address gla, for records E0/E2. L2's tables are read from L1
 * memory (live EPT12, as Hyper-V's emulator does); up to 16 bytes of the
 * final page are copied both from L1 (vm_gpa_hold) and from the current
 * EPT02 shadow leaf (what the CPU executes). This is not a read of the
 * CPU's instruction buffer: it is the contents of the two pages at that
 * moment. Read only, slow path (vm_gpa_hold may sleep).
 */
int
vmx_vept_diag_code(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t cr3,
    uint64_t gla, struct vept_diag_code *o)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t tgpa, l1, perm, pte, m, sh, *p;
	void *ck;
	int lvl, r, idx, k;

	memset(o, 0, sizeof(*o));
	tgpa = cr3 & 0x000ffffffffff000ULL;
	for (lvl = 3; lvl >= 0; lvl--) {
		idx = (int)((gla >> (12 + 9 * lvl)) & 0x1ff);
		l1 = perm = 0;
		r = ept12_translate(vcpu, eptp12, tgpa, &l1, &perm, NULL);
		if (r != VEPT_OK) {
			o->r = r;
			o->fail_lvl = lvl + 1;	/* 4 = PML4 ... 1 = PT */
			return (-1);
		}
		p = vm_gpa_hold(vcpu->vcpu, l1 & ~(uint64_t)PAGE_MASK, PAGE_SIZE,
		    VM_PROT_READ, &ck);
		if (p == NULL) {
			o->r = -1;
			o->fail_lvl = lvl + 1;
			return (-1);
		}
		pte = atomic_load_64(&p[idx]);
		vm_gpa_release(ck);
		o->pte[3 - lvl] = pte;
		if ((pte & 1) == 0) {
			o->fail_lvl = lvl + 1;
			return (-1);
		}
		if (lvl > 0 && (pte & 0x80) != 0) {
			m = (1ULL << (12 + 9 * lvl)) - 1;
			tgpa = ((pte & 0x000ffffffffff000ULL & ~m) | (gla & m)) &
			    ~(uint64_t)PAGE_MASK;
			break;
		}
		tgpa = pte & 0x000ffffffffff000ULL;
	}
	o->l2gpa = tgpa;
	l1 = perm = 0;
	o->r = ept12_translate(vcpu, eptp12, tgpa, &l1, &perm, NULL);
	o->l1gpa = l1;
	o->perm = perm;
	sh = n->vept_root != NULL ? vept_leaf_get(n->vept_root, tgpa) : 0;
	o->shadow = sh;
	k = (int)(PAGE_SIZE - (gla & PAGE_MASK));
	if (k > 16)
		k = 16;
	o->nbytes = k;
	if (o->r == VEPT_OK && (p = vm_gpa_hold(vcpu->vcpu,
	    l1 & ~(uint64_t)PAGE_MASK, PAGE_SIZE, VM_PROT_READ, &ck)) != NULL) {
		o->hpa_l1 = DMAP_TO_PHYS((vm_offset_t)p);
		memcpy(o->b_l1, (char *)p + (gla & PAGE_MASK), k);
		vm_gpa_release(ck);
		o->ok_l1 = 1;
	}
	if ((sh & EPT_RWX) != 0) {
		memcpy(o->b_sh, (char *)PHYS_TO_DMAP(EPT_ADDR(sh)) +
		    (gla & PAGE_MASK), k);
		o->ok_sh = 1;
	}
	return (0);
}

/*
 * Diagnostics: address of the EPT12 entry that translates
 * l2gpa (the leaf, or the higher-level entry where the walk stops: absent
 * or large), so it can later be read with ONE memory access at every E0
 * and next to every operation in the ring. L1 memory is wired: the table's
 * page does not move while the VM lives, so the DMAP pointer stays valid
 * even after vm_gpa_release (refused if the memory is not wired). If
 * Hyper-V replaces the table, the pointer stays on the old one: the
 * comparison with E2's walk shows it. May sleep (vm_gpa_hold).
 */
uint64_t *
vmx_vept_ept12_entry_ptr(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa,
    uint64_t *egpa, int *lvlp)
{
	uint64_t t, v, *p;
	void *ck;
	int lvl, idx;

	t = eptp12 & VEPT_EPTP_BASE;
	for (lvl = 3; lvl >= 0; lvl--) {
		idx = (int)((l2gpa >> (12 + 9 * lvl)) & 0x1ff);
		if (!vm_mem_wired(vcpu->vmx->vm, t))
			return (NULL);
		p = vm_gpa_hold(vcpu->vcpu, t, PAGE_SIZE, VM_PROT_READ, &ck);
		if (p == NULL)
			return (NULL);
		v = atomic_load_64(&p[idx]);
		vm_gpa_release(ck);
		if (lvl == 0 || (v & EPT_RWX) == 0 || (v & EPT_PG_PS) != 0) {
			*egpa = t + (uint64_t)idx * sizeof(uint64_t);
			*lvlp = lvl;
			return (&p[idx]);
		}
		t = EPT_ADDR(v);
	}
	return (NULL);
}

/*
 * For the L2-GPA page (the code page at
 * the fetch #PF injected by L1), the EPT12 PT table and its LIVE entry
 * against the B1 keeping SNAPSHOT (or "not tracked"), with the root's
 * flags. Together with the last INVEPT processed by this vCPU it separates
 * (a) a leaf that survived an INVEPT from (b) a window before the INVEPT.
 * Read only, slow path (vm_gpa_hold may sleep).
 */
void
vmx_vept_diag_keepstate(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa)
{
	struct vmx_nested *n = vcpu->nested;
	struct vept_obs *o;
	struct vept_obs_ent *e = NULL;
	struct vept_kslot *k;
	uint64_t t, v = 0, *p;
	void *ck;
	int lvl, idx = 0, slot = -1, i;

	for (i = 0; i < VEPT_NROOTS; i++)
		if (n->vept_slot[i].root != NULL && (n->vept_slot[i].eptp12 &
		    VEPT_EPTP_BASE) == (eptp12 & VEPT_EPTP_BASE))
			slot = i;
	t = eptp12 & VEPT_EPTP_BASE;
	for (lvl = 3; lvl >= 0; lvl--) {
		idx = (int)((l2gpa >> (12 + 9 * lvl)) & 0x1ff);
		p = vm_gpa_hold(vcpu->vcpu, t, PAGE_SIZE, VM_PROT_READ, &ck);
		if (p == NULL) {
			printf("nested_diag_pfinj   keep: EPT12 table %#lx "
			    "unreadable\n", (u_long)t);
			return;
		}
		v = atomic_load_64(&p[idx]);
		vm_gpa_release(ck);
		if (lvl == 0 || (v & EPT_RWX) == 0 || (v & EPT_PG_PS) != 0)
			break;
		t = EPT_ADDR(v);
	}
	o = slot >= 0 ? n->vept_obs[slot] : NULL;
	if (o != NULL)
		e = vept_obs_find(o, t);
	k = slot >= 0 ? &n->vept_ks[slot] : NULL;
	printf("nested_diag_pfinj   keep: slot=%d keep=%d force_full=%d nokeep=%d "
	    "overflow=%d tracciate=%d | EPT12 lvl%d tab=%#lx[%d] viva=%#lx "
	    "snapshot=%s%#lx%s\n", slot, n->vept_keep, k ? k->force_full : -1,
	    k ? k->nokeep : -1, o ? o->overflow : -1, o ? o->n : -1, lvl,
	    (u_long)t, idx, (u_long)v,
	    e == NULL ? "NOT TRACKED " : (e->ambiguous ? "ambiguous " : ""),
	    e != NULL ? (u_long)e->snap[idx] : 0UL,
	    (e != NULL && e->snap[idx] != v) ? " <-- SNAPSHOT DIFFERS" : "");
}

/*
 * B1, L0 mapping generation. A shadow leaf contains
 * the HPA taken from vm_gpa_hold: with the root kept for a long time, a
 * mapping removed or redone would make it wrong. The generation changes
 * only with all vCPUs IDLE (ioctl with LOCK_ALL_VCPUS), so never during a
 * slow path or a vmx_run: comparing it at the start of the slow path, in
 * vmx_vept_prepare and in vmx_run before every entry into L2 is enough.
 */
void
vmx_vept_memgen_sync(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t g = vm_memmap_generation(vcpu->vmx->vm);
	int i, inv = 0;

	for (i = 0; i < VEPT_NROOTS; i++) {
		if (n->vept_ks[i].memgen == g)
			continue;
		if (n->vept_slot[i].root != NULL) {
			atomic_add_long(&vept_leaves_zapped_memgen,
			    n->vept_ks[i].leaves);
			vept_root_wipe(n, i);
			inv++;
		}
		n->vept_ks[i].memgen = g;
	}
	if (inv != 0) {
		atomic_add_long(&vept_memgen_changes_detected, 1);
		atomic_add_long(&vept_memgen_roots_invalidated, inv);
		SDT_PROBE3(vmm, vmx, nested, veptmemgen, vcpu->vcpuid, g, inv);
	}
}

/* Is the current root from an old generation? Does not sleep. */
bool
vmx_vept_memgen_stale(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	int i;

	if (n->vept_root == NULL)
		return (false);
	for (i = 0; i < VEPT_NROOTS; i++)
		if (n->vept_slot[i].root == n->vept_root)
			return (n->vept_ks[i].memgen !=
			    vm_memmap_generation(vcpu->vmx->vm));
	return (false);
}

/* Slot of the current root, or -1 (instrumentation): like
 * vept_cur_slot but without panic, for vmx_run's hot path. */
int
vmx_vept_cur_slot(struct vmx_nested *n)
{
	int i;

	if (n->vept_root == NULL)
		return (-1);
	for (i = 0; i < VEPT_NROOTS; i++)
		if (n->vept_slot[i].root == n->vept_root)
			return (i);
	return (-1);
}

/* vmx_run has just executed INVEPT of the shadow EPTP on this CPU. */
void
vmx_vept_hw_flushed(struct vmx_vcpu *vcpu)
{
	if (vcpu->nested->vept_flush_pending) {
		vcpu->nested->vept_flush_pending = false;
		atomic_add_long(&vept_keep_shadow_flushes, 1);
	}
}

/* Right before an entry into L2 with the shadow: the invariant, counted. */
void
vmx_vept_enter_check(struct vmx_vcpu *vcpu)
{
	int i;

	if (vmx_vept_memgen_stale(vcpu))
		atomic_add_long(&vept_stale_root_enters, 1);
	/* Hardware entry with the current slot still to be validated */
	i = vmx_vept_cur_slot(vcpu->nested);
	if (i >= 0 && vcpu->nested->vept_ks[i].to_validate)
		atomic_add_long(&vept_reentry_not_validated, 1);
}
