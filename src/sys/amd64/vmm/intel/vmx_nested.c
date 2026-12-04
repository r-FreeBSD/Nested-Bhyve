/*-
 * Copyright (C) 2021-2022 Intel Corporation.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Derived from projectacrn/acrn-hypervisor (hypervisor/arch/x86/guest:
 * nested.c). ACRN's header and 3-clause license are retained.
 *
 * Copyright (c) 2026 Marietto.
 *
 * Nested VMX for vmm (nested plan v2). life cycle of the per-vCPU
 * nested state (alloc on the capability's 0->1, free on 1->0 and at vCPU
 * cleanup), plus the vmm_stat counters and SDT probes that later tasks
 * fire. No nested execution logic yet: that comes from T1.7 on.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/priv.h>
#include <sys/lock.h>
#include <sys/sched.h>
#include <sys/sdt.h>
#include <sys/smp.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/clock.h>	/* tsc_freq */
#include <sys/sbuf.h>		/* Records E0/E1/E2 */
#include <machine/vmm.h>
#include <machine/vmm_instruction_emul.h>
#include <machine/cpufunc.h>
#include <machine/psl.h>
#include <machine/specialreg.h>
#include <machine/md_var.h>

#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/pmap.h>
#include <machine/vmparam.h>
#include "vmx_cpufunc.h"
#include "vmx_controls.h"
#include "vmx.h"
#include "vmx_msr.h"
#include "vmx_nested.h"
#include "vmm_stat.h"
#include "vmm_host.h"
#include "io/vlapic.h"
#include <dev/vmm/vmm_mem.h>
#include <dev/vmm/vmm_vm.h>	/* The other vCPUs' rings */

MALLOC_DEFINE(M_VMX_NESTED, "vmx_nested", "Intel VMX nested virtualization");

uint32_t
vmcs12_proc2(struct vmcs12_cache *c)
{
	if ((vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
	    PROCBASED_SECONDARY_CONTROLS) == 0)
		return (0);
	return ((uint32_t)vmcs12_read_field(c, VMCS_SEC_PROC_BASED_CTLS));
}

static void	nested_bitmaps_unmap(struct vmcs12_cache *c);
static void	nested_msr_list_unmap(struct nested_msr_list *l);
static int	nested_bitmaps_map(struct vmx_vcpu *vcpu, struct vmcs12_cache *c);
static void	nested_msr_list_exit(struct vmx_vcpu *vcpu,
		    struct vmcs12_cache *c, bool store);
static uint32_t	nested_msr_list_entry(struct vmx_vcpu *vcpu,
		    struct vmcs12_cache *c);
static void	nested_reflect_to_l1(struct vmx_vcpu *vcpu,
		    struct vm_exit *vmexit);
/* S0 and shadow VMCS: defined further down */
static struct sx nested_field_tab_sx;
static int	nested_fast_field_validate;
static int	nested_shadow_vmcs;
static int	nested_vpid_track;
static int	nested_vpid_test_off;
static u_long	vpid02_off_vcpus;
static int	nested_vpid_d4_arm;
static void	nested_diag_pf_arm(struct vmx_vcpu *vcpu);
static __inline void nested_oprec_note(struct vmx_nested *n, uint32_t type, uint32_t field, uint64_t val);
static void	nested_diag_pfrec_entry(struct vmx_vcpu *vcpu,
		    struct vmcs12_cache *c);
static void	nested_pfrec_cap_e0(struct vmx_vcpu *vcpu);
static void	nested_pfrec_cap_e1(struct vmx_vcpu *vcpu);
static void	nested_diag_pfinj_note(struct vmx_vcpu *vcpu,
		    struct vmcs12_cache *c);
static u_long	nested_vpid_d4_injected;
static void	nested_field_tab_build(void);
static int	shv_global_init(void);
static int	shvmcs_pull(struct vmx_vcpu *vcpu);
static void	shvmcs_set_current(struct vmx_nested *n, struct vmcs12_cache *c);
static void	shvmcs_mark(struct vmx_nested *n, struct vmcs12_cache *c,
		    uint32_t enc);

/*
 * Nested SDT probes. They do not fire yet (T1.7+ will); defining them here
 * makes them visible to dtrace right away: vmm:vmx:nested:*.
 */
SDT_PROVIDER_DECLARE(vmm);
SDT_PROBE_DEFINE1(vmm, vmx, nested, enter_l2, "struct vmx_vcpu *");
SDT_PROBE_DEFINE1(vmm, vmx, nested, reflect, "struct vmx_vcpu *");
SDT_PROBE_DEFINE2(vmm, vmx, nested, synth_exit, "struct vmx_vcpu *", "int");
SDT_PROBE_DEFINE1(vmm, vmx, nested, slowpath, "struct vmx_vcpu *");
SDT_PROBE_DEFINE2(vmm, vmx, nested, shadow_fill, "struct vmx_vcpu *", "uint64_t");
SDT_PROBE_DEFINE2(vmm, vmx, nested, vmfail, "struct vmx_vcpu *", "int");
SDT_PROBE_DEFINE1(vmm, vmx, nested, init_latched, "struct vmx_vcpu *");
/* nested_check_events decision: VMCS12 pin controls, L1 interrupt pending
 * (0/1) and its vector */
SDT_PROBE_DEFINE4(vmm, vmx, nested, chkev, "struct vmx_vcpu *", "uint64_t",
    "int", "int");
/* end of VMCS02 composition: entry intr info, VMCS12 pin, proc, and L2's
 * (RFLAGS << 32 | interruptibility) */
SDT_PROBE_DEFINE5(vmm, vmx, nested, compose, "struct vmx_vcpu *", "uint64_t",
    "uint64_t", "uint64_t", "uint64_t");
/* EPT violation in the fast path (VMCS02 loaded): hardware eptp, shadow
 * eptp from vept_root, faulting gpa, qualification. For the infinite loop. */
SDT_PROBE_DEFINE5(vmm, vmx, nested, eptviol, "struct vmx_vcpu *", "uint64_t",
    "uint64_t", "uint64_t", "uint64_t");
/*
 * VMCS02 EFER at every entry into L2. To find where
 * SCE is lost: initial entry vs later recompositions, and whether the
 * VMCS12's VM-entry MSR-load list loads IA32_EFER.
 * efer(vcpuid, VMCS12.GUEST_IA32_EFER, VMCS02.GUEST_IA32_EFER after compose+list,
 *      l1_efer, entry_ctls12, (list_efer_present<<32 | list_efer_value_low))
 */
SDT_PROBE_DEFINE6(vmm, vmx, nested, efer, "int", "uint64_t", "uint64_t", "uint64_t", "uint64_t", "uint64_t");
SDT_PROBE_DEFINE4(vmm, vmx, nested, efer2, "int", "uint64_t", "uint64_t", "uint64_t");  /* vcpuid, eptp12, efer02, current_vmcs12 */
/*
 * Merged VMCS02 MSR bitmap, at every compose.
 * msrbm(vcpuid, VMCS02.MSR_BITMAP re-read, efer, syse, flags):
 *   efer = bytes c0000080..87 (EFER bit0, STAR 1, LSTAR 2, CSTAR 3, SFMASK 4)
 *          R01 | W01<<8 | R12<<16 | W12<<24 | R02<<32 | W02<<40
 *   syse = same for the byte of 0x170..0x177 (SYSENTER_CS/ESP/EIP bits 4..6)
 *   flags = bit0 VMCS12 uses MSR bitmaps, bit1 L1 bitmap mapped,
 *           bit2 VMCS02 has PROCBASED_MSR_BITMAPS
 */
SDT_PROBE_DEFINE5(vmm, vmx, nested, msrbm, "int", "uint64_t", "uint64_t",
    "uint64_t", "uint64_t");
/*
 * VMCS12 persistence. vmcs12mem(vcpuid, gpa, op, nfields,
 * launched, digest): op 1 saved by VMCLEAR, 2 saved by eviction, 3 saved by
 * VMXOFF, 4 VMCLEAR of a VMCS12 not in the cache (launch state only), 5
 * VMCLEAR that initializes the format (page never seen), 6 loaded by
 * VMPTRLD, 7 VMPTRLD without a format (empty slot), 8 corrupt format
 * (VMPTRLD refused; on VMCLEAR it is reinitialized), 9 region not mappable.
 */
SDT_PROBE_DEFINE6(vmm, vmx, nested, vmcs12mem, "int", "uint64_t", "int",
    "int", "int", "uint32_t");
/*
 * Immediate exit. immexit(vcpuid, op, kind): op 1 armed (kind =
 * deferral type, 1 event in ENTRY_INTR_INFO, 2 in exitintinfo), 2 L0 timer
 * exit arrived, 3 deferral without immediate exit because L1 uses its own
 * timer, 4 CPU without a preemption timer.
 */
SDT_PROBE_DEFINE3(vmm, vmx, nested, immexit, "int", "int", "int");
/* L1 INVEPT: invept(vcpuid, type, descriptor eptp, shadow
 * roots emptied). */
SDT_PROBE_DEFINE4(vmm, vmx, nested, invept, "int", "int", "uint64_t", "int");
/* Invept2(vcpuid, L1 RIP, current VMCS12, type, descriptor
 * eptp, roots emptied | kept << 16). */
SDT_PROBE_DEFINE6(vmm, vmx, nested, invept2, "int", "uint64_t", "uint64_t",
    "int", "uint64_t", "uint64_t");
/*
 * INTR_WINDOW exit from L2 handled by L0: who owned the bit in the VMCS02.
 * owner 0 = L0 only (nested_compose_vmcs02, T2.6): expected. owner 1 = the
 * VMCS12 asked for it too: INVARIANT VIOLATED, nested_l2_exit should have
 * reflected it.
 */
SDT_PROBE_DEFINE3(vmm, vmx, nested, winexit, "int", "int", "uint64_t");
/*
 * Deferral of the L1 interrupt in nested_check_events: kind 1 = L2 event
 * still in VMCS02.ENTRY_INTR_INFO (composed from the VMCS12); kind 2 = L2
 * event in exitintinfo (delivery interrupted by an EPT violation on the
 * shadow, to be reinjected). info = the event being protected; vec = the
 * deferred L1 interrupt, which is NOT accepted.
 */
SDT_PROBE_DEFINE4(vmm, vmx, nested, defer, "int", "int", "uint64_t", "int");
/*
 * Diagnostic capture of the #UD that kills smss. Read
 * only, gated by hw.vmm.vmx.diag_ud. Fires at the hardware exit from L2
 * with the VMCS02 still loaded, BEFORE nested_l2_exit/reflections/
 * save_idtvec, when the exit is caused by #UD (exception exit, bitmap[6]=1)
 * or happens during its delivery (IDT_VECTORING = vector 6). The fields are
 * enough to translate the RIP (CR3, minding PCID/LA57 on the script side)
 * and to decide illegal instruction vs delivery (VM_EXIT_INTR_INFO vs
 * IDT_VECTORING, and the VMCS02 and VMCS12 exception bitmaps).
 */
SDT_PROBE_DEFINE6(vmm, vmx, nested, ud_a, "int", "uint64_t", "uint64_t", "uint64_t", "uint64_t", "uint64_t");
SDT_PROBE_DEFINE6(vmm, vmx, nested, ud_b, "int", "uint64_t", "uint64_t", "uint64_t", "uint64_t", "uint64_t");
SDT_PROBE_DEFINE6(vmm, vmx, nested, ud_c, "int", "uint64_t", "uint64_t", "uint64_t", "uint64_t", "uint64_t");


SYSCTL_DECL(_hw_vmm_vmx);		/* the node is defined in vmx.c */

static int nested_diag_ud = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, diag_ud, CTLFLAG_RWTUN, &nested_diag_ud, 0,
    "nested: capture state at a #UD in L2 (0 = off)");
static int nested_diag_efer = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, diag_efer, CTLFLAG_RWTUN, &nested_diag_efer, 0,
    "nested: trace the VMCS02 EFER at every entry into L2 (0 = off)");

/* Per-vCPU counters (bhyvectl --get-stats). */
VMM_STAT_INTEL(VMX_NESTED_L2_ENTRIES, "entries into L2");
VMM_STAT_INTEL(VMX_NESTED_REFLECTIONS, "exits reflected to L1");
VMM_STAT_INTEL(VMX_NESTED_SYNTH_EXITS, "synthetic exits to L1");
VMM_STAT_INTEL(VMX_NESTED_SLOWPATH, "nested exits handled in the slow path");

/*
 * L2 EPT violations resolved by L0 (shadow built) versus
 * those Hyper-V really sees (reflected to L1), and guest time in L2 and in
 * L1. Lightweight counters; the veptrefl probe for
 * short detailed traces.
 */
#define	NESTED_CTR(name, descr)						\
	static u_long name;						\
	SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, name, CTLFLAG_RD, &name, 0, descr)
/* defined further down, next to vmx_nested_tsc_check */
static int nested_tsc_offset_check;
static void nested_tsc_offset_verify(struct vmx_vcpu *vcpu, uint64_t want, const char *dove);
NESTED_CTR(nested_ept02_faults_l0, "nested: L2 EPT violations resolved by L0");
NESTED_CTR(nested_ept_mmio_emulated,
    "nested: L2 EPT violations emulated as L1 MMIO");
NESTED_CTR(nested_ept12_viol_reflected,
    "nested: EPT violations reflected to L1");
/* #135 Phase C: VEPT_MMIO not emulatable (EPT12 grants, no backing in L0): stopped, NEVER reflected to L1 */
NESTED_CTR(nested_vept_mmio_unemulable,
    "nested: L2 accesses without backing in L0 that cannot be emulated (vCPU stopped, no reflection)");
SDT_PROBE_DEFINE5(vmm, vmx, nested, veptunemul, "int", "uint64_t", "uint64_t",
    "uint64_t", "uint64_t");
/* #160 R3: operand of an L1 VMX instruction that L0 cannot complete: stopped, NEVER skipped */
NESTED_CTR(nested_operand_fatal,
    "nested: L1 VMX instructions with an operand L0 cannot access (vCPU stopped, instruction not executed)");
SDT_PROBE_DEFINE5(vmm, vmx, nested, opndfatal, "int", "int", "int", "uint64_t",
    "uint64_t");
NESTED_CTR(nested_ept12_viol_emul_reflected,
    "nested: EPT violations found by the emulator (A/D without W) reflected");
NESTED_CTR(nested_ept12_viol_emul_stale,
    "nested: emulator violations found outside L2 (must be 0)");
NESTED_CTR(nested_ept12_viol_emul_nocache,
    "nested: emulator violations without their VMCS12 (must be 0)");
NESTED_CTR(nested_ept12_misconf_reflected,
    "nested: EPT misconfigurations reflected to L1");
/*
 * Diagnostics for the supervisor-mode
 * instruction-fetch #PF that panics the FreeBSD guest
 * (lapic_et_start+0x327). With nested_diag_pf=1, and only if the VMCS12
 * does not intercept #PF (bit 14, mask and match 0), the VMCS02 intercepts
 * #PF with error code I=1 U=0. At the exit the state and the walk (L1's
 * view through EPT12 against the shadow EPT02) are recorded in the slow
 * path, then L2 is re-entered for ONE entry without the intercept: the
 * processor re-executes the instruction and, if the fault repeats, delivers
 * it to L2 as without diagnostics. Off by default.
 */
static int nested_diag_pf = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_diag_pf, CTLFLAG_RWTUN,
    &nested_diag_pf, 0,
    "nested: intercept L2 supervisor fetch #PFs for diagnostics");
NESTED_CTR(nested_diag_pf_hits,
    "nested: L2 supervisor fetch #PFs intercepted for diagnostics");
NESTED_CTR(nested_diag_pf_vectoring,
    "nested: of these, during delivery of another event (IDT-vectoring valid)");
NESTED_CTR(nested_diag_pf_l1_exits,
    "nested: L2 #PF exits requested by the VMCS12 (reflected to L1)");
NESTED_CTR(nested_diag_pf_skipped,
    "nested: armings skipped because the VMCS12 already intercepts #PF");
/*
 * diagpf2: with nested_diag_pfinj=1, every entry into L2 where L1 asks in
 * the VMCS12 to inject a #PF (vector 14, hardware exception) is counted;
 * if the error code has the I bit (fetch), the exit fields L1 read from
 * the previous exit are printed, together with the walk of L2's CR2 and
 * RIP, live EPT12 against the shadow EPT02. Cost on the normal path: one
 * read of the software VMCS12. No effect on the entry. Off by default.
 */
static int nested_diag_pfinj = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_diag_pfinj, CTLFLAG_RWTUN,
    &nested_diag_pfinj, 0,
    "nested: record #PFs injected by L1 into L2");
NESTED_CTR(nested_diag_pfinj_all, "nested: #PFs injected by L1 into L2");
NESTED_CTR(nested_diag_pfinj_fetch,
    "nested: of these, with the I bit (fetch) in the error code");
/*
 * Episodes "L2 LAPIC MMIO exit reflected ->
 * next entry" on the same vCPU, with three points E0/E1/E2 copied into
 * preallocated memory (atomic reservation) and printed by a sysctl. Only
 * RIPs in page nested_diag_pfrec_rippage are watched (0 = every L2 kernel
 * RIP). Off by default.
 */
static int nested_diag_pfrec = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_diag_pfrec, CTLFLAG_RWTUN,
    &nested_diag_pfrec, 0, "nested: E0/E1/E2 records of LAPIC MMIO episodes");
static u_long nested_diag_pfrec_rippage = 0xffffffff8120b000UL;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_diag_pfrec_rippage, CTLFLAG_RWTUN,
    &nested_diag_pfrec_rippage, 0, "nested: page of the watched RIPs (0 = kernel)");
/*
 * Code walk at E0 (5 vm_gpa_hold calls at every watched LAPIC exit). It
 * costs on every exit and can shift the
 * timing as the DTrace probes did. Off by default: E0/E1 record only the
 * values, the bytes are read at E2 (only when L1 asks for a #PF).
 */
static int nested_diag_pfrec_e0walk = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_diag_pfrec_e0walk, CTLFLAG_RWTUN,
    &nested_diag_pfrec_e0walk, 0, "nested: code walk at E0 too (expensive)");
NESTED_CTR(nested_diag_pfrec_e0, "nested: E0 episodes (watched LAPIC exit)");
NESTED_CTR(nested_diag_pfrec_ok, "nested: episodes closed without an exception");
NESTED_CTR(nested_diag_pfrec_pf_fetch, "nested: episodes with a fetch #PF");
NESTED_CTR(nested_diag_pfrec_pf_data, "nested: episodes with a data #PF");
NESTED_CTR(nested_diag_pfrec_other, "nested: episodes with another event");
#define	NESTED_PFREC_MAX	8
static struct nested_pfrec nested_pfrecs[NESTED_PFREC_MAX];
static u_int nested_pfrec_n;
/*
 * Diagnostics: recorder of L1 VMX operations. Without a
 * shadow VMCS every Hyper-V VMREAD exits to L0: a per-vCPU ring keeps the
 * last NESTED_OPREC_N operations (VMREAD with the value ACTUALLY returned,
 * VMWRITE, VMPTRLD, VMCLEAR, INVEPT, INVVPID, VMLAUNCH/VMRESUME with the
 * injected event and CR2, reflections to L1 with reason, qualification and
 * L2 RIP). When L1 injects the #PF of an E0/E1 episode the ring is copied
 * into the nested_diag_pfrec record; in the dump every VMREAD after the
 * last reflection 48 is compared with E0 (VMCS02). Behavior unchanged: one
 * rdtsc and four stores per operation, no waiting, no lock. Off by default;
 * it also needs nested_diag_pfrec=1 (E0/E1/E2 and the freeze).
 */
static int nested_diag_oprec = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_diag_oprec, CTLFLAG_RWTUN,
    &nested_diag_oprec, 0,
    "nested: recorder of L1 VMX operations");
/*
 * Recorder of L2 hypercalls (for a Hyper-V L1, the root partition's
 * hypercalls). At the reflected VMCALL exit (fast path, critical section)
 * only RCX (code and flags), RDX, R8 and the VMCS12 are noted; at the same
 * vCPU's next VMLAUNCH/VMRESUME on the same VMCS12, L1's RAX is the return
 * value (in VMX the general registers pass to L2 unchanged). Per code:
 * calls and errors (status = RAX[15:0] != 0); full entries, with the first
 * bytes of the input and output pages of slow calls (read at return,
 * where sleeping is allowed), only for 0x7C-0x7E (device interrupt
 * map/unmap/retarget) and for errors. The pages are L2 GPAs translated
 * with the resumed VMCS12's EPT12. nested_hcall_eptp (0 = all) limits the
 * ring to one EPTP base. The hook is in nested_reflect_to_l1, so both the
 * fast and the slow reflection paths are covered.
 */
static int nested_hcall_reg = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_hcall_reg, CTLFLAG_RWTUN, &nested_hcall_reg, 0,
    "nested: recorder of L2 hypercalls");
static u_long nested_hcall_eptp = 0;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_hcall_eptp, CTLFLAG_RWTUN, &nested_hcall_eptp, 0,
    "nested: hypercall ring only for this EPTP12 (base, 0 = all)");
#define	HCALL_CODES	0x200
#define	HCALL_ENTRIES	512
#define	NESTED_MSR_MAX_ENTRIES	512
struct hcall_entry {
	sbintime_t	t;		/* VMCALL exit */
	uint64_t	vmcs12, eptp12, rcx, rdx, r8, rax;
	uint64_t	ing[8], usc[4];	/* first 64 / 32 B of the pages (slow calls); 0 if not read */
	uint32_t	us;		/* microseconds between exit and return */
	int		vcpu;
};
static u_long hcall_count[HCALL_CODES], hcall_errors[HCALL_CODES];
static u_long hcall_over, hcall_no_return, hcall_entries_total;
/* For errors only the first HCALL_ERR_ENTRIES per code are recorded in full (0x49 filled the ring) */
#define	HCALL_ERR_ENTRIES	8
static u_int hcall_err_reg[HCALL_CODES], hcall_err_reg_over;
/*
 * 0x11/0x12 are VtlCall/VtlReturn (VBS) and have no status return: each VTL has ITS OWN VMCS12 (
 * 0x11 from VTL0's VMCS12, 0x12 from VTL1's, with their own VTL's EPTP), and the next resume on the same VMCS12
 * comes after the round trip through the other VTL. They are counted separately, outside errors and the ring.
 * VMCALLs from an L2 without EPT
 * (the loader, before Hyper-V turns on EPT) stay out of the error ring.
 */
static u_long hcall_vtl, hcall_no_ept;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_hcall_vtl, CTLFLAG_RD, &hcall_vtl, 0,
    "nested: L2 VtlCall/VtlReturn (0x11/0x12): no status return, outside errors and the ring");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_hcall_no_ept, CTLFLAG_RD, &hcall_no_ept, 0,
    "nested: VMCALL from an L2 without EPT (outside the error ring)");
static int hcall_err_entries = HCALL_ERR_ENTRIES;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_hcall_err_entries, CTLFLAG_RD, &hcall_err_entries, 0,
    "nested: full entries recorded per error code");
static struct hcall_entry hcall_ring[HCALL_ENTRIES];
static u_int hcall_head;
static struct mtx hcall_mtx;
MTX_SYSINIT(nested_hcall_mtx, &hcall_mtx, "nested hcall", MTX_DEF);
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_hcall_no_return, CTLFLAG_RD, &hcall_no_return, 0,
    "nested: L2 VMCALLs replaced before their return was seen");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_hcall_entries, CTLFLAG_RD, &hcall_entries_total, 0,
    "nested: full entries recorded (0x7C-0x7E and errors), including those that left the ring");

/*
 * The diagnostic dumps below contain guest state (hypercall arguments and
 * page contents, registers, addresses). VM nodes are private to their
 * owner, so these are restricted to privileged users as well.
 */
static int
nested_diag_sysctl_priv(struct sysctl_req *req)
{

	return (priv_check(req->td, PRIV_DRIVER));
}

static int
sysctl_hcall_codes(SYSCTL_HANDLER_ARGS)
{
	struct sbuf sb;
	int error, i;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	sbuf_new_for_sysctl(&sb, NULL, 1024, req);
	for (i = 0; i < HCALL_CODES; i++)
		if (hcall_count[i] != 0)
			sbuf_printf(&sb, "%#x:%lu/%lu ", i, hcall_count[i], hcall_errors[i]);
	sbuf_printf(&sb, "over:%lu", hcall_over);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_hcall_codes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_hcall_codes, "A", "nested: L2 hypercalls by code, code:calls/errors");

static int
sysctl_hcall_ring(SYSCTL_HANDLER_ARGS)
{
	struct sbuf sb;
	struct hcall_entry v;
	u_int k, n, head;
	int error;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	sbuf_new_for_sysctl(&sb, NULL, 4096, req);
	mtx_lock(&hcall_mtx);
	head = hcall_head;
	mtx_unlock(&hcall_mtx);
	n = head < HCALL_ENTRIES ? head : HCALL_ENTRIES;
	for (k = head - n; k != head; k++) {
		mtx_lock(&hcall_mtx);
		v = hcall_ring[k % HCALL_ENTRIES];
		mtx_unlock(&hcall_mtx);
		sbuf_printf(&sb, "t=%ld.%06ld vcpu%d vmcs12=%#lx eptp12=%#lx code=%#lx rcx=%#lx rdx=%#lx r8=%#lx "
		    "status=%#lx rax=%#lx us=%u in=%016lx.%016lx.%016lx.%016lx.%016lx.%016lx.%016lx.%016lx "
		    "usc=%016lx.%016lx.%016lx.%016lx\n",
		    (long)(v.t >> 32), (long)(((v.t & 0xffffffff) * 1000000) >> 32), v.vcpu, (u_long)v.vmcs12,
		    (u_long)v.eptp12, (u_long)(v.rcx & 0xffff), (u_long)v.rcx, (u_long)v.rdx, (u_long)v.r8,
		    (u_long)(v.rax & 0xffff), (u_long)v.rax, v.us, (u_long)v.ing[0], (u_long)v.ing[1], (u_long)v.ing[2],
		    (u_long)v.ing[3], (u_long)v.ing[4], (u_long)v.ing[5], (u_long)v.ing[6], (u_long)v.ing[7],
		    (u_long)v.usc[0], (u_long)v.usc[1], (u_long)v.usc[2], (u_long)v.usc[3]);
	}
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_hcall_ring, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_hcall_ring, "A", "nested: last full entries (0x7C-0x7E and errors), oldest first");

static int
sysctl_hcall_reset(SYSCTL_HANDLER_ARGS)
{
	int error, v = 0;

	error = sysctl_handle_int(oidp, &v, 0, req);
	if (error != 0 || req->newptr == NULL || v != 1)
		return (error);
	mtx_lock(&hcall_mtx);
	memset(hcall_count, 0, sizeof(hcall_count));
	memset(hcall_errors, 0, sizeof(hcall_errors));
	hcall_over = hcall_no_return = hcall_entries_total = 0;
	memset(hcall_err_reg, 0, sizeof(hcall_err_reg));
	hcall_vtl = hcall_no_ept = 0;
	hcall_err_reg_over = 0;
	hcall_head = 0;
	mtx_unlock(&hcall_mtx);
	return (0);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_hcall_reset, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_hcall_reset, "I", "nested: writing 1 resets the hypercall counters and ring");

/* L2 VMCALL exit reflected to L1: fast path, registers only */
static void
nested_hcall_exit(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmx_nested *n = vcpu->nested;
	struct nested_hcall_wait *a = NULL;
	int i;

	for (i = 0; i < HCALL_WAITS; i++)	/* a previous one from the same VMCS12 that has not returned */
		if (n->hcall_att[i].vmcs12 == c->vmcs12_gpa) {
			a = &n->hcall_att[i];
			atomic_add_long(&hcall_no_return, 1);
			break;
		}
	for (i = 0; a == NULL && i < HCALL_WAITS; i++)
		if (n->hcall_att[i].vmcs12 == 0) {
			a = &n->hcall_att[i];
			n->hcall_nwait++;
		}
	if (a == NULL) {			/* all busy: replace the oldest */
		a = &n->hcall_att[0];
		for (i = 1; i < HCALL_WAITS; i++)
			if (n->hcall_att[i].t < a->t)
				a = &n->hcall_att[i];
		atomic_add_long(&hcall_no_return, 1);
	}
	a->vmcs12 = c->vmcs12_gpa;
	a->eptp12 = (vmcs12_proc2(c) & PROCBASED2_ENABLE_EPT) != 0 ? vmcs12_read_field(c, VMCS_EPTP) : 0;
	a->rcx = vcpu->ctx.guest_rcx;
	a->rdx = vcpu->ctx.guest_rdx;
	a->r8 = vcpu->ctx.guest_r8;
	a->t = sbinuptime();
}

/* len bytes from the L2 page at l2gpa: translated with EPT12 (eptp12 != 0) or taken as is (L2 without EPT) */
static void
nested_hcall_page(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa, uint64_t *dst, int len)
{
	void *cookie;
	uint64_t *p, gpa;

	if ((l2gpa & PAGE_MASK) > PAGE_SIZE - len)
		return;
	if (eptp12 == 0)
		gpa = l2gpa;
	else if (vmx_vept_l2_a_l1(vcpu, eptp12, l2gpa, &gpa) != 0)
		return;
	p = vm_gpa_hold(vcpu->vcpu, gpa, len, VM_PROT_READ, &cookie);
	if (p == NULL)
		return;
	memcpy(dst, p, len);
	vm_gpa_release(cookie);
}

/* L1 VMLAUNCH/VMRESUME into L2 (sleeping is allowed here): return of the hypercall pending on the same VMCS12 */
static void
nested_hcall_return(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmx_nested *n = vcpu->nested;
	struct nested_hcall_wait a;
	struct hcall_entry v;
	uint32_t code;
	uint64_t rax;
	int i;

	for (i = 0; i < HCALL_WAITS; i++)
		if (n->hcall_att[i].vmcs12 == c->vmcs12_gpa)
			break;
	if (i == HCALL_WAITS)
		return;
	a = n->hcall_att[i];
	n->hcall_att[i].vmcs12 = 0;
	n->hcall_nwait--;
	rax = vcpu->ctx.guest_rax;
	code = a.rcx & 0xffff;
	/* 071 par. 4.1: VtlCall/VtlReturn, no status return; L2 without EPT counted separately */
	if (code == 0x11 || code == 0x12) {
		atomic_add_long(&hcall_vtl, 1);
		return;
	}
	if (a.eptp12 == 0) {
		atomic_add_long(&hcall_no_ept, 1);
		if (!(code >= 0x7c && code <= 0x7e))
			return;
	}
	if (code < HCALL_CODES) {
		atomic_add_long(&hcall_count[code], 1);
		if ((rax & 0xffff) != 0)
			atomic_add_long(&hcall_errors[code], 1);
	} else
		atomic_add_long(&hcall_over, 1);
	if (!(code >= 0x7c && code <= 0x7e)) {
		if ((rax & 0xffff) == 0)
			return;
		if (atomic_fetchadd_int(code < HCALL_CODES ? &hcall_err_reg[code] : &hcall_err_reg_over, 1) >=
		    HCALL_ERR_ENTRIES)
			return;		/* v2: for errors the first ones per code are enough */
	}
	memset(&v, 0, sizeof(v));
	v.t = a.t;
	v.vmcs12 = a.vmcs12;
	v.rcx = a.rcx;
	v.rdx = a.rdx;
	v.r8 = a.r8;
	v.rax = rax;
	v.us = (uint32_t)((sbinuptime() - a.t) / SBT_1US);
	v.vcpu = vcpu->vcpuid;
	v.eptp12 = a.eptp12;
	if (nested_hcall_eptp != 0 && (v.eptp12 & ~(uint64_t)PAGE_MASK) != (nested_hcall_eptp & ~(u_long)PAGE_MASK))
		return;			/* 067 par. 5.3.3: ring limited to one EPTP12 */
	if ((a.rcx & (1ul << 16)) == 0) {	/* slow call: RDX and R8 are the pages */
		nested_hcall_page(vcpu, v.eptp12, a.rdx, v.ing, sizeof(v.ing));
		nested_hcall_page(vcpu, v.eptp12, a.r8, v.usc, sizeof(v.usc));
	}
	mtx_lock(&hcall_mtx);
	hcall_ring[hcall_head % HCALL_ENTRIES] = v;
	hcall_head++;
	hcall_entries_total++;
	mtx_unlock(&hcall_mtx);
}

static u_int nested_diag_oprec_every = 0;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_oprec_every, CTLFLAG_RWTUN,
    &nested_diag_oprec_every, 0,
    "nested: also copy one normal episode every N (0 = never)");
enum {
	OPR_VMREAD = 1, OPR_VMWRITE, OPR_VMPTRLD, OPR_VMCLEAR, OPR_INVEPT,
	OPR_INVVPID, OPR_LAUNCH, OPR_RESUME, OPR_REFL, OPR_REFL_RIP, OPR_REFL_INFO, OPR_REFL_IDTV, OPR_INJ,
	OPR_RECLAIM, OPR_VIOL01, OPR_MK2
};
static const char *const nested_oprec_nome[] = {
	"?", "VMREAD", "VMWRITE", "VMPTRLD", "VMCLEAR", "INVEPT", "INVVPID",
	"VMLAUNCH", "VMRESUME", "REFLECTED", "  rip L2", "  info",	/* 18: RCX; 48: GPA */
	"  idt-vect",	/* Field = IDT-vectoring info valid, val = error code */
	"INJECTION L0->L1",	/* Field = interruption info written into the VMCS01 */
	"CLAIM CPU",	/* Slow reflection on another CPU, field = previous lastcpu, val = curcpu */
	"VPID01 VIOLATION",	/* L1 entry, field = CPU of the last run + 1, val = curcpu */
	"MK2",			/* field = 1 outbound (val = destination CPU), 2 return (val = CPU) */
	"L0 INVVPID01 SKIPPED",	/* 17.5: field = CPU, val = invept01_n on that CPU */
	"L0 INVEPT01",		/* 18: vmx_pmap_activate, field = CPU, val = invept01_n after */
	"L0 INVVPID01",		/* 19: vmx_invvpid executed, field = CPU */
	"COVERED BY INVEPT"	/* 20: apparent violation covered, field = last CPU + 1, val = CPU */
};
CTASSERT(VMX_OPR_COVERED == nitems(nested_oprec_nome) - 1);
static struct nested_pfrec nested_pfrec_norm;	/* last normal episode */
static volatile u_int nested_pfrec_norm_busy;
/*
 * Diagnostics. (a) EPT12 entries watched at a fixed pointer: lapic_et_start's code page and the two
 * fixed L2 tables above it (PDPT and PD); 0 = not watched.
 * (b) at the #PF the rings of ALL vCPUs are copied. (d) each E0 episode is classified at the next entry of the same
 * VMCS12: RIP advanced by ILEN, advanced by something else, stuck; with or without an injected event.
 */
static u_long nested_diag_e12w_gpa[NESTED_E12W] = { 0xefe0b000UL, 0xf1241000UL, 0xf1277000UL };
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_diag_e12w0, CTLFLAG_RWTUN, &nested_diag_e12w_gpa[0], 0,
    "nested: watched L2-GPA 0 (EPT12 entry at a fixed pointer)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_diag_e12w1, CTLFLAG_RWTUN, &nested_diag_e12w_gpa[1], 0,
    "nested: watched L2-GPA 1 (L2 table)");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_diag_e12w2, CTLFLAG_RWTUN, &nested_diag_e12w_gpa[2], 0,
    "nested: watched L2-GPA 2 (L2 table)");
static struct nested_oprec nested_pfrec_all[NESTED_PFREC_MAX][NESTED_ALLV][NESTED_OPREC_N];
static u_int nested_pfrec_all_n[NESTED_PFREC_MAX][NESTED_ALLV];
NESTED_CTR(nested_diag_e0c_ilen, "nested: E0 episodes with RIP advanced by ILEN, no event");
NESTED_CTR(nested_diag_e0c_ilen_ev, "nested: E0 episodes with RIP advanced by ILEN and an injected event");
NESTED_CTR(nested_diag_e0c_other, "nested: E0 episodes with RIP advanced by SOMETHING ELSE (different decode?), no event");
NESTED_CTR(nested_diag_e0c_other_ev, "nested: E0 episodes with RIP advanced by something else and an event");
NESTED_CTR(nested_diag_e0c_stopped, "nested: E0 episodes with RIP STUCK and no event (the emulator restarts)");
NESTED_CTR(nested_diag_e0c_stopped_ev, "nested: E0 episodes with RIP stuck and an event (the panic #PF is here)");
NESTED_CTR(nested_diag_e0c_othervmcs, "nested: entries with another VMCS12 while an E0 episode is waiting");
#define	NESTED_ANOM_MAX	4
/* Slots reserved per class, 0 = "other", 1 = "stuck without event" */
static struct nested_pfrec nested_pfrec_anom[2][NESTED_ANOM_MAX];
static u_int nested_pfrec_anom_n[2];
/*
 * The E0 episode follows the VMCS12, not the vCPU. Global table indexed by (VMCS12 >> 12) & 63, with
 * the full key checked. E0 writes the slot and then raises pending; the first entry with that VMCS12 on ANY vCPU
 * closes it with a cmpset and classifies it. A VMCS12 is active on only one vCPU at a time, so E0 and the closing of
 * the same episode do not overlap. No waiting, no lock.
 */
struct nested_e0slot {
	volatile uint64_t vmcs12;	/* key; 0 = free */
	volatile u_int	pending;
	int		vcpu0;
	struct vmx_nested *n0;		/* to copy the E0 vCPU's pfst */
	uint64_t	seq, rip0, cr3_0, t0;
	uint32_t	ilen0, idtv0;
	uint64_t	e12_0[NESTED_E12W];
	uint64_t	run_rip;	/* Series of consecutive "stuck" on the same rip0 */
	uint64_t	t_cr3;		/* tsc of the first VMREAD of GUEST_CR3 (0 = not yet) */
	u_int		run_len;
} __aligned(CACHE_LINE_SIZE);
static struct nested_e0slot nested_e0tab[64];
#define	NESTED_E0SLOT(v)	(&nested_e0tab[((v) >> 12) & 63])
NESTED_CTR(nested_diag_e0c_ilen_migr, "nested: of ilen, closed on another vCPU (VP migrated)");
NESTED_CTR(nested_diag_e0c_ilen_ev_migr, "nested: of ilen_ev, closed on another vCPU");
NESTED_CTR(nested_diag_e0c_other_migr, "nested: of other, closed on another vCPU");
NESTED_CTR(nested_diag_e0c_other_ev_migr, "nested: of other_ev, closed on another vCPU");
NESTED_CTR(nested_diag_e0c_stopped_migr, "nested: of stuck, closed on another vCPU");
NESTED_CTR(nested_diag_e0c_stopped_ev_migr, "nested: of stuck_ev, closed on another vCPU");
NESTED_CTR(nested_diag_e0tab_collisions, "nested: E0s that overwrote a pending episode of another VMCS12");
NESTED_CTR(nested_diag_pfrec_pf_excluded, "nested: #PFs at entry that do NOT match the emulation (class not stuck, or CR3 changed)");
NESTED_CTR(nested_diag_e12w_stale, "nested: EPT12 pointer revalidations that found a different address");
/* 3-bit mask of the watched EPT12 entries absent (RWX=0) at E0, per class: 0 ilen, 1 stuck, 2 stuck+event */
static u_long nested_e0_mask[3][8];
/* Series of consecutive stuck episodes of the same VMCS12 on the same rip0: length 1, 2, 3, >= 4 */
static u_long nested_e0_runs[4];
/*
 * Emulation duration split in two stretches, from E0 to the first VMREAD of GUEST_CR3 (up
 * to the start of the walk of L2's tables) and from there to the closing, per class (0 ilen, 1 other, 2 stuck), in
 * log2 classes of microseconds (0 = under 1 us, k = [2^(k-1), 2^k) us). The exposure is the sum of the first stretch.
 */
#define	NESTED_DUR_N	20
static u_long nested_e0_dur[3][2][NESTED_DUR_N];
static u_long nested_e0_expo_tsc[3];
/* Time from E0 to L1's last INVEPT on that vCPU, per class, log2 classes of us */
static u_long nested_e0_invept[3][NESTED_DUR_N];
/*
 * Mk amplifier, migration without preemption. At the closing of a normal episode (successful
 * emulation, RIP+ILEN, at the VMRESUME entry, before the VMPTRLD: no active VMCS, sleeping is allowed), one episode
 * every N: mode 1 = the vCPU thread moves to the other logical CPU of the same core (CPU ^ 1), L2 enters there, and at
 * the first slow path after the exit it returns to the starting CPU (X, Y, X); mode 2 = one way only; mode 3 = no
 * move before the entry, move to the other logical CPU between L2's next exit and the reflection.
 * Diagnostics only, off by default.
 */
static u_int nested_diag_mk_mode = 0;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_mk_mode, CTLFLAG_RWTUN, &nested_diag_mk_mode, 0,
    "nested, diagnostics: forced migration around E0 episodes (0 off, 1 X-Y-X, 2 one way, 3 exit->reflection)");
static u_int nested_diag_mk_every = 1;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_mk_every, CTLFLAG_RWTUN, &nested_diag_mk_every, 0,
    "nested, diagnostics: forced migration on one normal episode every N");
static u_int nested_mk_seq;
NESTED_CTR(nested_diag_mk_forward, "nested: Mk, moves to the other logical CPU before entering L2");
NESTED_CTR(nested_diag_mk_returns, "nested: Mk, returns to the starting CPU");
NESTED_CTR(nested_diag_mk_exit, "nested: Mk mode 3, moves between L2's exit and the reflection");

/*
 * The move is instantaneous: bind and unbind immediately, so no binding
 * survives the slow path. (With ULE, sched_bind also pins the thread, and
 * returning to userland with a pinned thread panics.)
 */
static void
nested_mk_move(int cpu)
{
	thread_lock(curthread);
	sched_bind(curthread, cpu);
	sched_unbind(curthread);
	thread_unlock(curthread);
}

/* at the start of the slow path: return (mode 1), exit->reflection move (mode 3) */
static void
nested_mk_path_slow(struct vmx_nested *n)
{
	if (n->mk_ret != 0) {
		nested_mk_move(n->mk_ret - 1);
		n->mk_ret = 0;
		atomic_add_long(&nested_diag_mk_returns, 1);
	}
	if (n->mk_armato3 && n->in_l2) {
		n->mk_armato3 = false;
		nested_mk_move(curcpu ^ 1);
		atomic_add_long(&nested_diag_mk_exit, 1);
	}
}

/* at the closing of a normal episode, before entering L2 */
static void
nested_mk_entry(struct vmx_nested *n)
{
	u_int how = nested_diag_mk_mode, every = nested_diag_mk_every;
	int x;

	if (how == 0 || (every > 1 && atomic_fetchadd_int(&nested_mk_seq, 1) % every != 0))
		return;
	if (how == 3) {
		n->mk_armato3 = true;
		return;
	}
	x = curcpu;
	nested_mk_move(x ^ 1);
	atomic_add_long(&nested_diag_mk_forward, 1);
	if (how == 1)
		n->mk_ret = x + 1;
}

/*
 * At every L1 hardware entry on CPU c, either
 * L1 ran last on c, or the VPID01 was invalidated on c (INVVPID, or EPT01 INVEPT) after L1's last run. A violation
 * is an L1 entry with translations that may be stale (bug with the fix it must stay at zero). At the first one,
 * a message with the two CPUs.
 */
NESTED_CTR(vpid01_invariant_viol, "nested: L1 entries with the VPID01 not coherent on that CPU");
/* printing now covers the first eight real violations (vpid01_violation), not just the first */
/* Hardware entries into L2 with an L1 interrupt pending and deliverable, with EXTINT exiting */
NESTED_CTR(nested_l2entry_l1intr, "nested: entries into L2 with an L1 interrupt pending, without immediate exit");
NESTED_CTR(nested_l2entry_l1intr_imm, "nested: entries into L2 with an L1 interrupt pending and immediate exit armed");
/* Deferrals without fallback (the immediate exit is not armed) */
NESTED_CTR(nested_immexit_noarm_l1timer, "nested: deferral without immediate exit, L1 uses its own preemption timer");
NESTED_CTR(nested_immexit_noarm_noimm, "nested: deferral without immediate exit, preemption timer not available");

/* VPID01 invalidations on the current CPU (vmx_run critical section) */
void
vmx_nested_vpid01_flushed(struct vmx_vcpu *vcpu)
{
	CPU_SET(curcpu, &vcpu->nested->l1_flushed);
}

/*
 * vmx_invvpid skipped the VPID01 INVVPID on this CPU because the eptgen changed:
 * vmx_pmap_activate's INVEPT will replace it. If vmx_run exits first, that INVEPT may be executed by ANOTHER vCPU on
 * the same CPU (it invalidates all VPIDs) and the mark ends up in that vCPU's invariant: the CPU and the INVEPT counter
 * are remembered so the case can be recognized at entry (vpid01_covered_by_invept, not a violation).
 */
void
vmx_nested_vpid01_skipped(struct vmx_vcpu *vcpu, u_long invept)
{
	struct vmx_nested *n = vcpu->nested;

	n->skipped_cpu1 = curcpu + 1;
	n->skipped_invept = invept;
	nested_oprec_note(n, VMX_OPR_L0_SKIPPED, curcpu, invept);
}

/* L0 events in the vCPU's operation ring */
void
vmx_nested_note_l0(struct vmx_vcpu *vcpu, uint32_t type, uint32_t field, uint64_t val)
{
	if (vcpu->nested != NULL)
		nested_oprec_note(vcpu->nested, type, field, val);
}

/*
 * In-place reset invariants, always on, must stay at
 * zero. (1) VMXON executed with vmxon already on (nested_vmxon). (2) entry at the reset vector (RIP 0xfff0 with CS
 * base 0xffff0000) while vmxon or in_l2 is on: the VMX state from before the reset survived. Check (2) costs one
 * comparison per entry; the current VMCS is already loaded.
 */
NESTED_CTR(nested_inv_vmxon_double,
    "nested: VMXON with vmxon already on (in-place reset invariant, R2)");
NESTED_CTR(nested_inv_reset_in_vmx,
    "nested: L1 entry at the reset vector with vmxon on (R2 invariant)");
static volatile u_int nested_inv_vmxon_warned, nested_inv_reset_warned;

void
vmx_nested_reset_vector_check(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;

	/* An L2 stopped at its own reset vector (generation 1 VM) is legitimate: L1 only */
	if (!n->vmxon || n->in_l2)
		return;
	if (vmcs_read(VMCS_GUEST_CS_BASE) != 0xffff0000UL)
		return;
	atomic_add_long(&nested_inv_reset_in_vmx, 1);
	if (atomic_cmpset_int(&nested_inv_reset_warned, 0, 1))
		printf("vmm nested: vcpu %d enters the reset vector with vmxon=%d "
		    "in_l2=%d (VMX state survived the reset)\n", vcpu->vcpuid,
		    n->vmxon, n->in_l2);
}

/*
 * REAL violation of the invariant (not covered by an INVEPT). It is
 * counted, printed for the first eight, the vCPU's operation ring is frozen (if nested_diag_oprec is on) and, as a
 * safety net, the VPID01 INVVPID is executed here before the entry: a real hole can no longer do damage, but the
 * counter and the message remain and the cause must still be found.
 */
NESTED_CTR(vpid01_covered_by_invept,
    "nested: apparent VPID01 violations covered by another vCPU's EPT01 INVEPT");
NESTED_CTR(vpid01_net_invvpid,
    "nested: VPID01 INVVPIDs executed by the safety net at a violation");
#define	NESTED_VIOL01_MAX	4
static struct nested_viol01 {
	volatile u_int	done;
	int		vcpuid, cpu, lastone;
	uint64_t	tsc;
	u_int		ops_n;
	struct nested_oprec ops[NESTED_OPREC_N];
} nested_viol01_rec[NESTED_VIOL01_MAX];
static volatile u_int nested_viol01_n;

static void
vpid01_violation(struct vmx_vcpu *vcpu, int me)
{
	struct vmx_nested *n = vcpu->nested;
	struct nested_viol01 *r;
	struct invvpid_desc d;
	u_long k;
	u_int a, i, cnt;

	k = atomic_fetchadd_long(&vpid01_invariant_viol, 1);
	nested_oprec_note(n, OPR_VIOL01, n->l1_last_cpu1, me);
	if (k < 8)
		printf("vmm nested: VPID01 not invalidated: vcpu %d enters L1 on cpu %d, last "
		    "run on cpu %d, INVVPID skipped on cpu %d (D3; violation %lu)\n",
		    vcpu->vcpuid, me, n->l1_last_cpu1 - 1, n->skipped_cpu1 - 1, k + 1);
	if (nested_diag_oprec != 0 &&
	    (a = atomic_fetchadd_int(&nested_viol01_n, 1)) < NESTED_VIOL01_MAX) {
		r = &nested_viol01_rec[a];
		r->vcpuid = vcpu->vcpuid;
		r->cpu = me;
		r->lastone = n->l1_last_cpu1 - 1;
		r->tsc = rdtsc();
		cnt = MIN(n->oprec_i, NESTED_OPREC_N);
		for (i = 0; i < cnt; i++)
			r->ops[i] = n->oprec[(n->oprec_i - cnt + i) % NESTED_OPREC_N];
		r->ops_n = cnt;
		atomic_store_rel_int(&r->done, 1);
	}
	if (vcpu->state.vpid != 0) {
		d._res1 = 0;
		d._res2 = 0;
		d.vpid = vcpu->state.vpid;
		d.linear_addr = 0;
		invvpid(INVVPID_TYPE_SINGLE_CONTEXT, d);
		atomic_add_long(&vpid01_net_invvpid, 1);
		CPU_SET(me, &n->l1_flushed);
	}
}

static int
sysctl_nested_viol01(SYSCTL_HANDLER_ARGS)
{
	struct nested_viol01 *r;
	struct sbuf *sb;
	u_int a, i, t;
	int error;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	error = sysctl_wire_old_buffer(req, 0);
	if (error != 0)
		return (error);
	sb = sbuf_new_for_sysctl(NULL, NULL, 4096, req);
	for (a = 0; a < MIN(nested_viol01_n, NESTED_VIOL01_MAX); a++) {
		r = &nested_viol01_rec[a];
		if (atomic_load_acq_int(&r->done) == 0)
			continue;
		sbuf_printf(sb, "\n=== violation %u: vcpu %d enters L1 on cpu %d, last on cpu %d, %u operations\n",
		    a + 1, r->vcpuid, r->cpu, r->lastone, r->ops_n);
		for (i = 0; i < r->ops_n; i++) {
			t = r->ops[i].type;
			sbuf_printf(sb, "  -%12ju cpu %3u %-26s field %#x val %#jx\n",
			    (uintmax_t)(r->tsc - r->ops[i].tsc), r->ops[i].cpu,
			    t < nitems(nested_oprec_nome) ? nested_oprec_nome[t] : "?",
			    r->ops[i].field, (uintmax_t)r->ops[i].val);
		}
	}
	error = sbuf_finish(sb);
	sbuf_delete(sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_diag_viol01, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_nested_viol01, "A", "nested: operation rings frozen at VPID01 violations");

/* right before the hardware entry, interrupts closed */
void
vmx_nested_entry_check(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	int me = curcpu, vec;

	if (!n->in_l2) {
		if (n->l1_last_cpu1 != 0 && n->l1_last_cpu1 != me + 1 &&
		    !CPU_ISSET(me, &n->l1_flushed)) {
			if (n->skipped_cpu1 == me + 1 &&
			    vcpu->vmx->invept01_n[me] != n->skipped_invept) {
				/* INVVPID skipped here, EPT01 INVEPT executed here by another
				 * vCPU afterwards: the translations are invalidated, not a violation */
				atomic_add_long(&vpid01_covered_by_invept, 1);
				nested_oprec_note(n, VMX_OPR_COVERED, n->l1_last_cpu1, me);
			} else {
				vpid01_violation(vcpu, me);
			}
		}
		n->l1_last_cpu1 = me + 1;
		n->skipped_cpu1 = 0;
		CPU_ZERO(&n->l1_flushed);
		return;
	}
	c = nested_current_cache(n);
	if (c == NULL ||
	    (vmcs12_read_field(c, VMCS_PIN_BASED_CTLS) & PINBASED_EXTINT_EXITING) == 0 ||
	    !vlapic_pending_intr(vm_lapic(vcpu->vcpu), &vec))
		return;
	atomic_add_long(n->imm_armed ? &nested_l2entry_l1intr_imm : &nested_l2entry_l1intr, 1);
}

/*
 * D3 acceptance test, diagnostics only, off by default. nested_diag_d3_break=1 restores the buggy
 * behavior (reflection from the slow path claims the CPU without invalidating the VPID01): it only serves to show
 * that the positive check still works. Procedure: Mk2 with d3_break=1 -> L2 panic within minutes;
 * Mk2 with d3_break=0 -> three clean storms and vpid01_invariant_viol unchanged.
 */
static int nested_diag_d3_break = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_diag_d3_break, CTLFLAG_RWTUN, &nested_diag_d3_break, 0,
    "nested, acceptance test only: restore bug D3 (the slow reflection claims the CPU); 0 = fixed");
/*
 * Mk2 amplifier. During the emulation of a watched episode (reflection 48 on the LAPIC page with
 * RIP at ...ripoff), in the slow path of a randomly chosen L1 VMREAD or VMWRITE (one in every), the thread moves to
 * Y: Hyper-V finishes the handler on Y, and L2 enters and exits on Y. At the slow path of L2's next EPT violation
 * (before nested_ept_slow reflects) the thread returns to X. Mode 1: Y = the core's other logical CPU; mode 2: Y on
 * another core.
 */
static u_int nested_diag_mk2 = 0;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_mk2, CTLFLAG_RWTUN, &nested_diag_mk2, 0,
    "nested, diagnostics: Mk2 (0 off, 1 sibling CPU, 2 other core)");
static u_int nested_diag_mk2_every = 4;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_mk2_every, CTLFLAG_RWTUN, &nested_diag_mk2_every, 0,
    "nested, diagnostics: Mk2 moves the thread on one emulation VMREAD/VMWRITE every N (random)");
static u_int nested_diag_mk2_ripoff = 0x831;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_mk2_ripoff, CTLFLAG_RWTUN, &nested_diag_mk2_ripoff, 0,
    "nested, diagnostics: Mk2 only for episodes with L2's RIP at this offset in the page (0 = all)");
NESTED_CTR(nested_diag_mk2_forward, "nested: Mk2, moves to Y during emulation");
NESTED_CTR(nested_diag_mk2_returns, "nested: Mk2, returns to X before the slow reflection");
NESTED_CTR(nested_diag_mk2_abandoned, "nested: Mk2, returns not made (L2 exit reflected inside vmx_run)");

/* at the opening of an episode (nested_pfrec_cap_e0) */
static void
nested_mk2_episode(struct vmx_nested *n, uint64_t rip)
{
	n->mk2_ep = nested_diag_mk2 != 0 && n->mk2_ret == 0 &&
	    (nested_diag_mk2_ripoff == 0 || (rip & PAGE_MASK) == nested_diag_mk2_ripoff);
}

/* at the start of the slow path (no active VMCS, as for Mk) */
static void
nested_mk2_path_slow(struct vmx_nested *n, uint32_t reason)
{
	int x, y;

	if (n->mk2_ret != 0) {
		if (!n->in_l2) {
			/* still L1 on Y (rest of the emulation), or L2 has already returned to L1 inside vmx_run */
			if (n->mk2_in_l2) {
				n->mk2_ret = 0;
				n->mk2_in_l2 = false;
				atomic_add_long(&nested_diag_mk2_abandoned, 1);
			}
			return;
		}
		if (!n->ept_pending)	/* L2 exit that will not be a slow reflection: wait */
			return;
		nested_mk_move(n->mk2_ret - 1);
		nested_oprec_note(n, OPR_MK2, 2, curcpu);
		n->mk2_ret = 0;
		n->mk2_in_l2 = false;
		atomic_add_long(&nested_diag_mk2_returns, 1);
		return;
	}
	if (!n->mk2_ep || n->in_l2 ||
	    (reason != EXIT_REASON_VMREAD && reason != EXIT_REASON_VMWRITE))
		return;
	if (nested_diag_mk2_every > 1 && (rdtsc() >> 4) % nested_diag_mk2_every != 0)
		return;
	x = curcpu;
	y = nested_diag_mk2 == 2 ? (x + 2) % mp_ncpus : (x ^ 1);
	nested_mk_move(y);
	n->mk2_ep = false;
	n->mk2_ret = x + 1;
	n->mk2_in_l2 = false;
	nested_oprec_note(n, OPR_MK2, 1, curcpu);
	atomic_add_long(&nested_diag_mk2_forward, 1);
}

void
vmx_nested_oprec_inj(struct vmx_vcpu *vcpu, uint32_t info)
{
	if (vcpu->nested != NULL && !vcpu->nested->in_l2)
		nested_oprec_note(vcpu->nested, OPR_INJ, info, curcpu);
}
NESTED_CTR(nested_diag_e0c_no_cr3, "nested: episodes closed without a VMREAD of GUEST_CR3 (no duration)");
/*
 * Time amplifier. Active delay (DELAY) in the first VMREAD of GUEST_CR3 of a watched E0 episode,
 * i.e. before L1's emulator walks the tables; one episode every nested_diag_amp_every.
 * Diagnostics only, off by default (0 us). The slow path runs with the vCPU frozen, outside the critical section.
 */
static u_int nested_diag_amp_us = 0;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_amp_us, CTLFLAG_RWTUN, &nested_diag_amp_us, 0,
    "nested, diagnostics: delay in us on the first VMREAD of GUEST_CR3 of an E0 episode (0 = off)");
static u_int nested_diag_amp_every = 1;
SYSCTL_UINT(_hw_vmm_vmx, OID_AUTO, nested_diag_amp_every, CTLFLAG_RWTUN, &nested_diag_amp_every, 0,
    "nested, diagnostics: amplifier on one E0 episode every N");
static u_int nested_amp_seq;
NESTED_CTR(nested_diag_amp_applied, "nested: E0 episodes lengthened by the amplifier");
NESTED_CTR(nested_diag_amp_us_total, "nested: microseconds added by the amplifier");

static int
nested_dur_class(uint64_t d)
{
	uint64_t us = tsc_freq != 0 ? d * 1000000 / tsc_freq : 0;

	return (us == 0 ? 0 : MIN(flsll(us), NESTED_DUR_N - 1));
}

/* first VMREAD of GUEST_CR3 with the current VMCS12's episode pending */
static void
nested_e0_cr3_read(struct vmx_nested *n)
{
	struct nested_e0slot *s = NESTED_E0SLOT(n->current_vmcs12);
	u_int us = nested_diag_amp_us, every = nested_diag_amp_every;

	if (s->vmcs12 != n->current_vmcs12 || s->pending == 0 || s->t_cr3 != 0)
		return;
	if (us != 0 && (every <= 1 ||
	    atomic_fetchadd_int(&nested_amp_seq, 1) % every == 0)) {
		DELAY(us);
		atomic_add_long(&nested_diag_amp_applied, 1);
		atomic_add_long(&nested_diag_amp_us_total, us);
	}
	s->t_cr3 = rdtsc();
}

static void
nested_e0_duration(struct nested_e0slot *s, int cls, uint64_t t2)
{
	uint64_t a = s->t_cr3;

	if (a == 0 || a < s->t0 || t2 < a) {
		atomic_add_long(&nested_diag_e0c_no_cr3, 1);
		return;
	}
	atomic_add_long(&nested_e0_expo_tsc[cls], a - s->t0);
	atomic_add_long(&nested_e0_dur[cls][0][nested_dur_class(a - s->t0)], 1);
	atomic_add_long(&nested_e0_dur[cls][1][nested_dur_class(t2 - a)], 1);
}

static int
sysctl_nested_e0_duration(SYSCTL_HANDLER_ARGS)
{
	static const char *const nome[3] = { "ilen", "other", "stuck" };
	static const char *const span[2] = { "E0->CR3", "CR3->close" };
	struct sbuf *sb;
	int error, k, t, b;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	sb = sbuf_new_for_sysctl(NULL, NULL, 4096, req);
	sbuf_printf(sb, "\nduration per class, log2 classes of us (0 = <1 us, k = [2^(k-1),2^k) us):\n");
	for (k = 0; k < 3; k++) {
		sbuf_printf(sb, "  %-5s exposure E0->CR3 = %lu ms\n", nome[k], tsc_freq != 0 ?
		    (u_long)(atomic_load_long(&nested_e0_expo_tsc[k]) / (tsc_freq / 1000)) : 0);
		for (t = 0; t < 2; t++) {
			sbuf_printf(sb, "    %-13s", span[t]);
			for (b = 0; b < NESTED_DUR_N; b++)
				if (atomic_load_long(&nested_e0_dur[k][t][b]) != 0)
					sbuf_printf(sb, " %d:%lu", b, atomic_load_long(&nested_e0_dur[k][t][b]));
			sbuf_printf(sb, "\n");
		}
		sbuf_printf(sb, "    E0-last INVEPT");
		for (b = 0; b < NESTED_DUR_N; b++)
			if (atomic_load_long(&nested_e0_invept[k][b]) != 0)
				sbuf_printf(sb, " %d:%lu", b, atomic_load_long(&nested_e0_invept[k][b]));
		sbuf_printf(sb, "\n");
	}
	error = sbuf_finish(sb);
	sbuf_delete(sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_diag_e0_duration, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_nested_e0_duration, "A", "nested: duration of E0 episodes per class in two stretches");

static int
sysctl_nested_e0c_masks(SYSCTL_HANDLER_ARGS)
{
	static const char *const nome[3] = { "ilen", "stuck", "stuck+event" };
	struct sbuf *sb;
	int error, k, m;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	sb = sbuf_new_for_sysctl(NULL, NULL, 1024, req);
	sbuf_printf(sb, "\nmask of EPT12 entries absent at E0 (bit0 code, bit1 and bit2 watched tables):\n");
	for (k = 0; k < 3; k++) {
		sbuf_printf(sb, "  %-13s", nome[k]);
		for (m = 0; m < 8; m++)
			sbuf_printf(sb, " %d:%lu", m, atomic_load_long(&nested_e0_mask[k][m]));
		sbuf_printf(sb, "\n");
	}
	sbuf_printf(sb, "series of consecutive stuck episodes (same VMCS12, same rip0): 1:%lu 2:%lu 3:%lu >=4:%lu\n",
	    atomic_load_long(&nested_e0_runs[0]), atomic_load_long(&nested_e0_runs[1]),
	    atomic_load_long(&nested_e0_runs[2]), atomic_load_long(&nested_e0_runs[3]));
	error = sbuf_finish(sb);
	sbuf_delete(sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_diag_e0c_masks, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_nested_e0c_masks, "A", "nested: EPT12 absence masks per class and stuck series");

static __inline void
nested_oprec_note(struct vmx_nested *n, uint32_t type, uint32_t field,
    uint64_t val)
{
	struct nested_oprec *o;

	if (__predict_true(nested_diag_oprec == 0))
		return;
	o = &n->oprec[n->oprec_i++ % NESTED_OPREC_N];	/* the vCPU thread only */
	o->tsc = rdtsc();
	o->type = type;
	o->cpu = curcpu;
	o->field = field;
	o->val = val;
	/* The code's EPT12 entry at this instant (one access) */
	o->e12 = n->e12w[0].ptr != NULL ? atomic_load_64(n->e12w[0].ptr) : ~0ULL;
}

/* the vCPU's ring in the record, from oldest to newest */
static void
nested_oprec_copy(struct vmx_nested *n, struct nested_pfrec *p)
{
	u_int i, cnt;

	cnt = MIN(n->oprec_i, NESTED_OPREC_N);
	for (i = 0; i < cnt; i++)
		p->ops[i] = n->oprec[(n->oprec_i - cnt + i) % NESTED_OPREC_N];
	p->ops_n = cnt;
}

/* the episode's VMREADs against E0 (VMCS02 before the reflection) */
static const char *
nested_oprec_compare(const struct nested_pfrec *p, uint32_t field,
    uint64_t v)
{
	uint64_t e;
	bool info = false;

	switch (field) {
	case VMCS_GUEST_RIP:			e = p->rip0; break;
	case VMCS_GUEST_CR3:			e = p->cr3_0; break;
	case VMCS_GUEST_RFLAGS:			e = p->rflags0; break;
	case VMCS_GUEST_CS_ACCESS_RIGHTS:	e = p->csar0; break;
	case VMCS_GUEST_SS_ACCESS_RIGHTS:	e = p->ssar0; break;
	case VMCS_GUEST_LINEAR_ADDRESS:		e = p->gla0; break;
	case VMCS_GUEST_PHYSICAL_ADDRESS:	e = p->gpa0; break;
	case VMCS_EXIT_INSTRUCTION_LENGTH:	e = p->ilen0; break;
	case VMCS_IDT_VECTORING_INFO:		e = p->idtv0; break;
	case VMCS_GUEST_INTERRUPTIBILITY:	e = p->intr0; break;
	case VMCS_GUEST_ACTIVITY:		e = p->act0; break;
	case VMCS_EXIT_QUALIFICATION:	/* bits 5:3 are the EPT12 permissions */
		return (((v ^ p->qual0) & ~0x38ULL) != 0 ?
		    "  <-- DIFFERENT from E0 (outside bits 5:3)" : "  = E0 (except 5:3)");
	case VMCS_GUEST_CR0:			e = p->cr0_0; info = true; break;
	case VMCS_GUEST_CR4:			e = p->cr4_0; info = true; break;
	case VMCS_GUEST_IA32_EFER:		e = p->efer0; info = true; break;
	default:
		return ("");
	}
	if (v == e)
		return ("  = E0");
	return (info ? "  (different from the VMCS02: masks/LOAD_EFER, to check)" :
	    "  <-- DIFFERENT from E0");
}

static void
nested_oprec_sbuf(struct sbuf *sb, const struct nested_pfrec *p)
{
	const struct nested_oprec *o;
	u_int i, last48 = UINT_MAX;

	for (i = 0; i < p->ops_n; i++)
		if (p->ops[i].type == OPR_REFL &&
		    (p->ops[i].field & 0xffff) == EXIT_REASON_EPT_FAULT)
			last48 = i;
	sbuf_printf(sb, " L1 VMX operations on this vCPU: %u, oldest "
	    "first (* = from the last reflection 48 on)\n", p->ops_n);
	for (i = 0; i < p->ops_n; i++) {
		o = &p->ops[i];
		sbuf_printf(sb, "  %c%3u %+ld cpu%u %s field=%#x val=%#lx e12=%#lx%s\n",
		    (last48 != UINT_MAX && i >= last48) ? '*' : ' ', i,
		    (long)(o->tsc - p->t0),	/* tsc relative to E0: comparable across vCPUs */
		    (u_int)o->cpu,
		    o->type < nitems(nested_oprec_nome) ?
		    nested_oprec_nome[o->type] : "?", o->field, (u_long)o->val,
		    (u_long)o->e12,
		    (o->type == OPR_VMREAD && last48 != UINT_MAX && i > last48) ?
		    nested_oprec_compare(p, o->field, o->val) : "");
	}
}

static void
nested_pfrec_code_sbuf(struct sbuf *sb, const char *tag,
    const struct vept_diag_code *o)
{
	int i;

	sbuf_printf(sb, "  %s: pte %#lx %#lx %#lx %#lx fail_lvl=%d | page "
	    "l2gpa=%#lx EPT12 r=%d l1gpa=%#lx perm=%#lx hpa_l1=%#lx ombra=%#lx%s\n",
	    tag, (u_long)o->pte[0], (u_long)o->pte[1], (u_long)o->pte[2],
	    (u_long)o->pte[3], o->fail_lvl, (u_long)o->l2gpa, o->r,
	    (u_long)o->l1gpa, (u_long)o->perm, (u_long)o->hpa_l1,
	    (u_long)o->shadow, ((o->shadow & 0x7) != 0 && o->ok_l1 &&
	    (o->shadow & 0x000ffffffffff000ULL) != o->hpa_l1) ? " <-- HPA DIFFERS" : "");
	sbuf_printf(sb, "  %s: byte L1  ", tag);
	for (i = 0; i < o->nbytes && o->ok_l1; i++)
		sbuf_printf(sb, "%02x ", o->b_l1[i]);
	sbuf_printf(sb, "%s\n  %s: EPT02 bytes", o->ok_l1 ? "" : "(not read)",
	    tag);
	for (i = 0; i < o->nbytes && o->ok_sh; i++)
		sbuf_printf(sb, " %02x", o->b_sh[i]);
	sbuf_printf(sb, "%s%s\n", o->ok_sh ? "" : " (no leaf)",
	    (o->ok_l1 && o->ok_sh && memcmp(o->b_l1, o->b_sh, o->nbytes) != 0) ?
	    "  <-- BYTES DIFFER" : "");
}

static void
nested_pfrec_gpr_sbuf(struct sbuf *sb, const char *tag, const uint64_t *g)
{
	sbuf_printf(sb, "  %s: rdi=%#lx rsi=%#lx rdx=%#lx rcx=%#lx r8=%#lx "
	    "r9=%#lx rax=%#lx rbx=%#lx rbp=%#lx r10=%#lx r11=%#lx r12=%#lx "
	    "r13=%#lx r14=%#lx r15=%#lx cr2=%#lx\n", tag, (u_long)g[0],
	    (u_long)g[1], (u_long)g[2], (u_long)g[3], (u_long)g[4],
	    (u_long)g[5], (u_long)g[6], (u_long)g[7], (u_long)g[8],
	    (u_long)g[9], (u_long)g[10], (u_long)g[11], (u_long)g[12],
	    (u_long)g[13], (u_long)g[14], (u_long)g[15]);
}

static void
nested_pfrec_rec_sbuf(struct sbuf *sb, const struct nested_pfrec *p, u_int i, int slot)
{
	const struct nested_oprec *o;
	u_int w, v, k;

	sbuf_printf(sb, "== episode %u vcpu%d seq %lu (%s): E1-E0 %lu tsc, "
	    "E2-E0 %lu tsc; closed on vcpu%d%s%s\n", i, p->vcpu, (u_long)p->seq,
	    p->kind == 1 ? "NORMAL, for comparison" : p->kind == 2 ? "ANOMALOUS: RIP advanced by something else" :
	    p->kind == 3 ? "ANOMALOUS: RIP stuck without an event" : "emulation #PF",
	    (u_long)(p->t1 - p->t0), (u_long)(p->t2 - p->t0), p->vcpu_close,
	    p->migr ? " (VP MIGRATED)" : "", p->pfst_stale ? " WARNING: E0/E1 rewritten meanwhile" : "");
	sbuf_printf(sb, " E0 exit: rip=%#lx cr3=%#lx gpa=%#lx gla=%#lx "
	    "qual=%#lx\n", (u_long)p->rip0, (u_long)p->cr3_0,
	    (u_long)p->gpa0, (u_long)p->gla0, (u_long)p->qual0);
	sbuf_printf(sb, " VMCS12 %#lx; RIP at the next entry %#lx (%s)\n", (u_long)p->vmcs12_0,
	    (u_long)p->rip_next, p->rip_next == p->rip0 + p->ilen0 ? "advanced by ILEN" :
	    p->rip_next == p->rip0 ? "STUCK" : "advanced by SOMETHING ELSE");
	for (w = 0; w < NESTED_E12W; w++)
		sbuf_printf(sb, " watched EPT12 %u: entry at l1gpa %#lx (level %d) E0=%#lx E2=%#lx%s\n", w,
		    (u_long)p->e12_egpa[w], p->e12_lvl[w], (u_long)p->e12_0[w], (u_long)p->e12_2[w],
		    p->e12_0[w] == ~0ULL ? "  (pointer not yet resolved)" :
		    (p->e12_0[w] & 0x7) == 0 ? "  <-- ABSENT at E0" : "");
	sbuf_printf(sb, " E0 VMCS02: cr0=%#lx cr4=%#lx efer=%#lx rflags=%#lx "
	    "cs_ar=%#x ss_ar=%#x intr=%#x activity=%#x idt_vec=%#x/%#x "
	    "ilen=%u\n", (u_long)p->cr0_0, (u_long)p->cr4_0, (u_long)p->efer0,
	    (u_long)p->rflags0, p->csar0, p->ssar0, p->intr0, p->act0,
	    p->idtv0, p->idte0, p->ilen0);
	nested_pfrec_gpr_sbuf(sb, "E0", p->gpr0);
	nested_pfrec_code_sbuf(sb, "E0", &p->c0);
	sbuf_printf(sb, " E1 to L1: reason=%#lx rip=%#lx gpa=%#lx "
	    "gla=%#lx qual=%#lx\n", (u_long)p->reason1, (u_long)p->rip1,
	    (u_long)p->gpa1, (u_long)p->gla1, (u_long)p->qual1);
	nested_pfrec_gpr_sbuf(sb, "E1", p->gpr1);
	sbuf_printf(sb, " E2 entry: info=%#x err=%#x%s cr2=%#lx "
	    "rip=%#lx cr3=%#lx\n", p->info2, p->err2,
	    (p->info2 & (1U << 11)) ? "" : " (error code NOT valid)",
	    (u_long)p->cr2_2, (u_long)p->rip2, (u_long)p->cr3_2);
	if (p->kind == 0) {
		nested_pfrec_gpr_sbuf(sb, "E2", p->gpr2);
		nested_pfrec_code_sbuf(sb, "E2", &p->c2);
		sbuf_printf(sb, " L1's last INVEPT on this vCPU: #%lu "
		    "type=%lu eptp=%#lx %lu tsc before E0, roots kept=%d "
		    "emptied=%d\n", (u_long)p->inv_seq, (u_long)p->inv_type,
		    (u_long)p->inv_eptp, (u_long)(p->t0 - p->inv_tsc),
		    p->inv_kept, p->inv_wiped);
	}
	nested_oprec_sbuf(sb, p);
	if (slot < 0)
		return;
	for (v = 0; v < NESTED_ALLV; v++) {
		if (v == (u_int)p->vcpu || nested_pfrec_all_n[slot][v] == 0)
			continue;
		sbuf_printf(sb, " --- ring of vcpu%u at the same instant (%u operations, tsc relative to vcpu%d's E0)\n",
		    v, nested_pfrec_all_n[slot][v], p->vcpu);
		for (k = 0; k < nested_pfrec_all_n[slot][v]; k++) {
			o = &nested_pfrec_all[slot][v][k];
			sbuf_printf(sb, "   %3u %+ld %s field=%#x val=%#lx e12=%#lx\n", k,
			    (long)(o->tsc - p->t0), o->type < nitems(nested_oprec_nome) ?
			    nested_oprec_nome[o->type] : "?", o->field, (u_long)o->val, (u_long)o->e12);
		}
	}
}

static int
sysctl_nested_pfrec_dump(SYSCTL_HANDLER_ARGS)
{
	struct sbuf *sb;
	u_int i, n, k;
	int error;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	sb = sbuf_new_for_sysctl(NULL, NULL, 4096, req);
	n = atomic_load_int(&nested_pfrec_n);
	if (n > NESTED_PFREC_MAX)
		n = NESTED_PFREC_MAX;
	sbuf_printf(sb, "\n%u record (max %d)\n", n, NESTED_PFREC_MAX);
	for (i = 0; i < n; i++) {
		if (atomic_load_acq_int(&nested_pfrecs[i].done) == 0)
			continue;
		nested_pfrec_rec_sbuf(sb, &nested_pfrecs[i], i, (int)i);
	}
	if (atomic_load_acq_int(&nested_pfrec_norm.done) != 0)
		nested_pfrec_rec_sbuf(sb, &nested_pfrec_norm, NESTED_PFREC_MAX, -1);
	for (k = 0; k < 2; k++) {
		n = MIN(atomic_load_int(&nested_pfrec_anom_n[k]), NESTED_ANOM_MAX);
		if (n > 0)
			sbuf_printf(sb, "\n%u ANOMALOUS episodes of class %s (out of %u)\n", n,
			    k == 0 ? "'RIP advanced by something else'" : "'RIP stuck without an event'",
			    atomic_load_int(&nested_pfrec_anom_n[k]));
		for (i = 0; i < n; i++)
			if (atomic_load_acq_int(&nested_pfrec_anom[k][i].done) != 0)
				nested_pfrec_rec_sbuf(sb, &nested_pfrec_anom[k][i], 100 * (k + 1) + i, -1);
	}
	error = sbuf_finish(sb);
	sbuf_delete(sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_diag_pfrec_dump,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_nested_pfrec_dump, "A",
    "nested: E0/E1/E2 records of LAPIC MMIO episodes with an exception");
NESTED_CTR(nested_ept12_misconf_emul_reflected,
    "nested: EPT misconfigurations found by the emulator reflected");
NESTED_CTR(nested_l2_entries, "nested: entries into L2");
NESTED_CTR(nested_l2_tsc, "nested: guest TSC cycles in L2");
NESTED_CTR(nested_l1_tsc, "nested: guest TSC cycles in L1 (nested vCPU)");
NESTED_CTR(nested_invept_ns_sum, "nested: time in the INVEPT handler (ns)");
static u_long nested_invept_ns_max;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_invept_ns_max, CTLFLAG_RW,
    &nested_invept_ns_max, 0, "nested: maximum INVEPT handler time (ns)");
/* veptrefl(vcpuid, eptp12, l2gpa, qualification, result, VMCS12 HOST_RIP) */
SDT_PROBE_DEFINE6(vmm, vmx, nested, veptrefl, "int", "uint64_t", "uint64_t",
    "uint64_t", "int", "uint64_t");

void
nested_stats_flush(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;

	if (n->st_l2_entries != 0)
		atomic_add_long(&nested_l2_entries, n->st_l2_entries);
	if (n->st_l2_tsc != 0)
		atomic_add_long(&nested_l2_tsc, n->st_l2_tsc);
	if (n->st_l1_tsc != 0)
		atomic_add_long(&nested_l1_tsc, n->st_l1_tsc);
	n->st_l2_entries = n->st_l2_tsc = n->st_l1_tsc = 0;
	vept_stats_flush(n);
}
VMM_STAT_INTEL(VMX_NESTED_VMFAIL, "VMfailValid returned to L1");
VMM_STAT_INTEL(VMX_NESTED_VMFAIL_INVALID, "VMfailInvalid returned to L1");
VMM_STAT_INTEL(VMX_NESTED_MSRBM_UNMAPPED,
    "L1 MSR bitmap active but not mappable");
VMM_STAT_INTEL(VMX_NESTED_VMCS12_SAVED, "VMCS12s saved to memory");
VMM_STAT_INTEL(VMX_NESTED_VMCS12_LOADED, "VMCS12s loaded from memory");
VMM_STAT_INTEL(VMX_NESTED_VMCS12_MEMERR,
    "VMCS12: region corrupt or not mappable");
VMM_STAT_INTEL(VMX_NESTED_IMMEXIT_ARMED, "immediate exits armed by L0");
VMM_STAT_INTEL(VMX_NESTED_IMMEXIT_FIRED, "immediate exits fired");
VMM_STAT_INTEL(VMX_NESTED_IMMEXIT_L1TIMER,
    "deferrals without immediate exit (L1 timer in use)");
VMM_STAT_INTEL(VMX_NESTED_INVEPT_SINGLE, "L1 single-context INVEPTs");
VMM_STAT_INTEL(VMX_NESTED_INVEPT_ALL, "L1 all-context INVEPTs");
VMM_STAT_INTEL(VMX_NESTED_VEPT_WIPED, "shadow EPT roots emptied by INVEPT");

/*
 * Allocate the vCPU's nested state. Idempotent: no-op if already present.
 * Called on the 0->1 transition of the VM_CAP_NESTED_VIRT capability, in
 * process context (ioctl), so M_WAITOK is allowed.
 */
/*
 * Compute the VMX capability MSR values exposed to L1 (D4=C, set A
 * measured from the host), with the documented exclusions and the must-be-1
 * bits of D4.b. Derived from the host MSRs; the exact set is confirmed by
 * kvm-unit-tests' test_vmx_caps on hardware (T1.4 "Done when"). The bits
 * may be refined after that test: see docs/nested/T1.4.md.
 */
static void
vmx_nested_init_msrs(struct vmx_nested *n, bool ad_policy, bool apicacc_policy,
    bool qualkvm_policy)
{
	uint64_t basic, misc, proc2, eptcap;
	uint64_t *m = n->vmx_msr;

	/* IA32_VMX_BASIC: host revision, size 4096, memtype WB,
	 * bit 54 (INS/OUTS reporting) and 55 (true controls). */
	basic = rdmsr(MSR_VMX_BASIC);
	m[0x480 - 0x480] = (basic & 0x7fffffffULL) | (4096ULL << 32) |
	    (6ULL << 50) | (1ULL << 54) | (1ULL << 55);

	/* pin-based (legacy and true): host + ext-int(0) and NMI(3) exiting
	 * must-be-1 in allowed-0 (D4.b). */
	/* Pin-based EXPOSED RAW, as on bare metal (0x7F00000016 on the 9900K:
	 * ext-int/NMI NOT forced, preemption timer present). Hyper-V accepts
	 * this; if ext-int/NMI are forced (allowed-0 bits 0,3) it rejects them
	 * and also drops the preemption timer (evt 46: allowed 0x3F0000001E vs
	 * 0x7F0000001F). Forcing them for L0's safety is NOT needed here: the
	 * VMCS02 composition puts them back (nested_compose_vmcs02: pin |= EXTINT|NMI). */
	m[0x481 - 0x480] = rdmsr(MSR_VMX_PINBASED_CTLS);
	m[0x48d - 0x480] = rdmsr(MSR_VMX_TRUE_PINBASED_CTLS);

	/* proc-based primary, exit, entry: as on the host. */
	m[0x482 - 0x480] = rdmsr(MSR_VMX_PROCBASED_CTLS);
	m[0x48e - 0x480] = rdmsr(MSR_VMX_TRUE_PROCBASED_CTLS);
	/*
	 * Exit/entry: no "clear IA32_BNDCFGS" (exit bit 23) nor "load
	 * IA32_BNDCFGS" (entry bit 16): MPX state is neither switched nor
	 * checked for L2 (like KVM without MPX). We used to expose them and
	 * L1 saw invalid GUEST_BNDCFGS values accepted
	 * (vmx_guest_state_area_test).
	 */
	m[0x483 - 0x480] = rdmsr(MSR_VMX_EXIT_CTLS) & ~((1ULL << 23) << 32);
	m[0x48f - 0x480] = rdmsr(MSR_VMX_TRUE_EXIT_CTLS) & ~((1ULL << 23) << 32);
	m[0x484 - 0x480] = rdmsr(MSR_VMX_ENTRY_CTLS) & ~((1ULL << 16) << 32);
	m[0x490 - 0x480] = rdmsr(MSR_VMX_TRUE_ENTRY_CTLS) & ~((1ULL << 16) << 32);

	/* MISC: host without PT (14), SMBASE (15), VMXOFF-unblock-SMI (28).
	 * The preemption timer rate (bits 0-4) is KEPT: if it is zeroed, Hyper-V
	 * sees the timer advertised but with an invalid rate and excludes it from
	 * the pin-based allowed bits (evt 46 on 0x48D). bit 29 (VMWRITE-any) stays: F0=YES. */
	misc = rdmsr(IA32_VMX_MISC);
	m[0x485 - 0x480] = misc & ~((1ULL << 14) | (1ULL << 15) | (1ULL << 28));

	/* CR0/CR4 fixed e VMCS_ENUM: from the host. */
	m[0x486 - 0x480] = rdmsr(MSR_VMX_CR0_FIXED0);
	m[0x487 - 0x480] = rdmsr(MSR_VMX_CR0_FIXED1);
	m[0x488 - 0x480] = rdmsr(MSR_VMX_CR4_FIXED0);
	m[0x489 - 0x480] = rdmsr(MSR_VMX_CR4_FIXED1);
	m[0x48a - 0x480] = rdmsr(IA32_VMX_VMCS_ENUM);

	/* proc-based2: host MENO le feature escluse, togliendole dalle
	 * allowed-1 (dword alto). Restano EPT, VPID, unrestricted, RDTSCP,
	 * INVPCID, WBINVD, DESC_TABLE, RDRAND/RDSEED, PAUSE_LOOP. */
	proc2 = rdmsr(MSR_VMX_PROCBASED_CTLS2);
	{
		uint64_t exc =
		    (1ULL << 0)  | /* virtualize APIC accesses */
		    (1ULL << 4)  | /* virtualize x2APIC */
		    (1ULL << 8)  | /* APIC register virtualization */
		    (1ULL << 9)  | /* virtual-interrupt delivery */
		    (1ULL << 13) | /* VMFUNC */
		    (1ULL << 14) | /* VMCS shadowing (for L1) */
		    (1ULL << 15) | /* ENCLS exiting */
		    (1ULL << 17) | /* PML */
		    (1ULL << 18) | /* EPT-violation #VE */
		    (1ULL << 20) | /* XSAVES/XRSTORS */
		    (1ULL << 22) | /* mode-based execute control */
		    (1ULL << 23) | /* sub-page write permissions */
		    (1ULL << 24) | /* Intel PT uses guest phys */
		    (1ULL << 25) | /* TSC scaling */
		    (1ULL << 28);  /* ENCLV exiting */
		/* bit 0 offered only with the VM's policy (see
		 * nested_apic_access); 4/8/9 stay removed */
		if (apicacc_policy)
			exc &= ~(1ULL << 0);
		m[0x48b - 0x480] = proc2 & ~(exc << 32);
	}

	/*
	 * EPT/VPID cap: 5-level page walk (7) always removed. EPT A/D (21)
	 * offered to L1 ONLY if the VM has them in its policy (phase A2):
	 * exposure and walker implementation go together. With the
	 * policy off (default) bit 21 stays removed and everything is as before.
	 */
	eptcap = rdmsr(MSR_VMX_EPT_VPID_CAP);
	m[0x48c - 0x480] = eptcap & ~(1ULL << 7);
	if (!ad_policy)
		m[0x48c - 0x480] &= ~(1ULL << 21);
	/* Advanced EPT-violation info removed, as KVM does */
	if (qualkvm_policy)
		m[0x48c - 0x480] &= ~(1ULL << 22);

	/* IA32_FEATURE_CONTROL: LOCK + VMX outside SMX (no SMX). */
	n->feature_control = IA32_FEATURE_CONTROL_LOCK |
	    IA32_FEATURE_CONTROL_VMX_EN;
}

int
vmx_nested_init(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n;
	int i;

	if (vcpu->nested != NULL)
		return (0);

	/* S0: the table only if needed, sleeping is allowed here */
	if (nested_fast_field_validate != 0)
		nested_field_tab_build();
	n = malloc(sizeof(*n), M_VMX_NESTED, M_WAITOK | M_ZERO);
	n->current_vmcs12 = VMCS12_GPA_NONE;
	for (i = 0; i < VMX_NESTED_MAX_VMCS12; i++)
		n->cache[i].vmcs12_gpa = VMCS12_GPA_NONE;
	vmx_nested_init_msrs(n, vcpu->vmx->nested_ad, vcpu->vmx->nested_apicacc,
	    vcpu->vmx->nested_qualkvm);
	if (vcpu->vcpuid == 0)		/* Check what L1 will read */
		printf("vmm nested: 0x48B offered %#lx, 0x48C offered %#lx (qual_kvm=%d apic_access=%d)\n",
		    (u_long)n->vmx_msr[0x48b - 0x480], (u_long)n->vmx_msr[0x48c - 0x480],
		    vcpu->vmx->nested_qualkvm, vcpu->vmx->nested_apicacc);
	n->vpid2 = vpid_alloc(vcpu->vcpuid);	/* separate L2 VPID */
	/*
	 * VMCS02 MSR bitmap: one page per vCPU, aligned and therefore
	 * physically contiguous, allocated HERE where sleeping is allowed (not
	 * in compose); nested_compose_msr_bitmap fills it at every entry.
	 * The VMCS02 pages stay lazy (T1.8, at the VMCS12's VMPTRLD).
	 */
	n->msr_bitmap = malloc_aligned(PAGE_SIZE, PAGE_SIZE, M_VMX_NESTED,
	    M_WAITOK | M_ZERO);
	KASSERT((vtophys(n->msr_bitmap) & PAGE_MASK) == 0,
	    ("vmx_nested_init: MSR bitmap not aligned"));
	memset(n->msr_bitmap, 0xff, PAGE_SIZE);
	/* immediate exit: can the VMCS02 turn on the preemption timer? */
	n->imm_ok = ((rdmsr(MSR_VMX_TRUE_PINBASED_CTLS) >> 32) &
	    PINBASED_PREMPTION_TIMER) != 0;
	/* the shadow EPT mode stays the one chosen at creation */
	n->vept_keep = vmx_vept_keep_enabled();
	/*
	 * VPID tracking: fixed here, for the vCPU's
	 * lifetime. If the VPID02 is not unique (0, equal to the VPID01, from
	 * the fallback space shared between VMs, or the test asks for it) L2
	 * has no TLB tag of its own: the VMCS02 is composed WITHOUT VPID and
	 * the hardware flushes L2's context at every entry and exit. Safe by
	 * construction, at the price of those flushes.
	 */
	n->vpid_track = nested_vpid_track != 0;
	if (n->vpid_track && (n->vpid2 == 0 || n->vpid2 == vcpu->state.vpid ||
	    !vmx_vpid_is_unique(n->vpid2) || nested_vpid_test_off != 0)) {
		n->vpid02_off = true;
		atomic_add_long(&vpid02_off_vcpus, 1);
	}
	/* shadow VMCS: fixed here, for the vCPU's lifetime */
	if (nested_shadow_vmcs != 0) {
		if (((rdmsr(MSR_VMX_PROCBASED_CTLS2) >> 32) &
		    PROCBASED2_VMCS_SHADOWING) == 0 ||
		    (rdmsr(IA32_VMX_MISC) & (1ULL << 29)) == 0) {
			printf("nested shadow VMCS: the hardware has no VMCS "
			    "shadowing or VMWRITE to all fields: staying off\n");
		} else {
			int err;

			sx_xlock(&nested_field_tab_sx);
			shv_global_init();
			sx_xunlock(&nested_field_tab_sx);
			n->sh_vmcs = malloc_aligned(PAGE_SIZE, PAGE_SIZE,
			    M_VMX_NESTED, M_WAITOK | M_ZERO);
			n->sh_vmcs->identifier = vmx_revision() |
			    VMX_VMCS_SHADOW_BIT;
			critical_enter();
			err = vmclear(n->sh_vmcs);	/* SDM 25.11.3 */
			critical_exit();
			if (err == 0)
				n->sh_on = true;
			else {
				free(n->sh_vmcs, M_VMX_NESTED);
				n->sh_vmcs = NULL;
				printf("nested shadow VMCS: initial VMCLEAR "
				    "failed: staying off\n");
			}
		}
	}
	vcpu->nested = n;
	return (0);
}

/*
 * L1's virtual-APIC and APIC-access pages used by the VMCS02: release the
 * references held (see vapic_ck/apicacc_ck in vmx_nested.h) and zero the
 * HPAs. Outside the critical section (vm_gpa_release).
 */
static void
nested_apic_pages_release(struct vmx_nested *n)
{
	if (n->vapic_ck != NULL)
		vm_gpa_release(n->vapic_ck);
	if (n->apicacc_ck != NULL)
		vm_gpa_release(n->apicacc_ck);
	n->vapic_ck = n->apicacc_ck = NULL;
	n->vapic_hpa = n->apicacc_hpa = 0;
}

/*
 * Does L1 ask for "virtualize APIC accesses" for this VMCS12? Only from the
 * VMCS12 and from what was offered to it: secondary group active in the
 * primary controls and secondary bit 0 within the offered allowed-1 bits
 * (VM policy).
 */
static bool
nested_l1_wants_apicacc(struct vmx_nested *n, struct vmcs12_cache *c)
{
	return ((vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
	    PROCBASED_SECONDARY_CONTROLS) != 0 &&
	    (vmcs12_proc2(c) & (uint32_t)(n->vmx_msr[0x48b - 0x480] >> 32) &
	    PROCBASED2_VIRTUALIZE_APIC_ACCESSES) != 0);
}

/*
 * Free the nested state. Idempotent. Called on the capability's 1->0 and
 * from vmx_vcpu_cleanup.
 */
void
vmx_nested_free(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n;
	int i;

	n = vcpu->nested;
	if (n == NULL)
		return;

	for (i = 0; i < VMX_NESTED_MAX_VMCS12; i++) {
		nested_bitmaps_unmap(&n->cache[i]);
		if (n->cache[i].vmcs02 != NULL) {
			vmcs_check_free(n->cache[i].vmcs02, "VMCS02");
			free(n->cache[i].vmcs02, M_VMX_NESTED);
		}
	}
	vmx_vept_flush(n);
	if (n->vpid02_flush_pending)
		atomic_add_long(&vpid02_req_dropped, 1);
	if (n->vpid2 != 0)
		vpid_free(n->vpid2);
	if (n->msr_bitmap != NULL)
		free(n->msr_bitmap, M_VMX_NESTED);
	/* the shadow is not active anywhere: vmx_run always closes it (checked) */
	if (n->sh_vmcs != NULL) {
		vmcs_check_free(n->sh_vmcs, "VMCS shadow");
		free(n->sh_vmcs, M_VMX_NESTED);
	}
	nested_apic_pages_release(n);
	free(n, M_VMX_NESTED);
	vcpu->nested = NULL;
}

/* --- Outcome of a VMX instruction in L1's RFLAGS (SDM 31.2) --- */
static int vmcs12_write_field(struct vmcs12_cache *c, uint32_t enc,
    uint64_t val);	/* defined further down, used by nested_vmx_result */

/*
 * Note: these run in the slow path (vcpu FROZEN), where the VMCS01 is NOT
 * loaded. Guest state (RFLAGS, RIP) is touched through the register API,
 * which loads the VMCS by itself for a non-running vcpu; the exit fields
 * come from the values captured in vmx_exit_process (vcpu->nested->exit_*).
 */
void
nested_vmx_result(struct vmx_vcpu *vcpu, int errnum)
{
	uint64_t rflags;

	vm_get_register(vcpu->vcpu, VM_REG_GUEST_RFLAGS, &rflags);
	rflags &= ~(PSL_C | PSL_PF | PSL_AF | PSL_Z | PSL_N | PSL_V);
	if (errnum != VMXR_SUCCEED && __predict_false(vmx_nested_probe == 7)) {
		/* probe 7: trace the VMfails given to L1 (stops nothing) */
		static int traced7;
		struct vmcs12_cache *cp = nested_current_cache(vcpu->nested);
		uint64_t rip = 0;

		vm_get_register(vcpu->vcpu, VM_REG_GUEST_RIP, &rip);
		/* only the cases with an event to inject (the other VMfails are
		 * mostly the ones the test expects) */
		if (traced7 < 64 && cp != NULL &&
		    (vmcs12_read_field(cp, VMCS_ENTRY_INTR_INFO) &
		    VMCS_INTR_VALID)) {
			traced7++;
			printf("nested_probe VMFAIL#%d err=%d from=%p l1rip=%#lx "
			    "entryinfo12=%#lx pin=%#lx proc=%#lx proc2=%#lx "
			    "exit=%#lx entry=%#lx\n", traced7, errnum,
			    __builtin_return_address(0), (u_long)rip,
			    cp ? (u_long)vmcs12_read_field(cp, VMCS_ENTRY_INTR_INFO) : 0,
			    cp ? (u_long)vmcs12_read_field(cp, VMCS_PIN_BASED_CTLS) : 0,
			    cp ? (u_long)vmcs12_read_field(cp, VMCS_PRI_PROC_BASED_CTLS) : 0,
			    cp ? (u_long)vmcs12_proc2(cp) : 0,
			    cp ? (u_long)vmcs12_read_field(cp, VMCS_EXIT_CTLS) : 0,
			    cp ? (u_long)vmcs12_read_field(cp, VMCS_ENTRY_CTLS) : 0);
		}
	}
	if (errnum != VMXR_SUCCEED) {
		/* SDM VMfail: VMfailValid(errnum) if there is a current VMCS,
		 * otherwise VMfailInvalid (there is nowhere to write the error). */
		struct vmcs12_cache *c = nested_current_cache(vcpu->nested);
		/*
		 * Counters: VMX_NESTED_VMFAIL used to be defined but nothing
		 * incremented it, and the 0 from --get-stats meant nothing.
		 */
		if (c != NULL) {		/* L1 reads it via VMREAD 0x4400 */
			rflags |= PSL_Z;
			vmcs12_write_field(c, VMCS_INSTRUCTION_ERROR, errnum);
			vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMFAIL, 1);
		} else {
			rflags |= PSL_C;
			vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMFAIL_INVALID, 1);
		}
	}
	vm_set_register(vcpu->vcpu, VM_REG_GUEST_RFLAGS, rflags);
}

/*
 * Probe: print host state, controls and exit fields of the CURRENT VMCS
 * (raw vmread: call it only with a VMCS loaded). With
 * hw.vmm.vmx.nested_probe=1..3, see vmx.c.
 */
void
nested_probe_dump(const char *tag)
{
	static const struct { uint32_t enc; const char *nm; } f[] = {
		{ VMCS_HOST_CR0, "H_CR0" }, { VMCS_HOST_CR3, "H_CR3" },
		{ VMCS_HOST_CR4, "H_CR4" }, { VMCS_HOST_RSP, "H_RSP" },
		{ VMCS_HOST_RIP, "H_RIP" }, { VMCS_HOST_CS_SELECTOR, "H_CS" },
		{ VMCS_HOST_SS_SELECTOR, "H_SS" }, { VMCS_HOST_DS_SELECTOR, "H_DS" },
		{ VMCS_HOST_ES_SELECTOR, "H_ES" }, { VMCS_HOST_FS_SELECTOR, "H_FS" },
		{ VMCS_HOST_GS_SELECTOR, "H_GS" }, { VMCS_HOST_TR_SELECTOR, "H_TR" },
		{ VMCS_HOST_FS_BASE, "H_FSB" }, { VMCS_HOST_GS_BASE, "H_GSB" },
		{ VMCS_HOST_TR_BASE, "H_TRB" }, { VMCS_HOST_GDTR_BASE, "H_GDTRB" },
		{ VMCS_HOST_IDTR_BASE, "H_IDTRB" },
		{ VMCS_HOST_IA32_SYSENTER_CS, "H_SECS" },
		{ VMCS_HOST_IA32_SYSENTER_ESP, "H_SESP" },
		{ VMCS_HOST_IA32_SYSENTER_EIP, "H_SEIP" },
		{ VMCS_HOST_IA32_EFER, "H_EFER" }, { VMCS_HOST_IA32_PAT, "H_PAT" },
		{ VMCS_HOST_IA32_PERF_GLOBAL_CTRL, "H_PGC" },
		{ VMCS_PIN_BASED_CTLS, "PIN" }, { VMCS_PRI_PROC_BASED_CTLS, "PROC" },
		{ VMCS_SEC_PROC_BASED_CTLS, "PROC2" }, { VMCS_EXIT_CTLS, "EXIT" },
		{ VMCS_ENTRY_CTLS, "ENTRY" }, { VMCS_EPTP, "EPTP" },
		{ VMCS_VPID, "VPID" }, { VMCS_LINK_POINTER, "LINK" },
		{ VMCS_MSR_BITMAP, "MSRBM" },
		{ VMCS_EXIT_MSR_LOAD_COUNT, "XMLC" },
		{ VMCS_EXIT_MSR_STORE_COUNT, "XMSC" },
		{ VMCS_ENTRY_MSR_LOAD_COUNT, "NMLC" },
		{ VMCS_GUEST_RIP, "G_RIP" }, { VMCS_GUEST_RSP, "G_RSP" },
		{ VMCS_GUEST_RFLAGS, "G_RFL" }, { VMCS_GUEST_CR0, "G_CR0" },
		{ VMCS_GUEST_CR3, "G_CR3" }, { VMCS_GUEST_CR4, "G_CR4" },
		{ VMCS_GUEST_IA32_EFER, "G_EFER" },
		{ VMCS_GUEST_CS_SELECTOR, "G_CS" },
		{ VMCS_GUEST_CS_ACCESS_RIGHTS, "G_CSAR" },
		{ VMCS_GUEST_TR_ACCESS_RIGHTS, "G_TRAR" },
		{ VMCS_GUEST_ACTIVITY, "G_ACT" },
		{ VMCS_GUEST_INTERRUPTIBILITY, "G_INTR" },
		{ VMCS_ENTRY_INTR_INFO, "N_INTINFO" },
		{ VMCS_EXIT_REASON, "X_REASON" },
		{ VMCS_EXIT_QUALIFICATION, "X_QUAL" },
		{ VMCS_EXIT_INTR_INFO, "X_INTINFO" },
		{ VMCS_IDT_VECTORING_INFO, "X_IDTVEC" },
	};
	uint64_t v;
	int i;

	for (i = 0; i < (int)nitems(f); i++) {
		if (i % 6 == 0)
			printf("%snested_probe %s:", i ? "\n" : "", tag);
		if (vmread(f[i].enc, &v) == 0)
			printf(" %s=%#lx", f[i].nm, v);
		else
			printf(" %s=ERR", f[i].nm);
	}
	printf("\n");
}

void
nested_vmfail_invalid(struct vmx_vcpu *vcpu)
{
	uint64_t rflags;

	vm_get_register(vcpu->vcpu, VM_REG_GUEST_RFLAGS, &rflags);
	rflags &= ~(PSL_C | PSL_PF | PSL_AF | PSL_Z | PSL_N | PSL_V);
	rflags |= PSL_C;			/* VMfailInvalid */
	vm_set_register(vcpu->vcpu, VM_REG_GUEST_RFLAGS, rflags);
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMFAIL_INVALID, 1);
}

static void
nested_advance_rip(struct vmx_vcpu *vcpu)
{
	uint64_t rip;

	vm_get_register(vcpu->vcpu, VM_REG_GUEST_RIP, &rip);
	vm_set_register(vcpu->vcpu, VM_REG_GUEST_RIP,
	    rip + vcpu->nested->exit_insn_length);
}

/* 48-bit canonical address (LA57 not exposed to L1) */
static bool
nested_canonical(uint64_t a)
{
	return ((int64_t)(a << 16) >> 16) == (int64_t)a;
}

/*
 * #160 R6: outcome of the memory operand access of an L1 VMX instruction.
 * Previously only the first byte was translated and 8 contiguous bytes were
 * held from that GPA: with the operand straddling a page (offset
 * 0xff9..0xfff, legal per the SDM, which requires alignment of the pointer's
 * VALUE, not of its address) _vm_gpa_hold panicked, and the second page was
 * not translated. Now the access is a copy: vm_copy_setup translates ALL
 * the pages, then holds them all, and only then is a byte copied;
 * vm_copy_teardown on every exit. A "contended" outcome does not exist
 * yet: no path produces it.
 */
enum nested_opnd {
	NOPND_OK,		/* operand copied in full */
	NOPND_INJECTED,	/* #GP/#SS/#PF already injected into L1: restart */
	NOPND_HOST_FATAL,	/* L0 cannot complete the access: no byte copied */
	NOPND_CONTENDED,		/* walk contended beyond the limit: no effect, restart served */
};

/*
 * #160 R3: the operand cannot be completed because of an L0 error (walk of
 * L1's tables on a GPA without memory, operand on a GPA without backing,
 * failed vmread of the segment descriptor). Previously the handler returned
 * 0 without nested_advance_rip: with nextrip already advanced by vm_run,
 * the L1 instruction was silently SKIPPED (no VMfail, no exception). Now,
 * as in Phase C (VEPT_MMIO not emulatable): fatal vCPU latch (which records
 * the advanced nextrip), nextrip back on the instruction, a zero-length
 * BOGUS exit, ENOTRECOVERABLE up to vm_run; K3 rejects every later VM_RUN.
 * No invented exception and no invented VMfail.
 */
static int
nested_operand_latch(struct vmx_vcpu *vcpu, int err, int stage, uint64_t gla,
    int validmask)
{
	struct vm_exit *vme = vm_exitinfo(vcpu->vcpu);
	int error;

	error = vm_fatal_latch(vcpu->vcpu, err, stage, vme->rip, 0, gla, NULL,
	    0, validmask);
	vm_restart_instruction(vcpu->vcpu);	/* vCPU FROZEN: nextrip = RIP */
	vme->exitcode = VM_EXITCODE_BOGUS;
	vme->inst_length = 0;
	atomic_add_long(&nested_operand_fatal, 1);
	SDT_PROBE5(vmm, vmx, nested, opndfatal, vcpu->vcpuid, stage, err,
	    vme->rip, (validmask & VM_FATAL_V_GLA) ? gla : 0);
	return (error);
}

/*
 * #163 (09): limit of the LAST byte of an operand, with the offset NOT truncated
 * (SDM vol. 3A 253668-085US, October 2024, 6.3 "Limit Checking" (5.3 in earlier revisions)). Expand-up: <= limit;
 * expand-down data: <= 0xffff or 0xffffffff depending on the B bit. The first byte (and the lower limit of an
 * expand-down segment) is checked by vie_calculate_gla, with the same type criterion.
 * Flat segment (base 0, limit 0xffffffff, expand-up data or code): per the
 * SDM, with an effective limit of FFFFFFFFH the check is "implementation-
 * specific", and CPUs with VMX do not do it (KVM get_vmx_mem_address): no
 * #GP, the operand continues and the linear address wraps at 4 GB.
 */
static bool
nested_seg_last_ok(const struct seg_desc *d, uint64_t last)
{
	if (d->base == 0 && d->limit == 0xffffffff &&
	    ((SEG_DESC_TYPE(d->access) & 0x8) != 0 ||
	    (SEG_DESC_TYPE(d->access) & 0x4) == 0))	/* flat */
		return (true);
	if ((SEG_DESC_TYPE(d->access) & 0xC) == 0x4)	/* expand-down data */
		return (last <= (SEG_DESC_DEF32(d->access) ? 0xffffffffULL :
		    0xffffULL));
	return (last <= d->limit);
}

/*
 * Decode the memory operand of a VMX instruction (SDM: VM-exit
 * instruction-information field + exit qualification), validate it for
 * 'len' bytes (segment, limit, canonicality of the first and last byte) and
 * copy it from/to 'buf' (VM_PROT_WRITE: to the guest). Stage 10, no
 * more 'add' parameter (all callers passed 0): a non-zero 'add' summed
 * before truncation would reopen the bug fixed by 09 (the EA is truncated
 * ONCE). The INVEPT/INVVPID m128 descriptor is a single 16-byte access: all
 * segment checks before any translation, all pages translated and held
 * before a single byte is copied. The bit format matches the one already
 * used by inout_str_* and by KVM/SDM: addrsize 9:7, seg 17:15, index 21:18
 * (invalid if bit 22), base 26:23 (invalid if bit 27).
 */
static enum nested_opnd
nested_operand_copy(struct vmx_vcpu *vcpu, int prot, void *buf, size_t len)
{
	struct vm_copyinfo ci[4];		/* at most 2 pieces, 2 pages each */
	struct vm_guest_paging paging;
	struct seg_desc desc;
	struct {
		uint64_t gla;
		size_t len;
	} pz[2];
	uint64_t qual, offset, ea, gla0, pga, gpa;
	uint32_t info;
	enum vm_reg_name seg;
	size_t isdone;
	int scaling, addrsize, fault, error, i, k, npg, npz;
	bool contended;			/* walk contended beyond the limit */

	KASSERT(len == 4 || len == 8 || len == 16, ("%s: len %zu", __func__,
	    len));
	CTASSERT(nitems(ci) >= 2 * nitems(pz));
	bzero(ci, sizeof(ci));
	qual = vcpu->nested->exit_qual;		/* captured with the current VMCS */
	info = (uint32_t)vcpu->nested->exit_insn_info;

	scaling = info & 0x3;
	switch ((info >> 7) & 0x7) {
	case 0: addrsize = 2; break;
	case 1: addrsize = 4; break;
	default: addrsize = 8; break;
	}
	seg = vm_segment_name((info >> 15) & 0x7);

	offset = qual;				/* displacement */
	if (((info >> 27) & 0x1) == 0)		/* BaseReg valid */
		offset += vmx_get_guest_reg(vcpu, (info >> 23) & 0xf);
	if (((info >> 22) & 0x1) == 0)		/* IndexReg valid */
		offset += vmx_get_guest_reg(vcpu, (info >> 18) & 0xf) << scaling;

	error = vmx_getdesc(vcpu, seg, &desc);	/* safe: VMPTRLD with the vcpu frozen */
	if (error != 0) {
		/* only a failed vmread (vmcs_getdesc): an L0 error, not L1's */
		(void)nested_operand_latch(vcpu, error, VM_FATAL_NESTED_SEGDESC, 0, 0);
		return (NOPND_HOST_FATAL);
	}
	paging = vcpu->nested->exit_paging;	/* captured with the current VMCS */
	/*
	 * #163 (09): the effective address is computed ONCE, truncated to the
	 * address size; the operand's bytes are at offsets EA + i WITHOUT
	 * truncation (SDM vol. 3A 253668-085US, October 2024, 6.3 "Limit Checking" (5.3 in earlier revisions):
	 * "a quadword at an offset greater than
	 * (effective-limit - 7)" -> #GP, #SS via SS). Previously vie_calculate_gla
	 * was called per half (EA + 8 re-truncated: the second half of an m128 at
	 * 0xfff8 with 16-bit addressing ended up at base + 0) and checked the
	 * limit with each byte's truncated, i.e. wrapped, offset: a quadword at
	 * 0xfffc with limit 0xffff passed. Here vie_calculate_gla checks the
	 * FIRST byte (usable segment, type and permissions, limit, base) and
	 * returns its linear address; the last byte is compared with the limit
	 * here. The bytes are at gla0 + i: 32-bit outside 64-bit mode (base +
	 * offset beyond 4 GB wraps), 64-bit in 64-bit mode (the FS/GS base is
	 * added to the truncated EA, without truncating the sum).
	 */
	ea = offset & (addrsize == 8 ? ~0ULL : addrsize == 4 ? 0xffffffffULL :
	    0xffffULL);
	if (vie_calculate_gla(paging.cpu_mode, seg, &desc, ea, 1, addrsize, prot,
	    &gla0) != 0)
		goto segfault;
	if (paging.cpu_mode != CPU_MODE_64BIT &&
	    !nested_seg_last_ok(&desc, ea + len - 1))
		goto segfault;
	/*
	 * In 64-bit mode vie_calculate_gla does not reject a non-canonical
	 * address: vm_gla2gpa would, but always with #GP and only for the page
	 * it translates. Via SS the SDM wants #SS(0) (kvm-unit-tests
	 * invvpid_test_ss). First AND last byte: the operand may run past it.
	 */
	if (paging.cpu_mode == CPU_MODE_64BIT && (!nested_canonical(gla0) ||
	    !nested_canonical(gla0 + len - 1)))
		goto segfault;
	/*
	 * #162 (08): the access in contiguous linear PIECES. Outside 64-bit mode
	 * the linear address is 32 bits: an operand that crosses 0xffffffff is
	 * split and the rest starts again from 0. Previously vm_copy_setup went
	 * past 4 GB: the 32-bit and PAE walks translate that address through
	 * masked indices, but a #PF would have put it in CR2 as is. With two
	 * pieces ALL the pages are first translated, in order and without
	 * holding them, then the vm_copy_setup calls that hold them: a #PF in
	 * the second piece takes precedence over missing backing in the first,
	 * as in a single access. No byte is copied before everything is held.
	 */
	if (paging.cpu_mode != CPU_MODE_64BIT && gla0 + len > (1ULL << 32)) {
		pz[0].gla = gla0;
		pz[0].len = (1ULL << 32) - gla0;
		pz[1].gla = 0;
		pz[1].len = len - pz[0].len;
		npz = 2;
	} else {
		pz[0].gla = gla0;
		pz[0].len = len;
		npz = 1;
	}
	for (k = 0; npz > 1 && k < npz; k++) {
		npg = (int)(((pz[k].gla & PAGE_MASK) + pz[k].len - 1) / PAGE_SIZE) + 1;
		for (i = 0; i < npg; i++) {
			pga = i == 0 ? pz[k].gla :
			    (pz[k].gla & ~(uint64_t)PAGE_MASK) + i * PAGE_SIZE;
			error = vm_gla2gpa_budget(vcpu->vcpu, &paging, pga, prot,
			    &gpa, &fault, &contended);
			if (error == 0 && !fault && contended)	/* P3 */
				return (NOPND_CONTENDED);
			if (error != 0) {
				(void)nested_operand_latch(vcpu, error,
				    VM_FATAL_NESTED_OPERAND, pga, VM_FATAL_V_GLA);
				return (NOPND_HOST_FATAL);
			}
			if (fault)		/* #PF injected by vm_gla2gpa */
				return (NOPND_INJECTED);
		}
	}
	for (k = 0; k < npz; k++) {
		error = vm_copy_setup_budget(vcpu->vcpu, &paging, pz[k].gla,
		    pz[k].len, prot, &ci[2 * k], 2, &fault, &contended);
		if (error == 0 && !fault && contended) {	/* nothing copied */
			vm_copy_teardown(ci, nitems(ci));	/* the pieces already held */
			return (NOPND_CONTENDED);
		}
		if (error != 0) {
			vm_copy_teardown(ci, nitems(ci));	/* the pieces already held */
			(void)nested_operand_latch(vcpu, error,
			    VM_FATAL_NESTED_OPERAND, pz[k].gla, VM_FATAL_V_GLA);
			return (NOPND_HOST_FATAL);
		}
		if (fault) {			/* #PF injected by vm_gla2gpa */
			vm_copy_teardown(ci, nitems(ci));
			return (NOPND_INJECTED);
		}
	}
	for (k = 0, isdone = 0; k < npz; isdone += pz[k].len, k++) {
		if (prot & VM_PROT_WRITE)
			vm_copyout((const char *)buf + isdone, &ci[2 * k],
			    pz[k].len);
		else
			vm_copyin(&ci[2 * k], (char *)buf + isdone, pz[k].len);
	}
	vm_copy_teardown(ci, nitems(ci));
	return (NOPND_OK);
segfault:
	/* SDM: reference via SS -> #SS(0), otherwise #GP(0) */
	if (seg == VM_REG_GUEST_SS)
		vm_inject_ss(vcpu->vcpu, 0);
	else
		vm_inject_gp(vcpu->vcpu);
	return (NOPND_INJECTED);
}

/* Read the 8 bytes (VMCS/region pointer) at the operand. */
static enum nested_opnd
nested_read_operand_u64(struct vmx_vcpu *vcpu, uint64_t *out)
{
	return (nested_operand_copy(vcpu, VM_PROT_READ, out, sizeof(*out)));
}

/*
 * NOPND_HOST_FATAL outcome in the handler: the latch is already closed and
 * the exit already BOGUS (nested_operand_latch); the handler returns the
 * latch's error, without nested_advance_rip, VMfail or instruction effects.
 */
static int
nested_operand_fail(struct vmx_vcpu *vcpu)
{
	(void)vcpu;
	return (ENOTRECOVERABLE);
}

/*
 * P3 (stage 11): NOPND_CONTENDED outcome in the handler. The operand copy had
 * no effects (no byte copied, no page held, no exception): the instruction
 * restarts and the exit is reported to vm_run, which serves it instead of
 * re-entering from the tight nested loop.
 */
static int
nested_operand_contended(struct vmx_vcpu *vcpu)
{
	vm_restart_instruction(vcpu->vcpu);
	vm_report_contended(vcpu->vcpu);
	return (0);
}

/*
 * CR0/CR4 as L1 sees them: bits owned by L0 (mask) come from the read
 * shadow. Needed because bhyve forces bits such as CR0.NE and CR4.VMXE in
 * the guest's real register. vm_get_register with VMCS_IDENT does
 * VMPTRLD/VMCLEAR by itself: safe in the slow path too.
 */
static uint64_t
nested_guest_cr(struct vmx_vcpu *vcpu, int reg, uint32_t mask_enc,
    uint32_t shadow_enc)
{
	uint64_t v, m, s;

	vm_get_register(vcpu->vcpu, reg, &v);
	vm_get_register(vcpu->vcpu, VMCS_IDENT(mask_enc), &m);
	vm_get_register(vcpu->vcpu, VMCS_IDENT(shadow_enc), &s);
	return ((v & ~m) | (s & m));
}

static bool
nested_fixed_ok(uint64_t val, uint64_t fixed0, uint64_t fixed1)
{
	return ((val & fixed0) == fixed0 && (val & ~fixed1) == 0);
}

static int
nested_vmxon(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t ptr, cr0, cr4;
	uint32_t *p, rev;
	void *cookie;

	/*
	 * In VMX non-root, VMXON ALWAYS exits to L0, before the SDM checks: we
	 * redo them here, in SDM order (like KVM handle_vmxon). Verified by
	 * kvm-unit-tests test_vmxon.
	 */
	cr0 = nested_guest_cr(vcpu, VM_REG_GUEST_CR0, VMCS_CR0_MASK,
	    VMCS_CR0_SHADOW);
	cr4 = nested_guest_cr(vcpu, VM_REG_GUEST_CR4, VMCS_CR4_MASK,
	    VMCS_CR4_SHADOW);
	if ((cr4 & CR4_VMXE) == 0) {		/* precede la VM exit: #UD */
		vm_inject_ud(vcpu->vcpu);
		return (0);
	}
	if (n->exit_paging.cpl != 0) {
		vm_inject_gp(vcpu->vcpu);
		return (0);
	}
	if (n->vmxon) {
		/* invariant, must stay zero */
		atomic_add_long(&nested_inv_vmxon_double, 1);
		if (atomic_cmpset_int(&nested_inv_vmxon_warned, 0, 1))
			printf("vmm nested: VMXON with vmxon already on: vcpu %d "
			    "(VMX state left over from a reset? R2)\n", vcpu->vcpuid);
		nested_vmx_result(vcpu, VMXERR_VMXON_IN_VMX_ROOT);
		goto done;
	}
	if (!nested_fixed_ok(cr0, n->vmx_msr[0x486 - 0x480],
	    n->vmx_msr[0x487 - 0x480]) ||
	    !nested_fixed_ok(cr4, n->vmx_msr[0x488 - 0x480],
	    n->vmx_msr[0x489 - 0x480])) {
		vm_inject_gp(vcpu->vcpu);
		return (0);
	}
	if ((n->feature_control & (IA32_FEATURE_CONTROL_LOCK |
	    IA32_FEATURE_CONTROL_VMX_EN)) != (IA32_FEATURE_CONTROL_LOCK |
	    IA32_FEATURE_CONTROL_VMX_EN)) {
		vm_inject_gp(vcpu->vcpu);
		return (0);
	}
	switch (nested_read_operand_u64(vcpu, &ptr)) {
	case NOPND_OK:
		break;
	case NOPND_INJECTED:
		return (0);
	case NOPND_HOST_FATAL:
		return (nested_operand_fail(vcpu));
	case NOPND_CONTENDED:
		return (nested_operand_contended(vcpu));
	}
	/* VMXON region: 4K aligned, within MAXPHYADDR, correct revision. */
	if ((ptr & PAGE_MASK) != 0 || (ptr >> cpu_maxphyaddr) != 0) {
		nested_vmfail_invalid(vcpu);
		goto done;
	}
	p = vm_gpa_hold(vcpu->vcpu, ptr, sizeof(*p), VM_PROT_READ, &cookie);
	if (p == NULL) {
		nested_vmfail_invalid(vcpu);
		goto done;
	}
	rev = *p;
	vm_gpa_release(cookie);
	if (rev != (uint32_t)(n->vmx_msr[0] & 0x7fffffff)) {
		nested_vmfail_invalid(vcpu);
		goto done;
	}
	n->vmxon_ptr = ptr;
	n->vmxon = true;
	/*
	 * New VMX cycle: the VPID02 is the same as in the
	 * previous cycle and may hold translations from then. The VPID12
	 * identity is forgotten and, with tracking, invalidation is requested
	 * before the first entry into L2 (KVM does the same at first use).
	 *
	 */
	n->last_vpid12_ok = false;
	if (n->vpid_track)
		nested_vpid02_request(n);
	nested_vmx_result(vcpu, VMXR_SUCCEED);
done:
	nested_advance_rip(vcpu);
	return (0);
}

/* --- VMCS12 persistence in its region --- */
#define	VMCS12_OP_SAVE_VMCLEAR	1
#define	VMCS12_OP_SAVE_EVICT	2
#define	VMCS12_OP_SAVE_VMXOFF	3
#define	VMCS12_OP_CLEAR		4
#define	VMCS12_OP_INIT		5
#define	VMCS12_OP_LOAD		6
#define	VMCS12_OP_NOFORMAT	7
#define	VMCS12_OP_CORRUPT	8
#define	VMCS12_OP_UNMAPPED	9

static uint32_t
vmcs12_mem_digest(const struct vmcs12_mem_field *f, uint32_t n)
{
	const uint8_t *p = (const uint8_t *)f;
	uint32_t h = 2166136261U;
	size_t i;

	for (i = 0; i < n * sizeof(*f); i++)
		h = (h ^ p[i]) * 16777619U;
	return (h);
}

/* Is the in-memory format intact? (does not check the revision) */
static bool
vmcs12_mem_valid(const struct vmcs12_mem *m)
{
	uint32_t i, j, enc;

	if (m->magic != VMCS12_MEM_MAGIC || m->version != VMCS12_MEM_VERSION ||
	    m->launched > 1 || m->nfields > VMCS12_NFIELDS)
		return (false);
	for (i = 0; i < m->nfields; i++) {
		enc = m->fields[i].enc;
		if ((enc & 0xffff8000) != 0)
			return (false);
		for (j = 0; j < i; j++)
			if (m->fields[j].enc == enc)
				return (false);
	}
	return (vmcs12_mem_digest(m->fields, m->nfields) == m->digest);
}

/*
 * Write cache c into the region c->vmcs12_gpa with the given launch state
 * (0 for VMCLEAR, the current one for eviction and VMXOFF: L0's eviction
 * is NOT an L1 VMCLEAR). 0 if written; EFAULT if the region is not
 * mappable, and then the caller must NOT discard the slot (only copy).
 * The cache is already complete: L1's VMWRITEs and implicit updates
 * (reflected exits, VM_INSTRUCTION_ERROR, launch state) all write it.
 */
static int
vmcs12_mem_save(struct vmx_vcpu *vcpu, struct vmcs12_cache *c, int launched,
    int op)
{
	struct vmcs12_mem *m;
	void *cookie;
	int i;

	m = vm_gpa_hold(vcpu->vcpu, c->vmcs12_gpa, PAGE_SIZE,
	    VM_PROT_READ | VM_PROT_WRITE, &cookie);
	if (m == NULL) {
		vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_MEMERR, 1);
		SDT_PROBE6(vmm, vmx, nested, vmcs12mem, vcpu->vcpuid,
		    c->vmcs12_gpa, VMCS12_OP_UNMAPPED, c->nfields, launched, 0);
		return (EFAULT);
	}
	for (i = 0; i < c->nfields; i++) {
		m->fields[i].enc = c->fields[i].enc;
		m->fields[i].val_lo = (uint32_t)c->fields[i].val;
		m->fields[i].val_hi = (uint32_t)(c->fields[i].val >> 32);
	}
	m->nfields = c->nfields;
	m->digest = vmcs12_mem_digest(m->fields, m->nfields);
	m->launched = launched ? 1 : 0;
	m->version = VMCS12_MEM_VERSION;
	m->magic = VMCS12_MEM_MAGIC;
	SDT_PROBE6(vmm, vmx, nested, vmcs12mem, vcpu->vcpuid, c->vmcs12_gpa,
	    op, c->nfields, m->launched, m->digest);
	vm_gpa_release(cookie);
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_SAVED, 1);
	return (0);
}

/*
 * VMCLEAR of a VMCS12 that is not in this vCPU's cache. Valid format:
 * keep the fields, launch state = clear. Missing format (VMCS just
 * allocated: the first VMCLEAR is the sequence the SDM recommends) or
 * corrupt: initialize it empty and clear.
 */
static int
vmcs12_mem_clear(struct vmx_vcpu *vcpu, uint64_t gpa)
{
	struct vmcs12_mem *m;
	void *cookie;
	int op;

	m = vm_gpa_hold(vcpu->vcpu, gpa, PAGE_SIZE,
	    VM_PROT_READ | VM_PROT_WRITE, &cookie);
	if (m == NULL) {
		vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_MEMERR, 1);
		SDT_PROBE6(vmm, vmx, nested, vmcs12mem, vcpu->vcpuid, gpa,
		    VMCS12_OP_UNMAPPED, 0, 0, 0);
		return (EFAULT);
	}
	if (vmcs12_mem_valid(m))
		op = VMCS12_OP_CLEAR;
	else {
		op = (m->magic == VMCS12_MEM_MAGIC) ? VMCS12_OP_CORRUPT :
		    VMCS12_OP_INIT;
		if (op == VMCS12_OP_CORRUPT)
			vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_MEMERR, 1);
		m->nfields = 0;
		m->digest = vmcs12_mem_digest(m->fields, 0);
		m->version = VMCS12_MEM_VERSION;
		m->magic = VMCS12_MEM_MAGIC;
	}
	m->launched = 0;
	SDT_PROBE6(vmm, vmx, nested, vmcs12mem, vcpu->vcpuid, gpa, op,
	    m->nfields, 0, m->digest);
	vm_gpa_release(cookie);
	return (0);
}

/* Cache slot for a VMCS12 just loaded: nothing of the previous occupant
 * (fields, mappings, launch state) may survive. */
static void
vmcs12_slot_reset(struct vmcs12_cache *c, uint64_t gpa)
{
	nested_bitmaps_unmap(c);
	c->vmcs12_gpa = gpa;
	c->nfields = 0;
	c->launched = 0;
	c->ml_en_bad = false;
	c->host_dirty = true;
	c->control_dirty = true;
	/* shadow VMCS: we get here only from VMPTRLD after the copy back */
	KASSERT(!c->sh_rw_owned, ("vmcs12_slot_reset: shadow RW fields not recovered"));
	c->sh_guard_hit = false;
}

/*
 * VMPTRLD of a VMCS12 not in the cache: load the region into the slot
 * (already zeroed by vmcs12_slot_reset). 0 loaded or format missing (VMCS
 * never passed through VMCLEAR: empty slot and clear, no invented state);
 * EINVAL format present but corrupt; EFAULT region not mappable.
 */
static int
vmcs12_mem_load(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmcs12_mem *m;
	void *cookie;
	uint32_t i;
	int op, error = 0;

	m = vm_gpa_hold(vcpu->vcpu, c->vmcs12_gpa, PAGE_SIZE, VM_PROT_READ,
	    &cookie);
	if (m == NULL) {
		vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_MEMERR, 1);
		SDT_PROBE6(vmm, vmx, nested, vmcs12mem, vcpu->vcpuid,
		    c->vmcs12_gpa, VMCS12_OP_UNMAPPED, 0, 0, 0);
		return (EFAULT);
	}
	if (m->magic != VMCS12_MEM_MAGIC)
		op = VMCS12_OP_NOFORMAT;
	else if (!vmcs12_mem_valid(m)) {
		op = VMCS12_OP_CORRUPT;
		error = EINVAL;
		vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_MEMERR, 1);
	} else {
		op = VMCS12_OP_LOAD;
		for (i = 0; i < m->nfields; i++) {
			c->fields[i].enc = m->fields[i].enc;
			c->fields[i].val = (uint64_t)m->fields[i].val_lo |
			    (uint64_t)m->fields[i].val_hi << 32;
		}
		c->nfields = m->nfields;
		c->launched = m->launched;
		vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VMCS12_LOADED, 1);
	}
	SDT_PROBE6(vmm, vmx, nested, vmcs12mem, vcpu->vcpuid, c->vmcs12_gpa,
	    op, m->nfields, m->launched, m->digest);
	vm_gpa_release(cookie);
	return (error);
}

static int
nested_vmxoff(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	int i;

	n->vmxon = false;
	n->current_vmcs12 = VMCS12_GPA_NONE;
	shvmcs_set_current(n, NULL);	/* RW fields already recovered in vmx_nested_exit */
	/* VMCS12s still in the cache go to their region, with their launch
	 * state (VMXOFF is not a VMCLEAR); if a region is not writable the
	 * slot stays, as the only copy */
	for (i = 0; i < VMX_NESTED_MAX_VMCS12; i++) {
		if (n->cache[i].vmcs12_gpa == VMCS12_GPA_NONE)
			continue;
		if (vmcs12_mem_save(vcpu, &n->cache[i], n->cache[i].launched,
		    VMCS12_OP_SAVE_VMXOFF) != 0)
			continue;
		nested_bitmaps_unmap(&n->cache[i]);
		n->cache[i].vmcs12_gpa = VMCS12_GPA_NONE;
		n->cache[i].nfields = 0;
		n->cache[i].launched = 0;
	}
	nested_vmx_result(vcpu, VMXR_SUCCEED);
	nested_advance_rip(vcpu);
	return (0);
}

static int
nested_vmclear(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t vmcs12;
	int i;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	switch (nested_read_operand_u64(vcpu, &vmcs12)) {
	case NOPND_OK:
		break;
	case NOPND_INJECTED:
		return (0);
	case NOPND_HOST_FATAL:
		return (nested_operand_fail(vcpu));
	case NOPND_CONTENDED:
		return (nested_operand_contended(vcpu));
	}
	nested_oprec_note(n, OPR_VMCLEAR, 0, vmcs12);
	if ((vmcs12 & PAGE_MASK) != 0 || (vmcs12 >> cpu_maxphyaddr) != 0) {
		nested_vmx_result(vcpu, VMXERR_VMCLEAR_INVALID_ADDRESS);
		goto done;
	}
	if (vmcs12 == n->vmxon_ptr) {
		nested_vmx_result(vcpu, VMXERR_VMCLEAR_VMXON_POINTER);
		goto done;
	}
	if (vmcs12 == n->current_vmcs12) {
		n->current_vmcs12 = VMCS12_GPA_NONE;
		shvmcs_set_current(n, NULL);	/* RW fields already recovered */
	}
	/*
	 * SDM 24.11.3: VMCLEAR writes the VMCS data into its region and sets
	 * its launch state to clear, WITHOUT erasing its fields; a later
	 * VMPTRLD, even on another LP, finds them again. Previously the cache
	 * was freed and the contents were lost (WSL2: VMfail 7).
	 */
	for (i = 0; i < VMX_NESTED_MAX_VMCS12; i++)
		if (n->cache[i].vmcs12_gpa == vmcs12)
			break;
	if (i < VMX_NESTED_MAX_VMCS12) {
		n->cache[i].launched = 0;
		if (vmcs12_mem_save(vcpu, &n->cache[i], 0,
		    VMCS12_OP_SAVE_VMCLEAR) == 0) {
			nested_bitmaps_unmap(&n->cache[i]);
			n->cache[i].vmcs12_gpa = VMCS12_GPA_NONE;
			n->cache[i].nfields = 0;
		}
		/* region not writable: the (clear) slot stays, as the only copy */
	} else
		(void)vmcs12_mem_clear(vcpu, vmcs12);
	nested_vmx_result(vcpu, VMXR_SUCCEED);
done:
	nested_advance_rip(vcpu);
	return (0);
}

static int
nested_vmptrld(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t vmcs12;
	int i, slot;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	switch (nested_read_operand_u64(vcpu, &vmcs12)) {
	case NOPND_OK:
		break;
	case NOPND_INJECTED:
		return (0);
	case NOPND_HOST_FATAL:
		return (nested_operand_fail(vcpu));
	case NOPND_CONTENDED:
		return (nested_operand_contended(vcpu));
	}
	nested_oprec_note(n, OPR_VMPTRLD, 0, vmcs12);
	if ((vmcs12 & PAGE_MASK) != 0 || (vmcs12 >> cpu_maxphyaddr) != 0) {
		nested_vmx_result(vcpu, VMXERR_VMPTRLD_INVALID_ADDRESS);
		goto done;
	}
	if (vmcs12 == n->vmxon_ptr) {
		nested_vmx_result(vcpu, VMXERR_VMPTRLD_VMXON_POINTER);
		goto done;
	}
	/*
	 * VMCS12 revision (first 31 bits) = the one exposed in
	 * IA32_VMX_BASIC; bit 31 (shadow-VMCS indicator) is allowed only if
	 * L1 has VMCS shadowing, which we do NOT expose to it -> error.
	 */
	{
		uint32_t *p, rev;
		void *cookie;

		p = vm_gpa_hold(vcpu->vcpu, vmcs12, sizeof(*p), VM_PROT_READ,
		    &cookie);
		if (p == NULL) {
			nested_vmx_result(vcpu, VMXERR_VMPTRLD_INVALID_ADDRESS);
			goto done;
		}
		rev = *p;
		vm_gpa_release(cookie);
		if (rev != (uint32_t)(n->vmx_msr[0] & 0x7fffffff)) {
			nested_vmx_result(vcpu,
			    VMXERR_VMPTRLD_INCORRECT_REVISION);
			goto done;
		}
	}
	slot = -1;
	for (i = 0; i < VMX_NESTED_MAX_VMCS12; i++) {
		if (n->cache[i].vmcs12_gpa == vmcs12)
			break;
		if (slot < 0 && n->cache[i].vmcs12_gpa == VMCS12_GPA_NONE)
			slot = i;
	}
	if (i == VMX_NESTED_MAX_VMCS12) {	/* not in the cache: load it */
		int j, k, error;

		if (slot < 0) {
			/*
			 * Round-robin eviction: the victim goes to its region WITH
			 * ITS launch state (L0's eviction is not an L1 VMCLEAR).
			 * If it cannot be written it is not discarded: the next
			 * one is tried.
			 */
			for (j = 0; j < VMX_NESTED_MAX_VMCS12; j++) {
				k = (n->evict_next + j) % VMX_NESTED_MAX_VMCS12;
				if (vmcs12_mem_save(vcpu, &n->cache[k],
				    n->cache[k].launched,
				    VMCS12_OP_SAVE_EVICT) == 0) {
					slot = k;
					break;
				}
			}
			if (slot < 0) {
				nested_vmx_result(vcpu,
				    VMXERR_VMPTRLD_INVALID_ADDRESS);
				goto done;
			}
			n->evict_next = (slot + 1) % VMX_NESTED_MAX_VMCS12;
		}
		vmcs12_slot_reset(&n->cache[slot], vmcs12);
		error = vmcs12_mem_load(vcpu, &n->cache[slot]);
		if (error != 0) {
			/*
			 * bhyve format present but corrupt: it is not treated as
			 * a new VMCS. Region not mappable: already excluded by
			 * the revision check above.
			 */
			vmcs12_slot_reset(&n->cache[slot], VMCS12_GPA_NONE);
			nested_vmx_result(vcpu, error == EINVAL ?
			    VMXERR_VMPTRLD_INCORRECT_REVISION :
			    VMXERR_VMPTRLD_INVALID_ADDRESS);
			goto done;
		}
	}
	n->current_vmcs12 = vmcs12;
	shvmcs_set_current(n, nested_current_cache(n));	/* everything to copy */
	nested_vmx_result(vcpu, VMXR_SUCCEED);
done:
	nested_advance_rip(vcpu);
	return (0);
}

static int
nested_vmptrst(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t cur;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	cur = n->current_vmcs12;		/* VMCS12_GPA_NONE if none */
	switch (nested_operand_copy(vcpu, VM_PROT_WRITE, &cur, sizeof(cur))) {
	case NOPND_OK:
		break;
	case NOPND_INJECTED:
		return (0);
	case NOPND_HOST_FATAL:
		return (nested_operand_fail(vcpu));
	case NOPND_CONTENDED:
		return (nested_operand_contended(vcpu));
	}
	nested_vmx_result(vcpu, VMXR_SUCCEED);
	nested_advance_rip(vcpu);
	return (0);
}

/* --- software store of the VMCS12 fields --- */
struct vmcs12_cache *
nested_current_cache(struct vmx_nested *n)
{
	int i;

	if (n->current_vmcs12 == VMCS12_GPA_NONE)
		return (NULL);
	for (i = 0; i < VMX_NESTED_MAX_VMCS12; i++)
		if (n->cache[i].vmcs12_gpa == n->current_vmcs12)
			return (&n->cache[i]);
	return (NULL);
}

static void	shv_guard(struct vmcs12_cache *c, uint32_t enc);

uint64_t
vmcs12_read_field(struct vmcs12_cache *c, uint32_t enc)
{
	int i;

	if (__predict_false(c->sh_rw_owned))	/* shadow VMCS */
		shv_guard(c, enc);
	for (i = 0; i < c->nfields; i++)
		if (c->fields[i].enc == enc)
			return (c->fields[i].val);
	return (0);
}

/*
 * Probe 10, history: the UEFI L2 inside the bhyve L1
 * re-enters with CR0.PG=0 but EFER.LMA=1 and "IA-32e mode guest"=1, a
 * combination that neither the hardware nor L1's bhyve produces. With
 * nested_probe=10 the VMCS12 writes of ENTRY_CTLS, GUEST_IA32_EFER and
 * GUEST_CR0 are recorded (old value, new value, return address = the
 * writing function); probe 10 prints them at the first refused entry.
 * n12hist_rec is not inline: its return address falls in the caller.
 */
#define	N12HIST	256
static struct n12hist {
	uint64_t	tsc;
	const void	*c;
	uintptr_t	ra;
	uint32_t	enc;
	uint64_t	old, val;
} n12hist[N12HIST];
static u_int n12hist_idx;

static __noinline void
n12hist_rec(const void *c, uint32_t enc, uint64_t old, uint64_t val)
{
	struct n12hist *h = &n12hist[atomic_fetchadd_int(&n12hist_idx, 1) %
	    N12HIST];

	h->tsc = rdtsc();
	h->c = c;
	h->ra = (uintptr_t)__builtin_return_address(0);
	h->enc = enc;
	h->old = old;
	h->val = val;
}

static int
vmcs12_write_field(struct vmcs12_cache *c, uint32_t enc, uint64_t val)
{
	int i;

	if (__predict_false(c->sh_rw_owned))	/* shadow VMCS */
		shv_guard(c, enc);
	for (i = 0; i < c->nfields; i++)
		if (c->fields[i].enc == enc) {
			if (__predict_false(vmx_nested_probe == 10) &&
			    (enc == VMCS_ENTRY_CTLS ||
			    enc == VMCS_GUEST_IA32_EFER || enc == VMCS_GUEST_CR0) &&
			    c->fields[i].val != val)
				n12hist_rec(c, enc, c->fields[i].val, val);
			c->fields[i].val = val;
			return (0);
		}
	if (c->nfields >= VMCS12_NFIELDS)
		return (-1);
	c->fields[c->nfields].enc = enc;
	c->fields[c->nfields].val = val;
	c->nfields++;
	return (0);
}

/*
 * L1 VMCS encodings. We expose the same CPU to L1 (VMCS_ENUM included): a
 * field is supported if and only if a real VMREAD of that encoding
 * succeeds (vm_get_register with VMCS_IDENT does VMPTRLD/VMCLEAR by
 * itself). Previously the store accepted ANY encoding (kvm-unit-tests:
 * MAX_INDEX 0x1ff instead of 0x17).
 */
static bool
nested_field_ok_hw(struct vmx_vcpu *vcpu, uint32_t field)
{
	uint64_t tmp;

	if ((field & 0xffff8000) != 0)		/* bits 31:15 reserved */
		return (false);
	return (vm_get_register(vcpu->vcpu, VMCS_IDENT(field), &tmp) == 0);
}

/*
 * S0: the same answer as nested_field_ok_hw
 * without VMX instructions. With the vCPU FROZEN no VMCS is loaded and
 * vm_get_register does VMPTRLD + VMREAD + VMCLEAR of a real VMCS for every
 * L1 VMREAD/VMWRITE (tens of thousands per second with Hyper-V). Here the
 * answer is computed ONCE, with one VMREAD per encoding (bits 14:0) on a
 * test VMCS, and after that it is a bit test. The semantics do NOT change:
 * "valid field" = "L0's hardware VMREAD succeeds", as before. The other two
 * classes are information only:
 *  NFT_RO     "exit information" type (bits 11:10 = 1), read-only per the
 *             SDM; L1's VMWRITE stays allowed as before (MISC bit 29);
 *  NFT_NOFEAT exists in hardware but the feature that uses it is NOT exposed
 *             to L1 (vmx_nested_init_msrs: shadowing, VID/APICv, PML, VMFUNC,
 *             #VE, XSAVES, ENCLS/ENCLV, sub-page, TSC scaling); today L1 can
 *             read and write it, and it is only counted.
 * hw.vmm.vmx.nested_fast_field_validate: 0 = as before (default), 1 = table,
 * 2 = table AND the previous method on every access, with mismatches
 * counted (the answer stays the table's; the mismatch is not hidden).
 */
#define	NFT_HW		0x01
#define	NFT_RO		0x02
#define	NFT_NOFEAT	0x04
static uint8_t nested_field_tab[0x8000];
static int nested_field_tab_ok;		/* 1 = table built */
static struct sx nested_field_tab_sx;
SX_SYSINIT(nested_field_tab, &nested_field_tab_sx, "nested field tab");
static int nested_fast_field_validate = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_fast_field_validate, CTLFLAG_RWTUN,
    &nested_fast_field_validate, 0,
    "nested S0: validation of L1 VMREAD/VMWRITE encodings: 0 = "
    "VMPTRLD/VMREAD/VMCLEAR (as before), 1 = table, 2 = table + comparison");
NESTED_CTR(nested_ffv_lookups, "nested S0: encodings validated with the table");
NESTED_CTR(nested_ffv_nofeat,
    "nested S0: L1 accesses to fields of features not exposed to L1");
NESTED_CTR(nested_ffv_mismatch,
    "nested S0: table and previous method disagree (mode 2)");
static u_long nested_ffv_first_mismatch = ~0UL;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_ffv_first_mismatch, CTLFLAG_RD,
    &nested_ffv_first_mismatch, 0,
    "nested S0: first disagreeing encoding (~0 = none)");
/* fields of the features removed from L1 in vmx_nested_init_msrs (64-bit: HIGH too) */
static const uint16_t nested_nofeat_enc[] = {
	0x0004,		/* EPTP index (#VE) */
	0x0810,		/* guest interrupt status (virtual-interrupt delivery) */
	0x0812,		/* PML index */
	0x200e,		/* PML address */
	0x2014,		/* APIC-access address (virtualize APIC accesses) */
	0x2018,		/* VM-function controls */
	0x201c, 0x201e, 0x2020, 0x2022,	/* EOI-exit bitmap (VID) */
	0x2024,		/* EPTP list (VMFUNC) */
	0x2026,		/* VMREAD bitmap (shadowing) */
	0x2028,		/* VMWRITE bitmap (shadowing) */
	0x202a,		/* #VE information address */
	0x202c,		/* XSS-exiting bitmap (XSAVES/XRSTORS) */
	0x202e,		/* ENCLS-exiting bitmap */
	0x2030,		/* sub-page-permission table pointer */
	0x2032,		/* TSC multiplier (TSC scaling) */
	0x2036,		/* ENCLV-exiting bitmap */
};

/* Fill t[] (0x8000 entries) on the current CPU; 0 if the test VMCS works. */
static int
nested_field_tab_fill(uint8_t *t)
{
	struct vmcs *v;
	uint64_t val;
	uint32_t e;
	u_int i;

	v = malloc_aligned(sizeof(*v), PAGE_SIZE, M_VMX_NESTED,
	    M_WAITOK | M_ZERO);
	v->identifier = vmx_revision();
	if (vmclear(v) != 0) {
		free(v, M_VMX_NESTED);
		return (EIO);
	}
	memset(t, 0, 0x8000);
	VMPTRLD(v);			/* critical_enter */
	for (e = 0; e < 0x8000; e++)
		if (vmread(e, &val) == 0)
			t[e] |= NFT_HW;
	VMCLEAR(v);			/* critical_exit */
	free(v, M_VMX_NESTED);
	for (e = 0; e < 0x8000; e++)
		if (((e >> 10) & 3) == 1)
			t[e] |= NFT_RO;
	for (i = 0; i < nitems(nested_nofeat_enc); i++) {
		e = nested_nofeat_enc[i];
		t[e] |= NFT_NOFEAT;
		if (((e >> 13) & 3) == 1)	/* 64-bit: the HIGH access too */
			t[e | 1] |= NFT_NOFEAT;
	}
	return (0);
}

/* Once, when the first nested vCPU is created (sleeping is allowed). */
static void
nested_field_tab_build(void)
{
	sx_xlock(&nested_field_tab_sx);
	if (!nested_field_tab_ok && nested_field_tab_fill(nested_field_tab) == 0)
		atomic_store_rel_int(&nested_field_tab_ok, 1);
	sx_xunlock(&nested_field_tab_sx);
}

static bool
nested_field_ok(struct vmx_vcpu *vcpu, uint32_t field)
{
	int mode = nested_fast_field_validate;
	bool ok;

	if (mode == 0)
		return (nested_field_ok_hw(vcpu, field));
	/*
	 * Turned on after the vCPU was created: the table is built here, the
	 * first time (slow path, outside the critical section: sleeping is
	 * allowed, VMX is on). NOT in the sysctl handler: with the tunable,
	 * VMX is not yet on when the module loads.
	 */
	if (atomic_load_acq_int(&nested_field_tab_ok) == 0)
		nested_field_tab_build();
	if (atomic_load_acq_int(&nested_field_tab_ok) == 0)
		return (nested_field_ok_hw(vcpu, field));
	ok = (field & 0xffff8000) == 0 &&
	    (nested_field_tab[field] & NFT_HW) != 0;
	atomic_add_long(&nested_ffv_lookups, 1);
	if (ok && (nested_field_tab[field] & NFT_NOFEAT) != 0)
		atomic_add_long(&nested_ffv_nofeat, 1);
	if (mode == 2 && ok != nested_field_ok_hw(vcpu, field)) {
		atomic_add_long(&nested_ffv_mismatch, 1);
		atomic_cmpset_long(&nested_ffv_first_mismatch, ~0UL, field);
	}
	return (ok);
}

/*
 * S0 self-test: writing 1 rebuilds the table on EVERY CPU
 * and compares it with the one in use, encoding by encoding, for all 65536
 * 16-bit values (above 0x7fff both methods say "not valid" because of the
 * check on bits 31:15). Result: total disagreements (0 = ok) and the three
 * classes counted, in nested_ffv_selftest and in the kernel message.
 */
static u_long nested_ffv_selftest = ~0UL;
static int
nested_ffv_selftest_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint8_t *t;
	u_long bad = 0, hw = 0, ro = 0, nf = 0;
	int c, error, val = 0;
	uint32_t e;

	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL || val != 1)
		return (error);
	nested_field_tab_build();
	if (!nested_field_tab_ok)
		return (EIO);
	t = malloc(0x8000, M_VMX_NESTED, M_WAITOK);
	CPU_FOREACH(c) {
		thread_lock(curthread);
		sched_bind(curthread, c);
		thread_unlock(curthread);
		if (nested_field_tab_fill(t) != 0) {
			bad++;
			continue;
		}
		for (e = 0; e < 0x10000; e++) {
			bool a = (e & 0xffff8000) == 0 &&
			    (nested_field_tab[e & 0x7fff] & NFT_HW) != 0;
			bool b = e < 0x8000 && (t[e] & NFT_HW) != 0;
			if (a != b || (e < 0x8000 && t[e] != nested_field_tab[e]))
				bad++;
		}
	}
	thread_lock(curthread);
	sched_unbind(curthread);
	thread_unlock(curthread);
	free(t, M_VMX_NESTED);
	for (e = 0; e < 0x8000; e++) {
		hw += (nested_field_tab[e] & NFT_HW) != 0;
		ro += (nested_field_tab[e] & (NFT_HW | NFT_RO)) == (NFT_HW | NFT_RO);
		nf += (nested_field_tab[e] & (NFT_HW | NFT_NOFEAT)) ==
		    (NFT_HW | NFT_NOFEAT);
	}
	nested_ffv_selftest = bad;
	printf("nested S0: self-test on %d CPUs: %lu disagreements; valid encodings %lu, "
	    "read-only %lu, of features not exposed %lu\n", mp_ncpus, bad,
	    hw, ro, nf);
	return (0);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_ffv_selftest_run,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    nested_ffv_selftest_sysctl, "I",
    "nested S0: write 1 for the table self-test on all CPUs");
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_ffv_selftest, CTLFLAG_RD,
    &nested_ffv_selftest, 0,
    "nested S0: disagreements in the last self-test (~0 = never run)");

/*
 * ===== Hardware shadow VMCS =====
 * L1's VMREAD/VMWRITE on the fields below no longer exit: the hardware
 * serves them from the shadow VMCS pointed to by the VMCS01's link pointer.
 * Invisible to L1 (VMX MSRs, CPUID, L1's VMPTRLD unchanged; VMCS02 without
 * shadowing). The VMCS12 (cache + persistent copy) stays the canonical
 * representation at synchronization boundaries. Ownership rules:
 *
 *  - RO fields (exit information, CS/SS AR): L1's VMWRITE exits; only L0
 *    writes them, in the VMCS12; the shadow holds a copy, updated field by
 *    field (sh_push) before the next entry into L1;
 *  - RW fields (INTERRUPTIBILITY, RFLAGS, RIP): from when L1 enters with the
 *    shadow (cache->sh_rw_owned) the real value is in the shadow; L0 takes
 *    it back (shvmcs_pull) at the start of every handler that consumes the
 *    VMCS12 (VMPTRLD, VMCLEAR, VMLAUNCH/VMRESUME, VMXOFF) and only then may
 *    it read or write them; the L2->L1 reflection happens with the vCPU out
 *    of L1, after the VMRESUME copy back;
 *  - the copy into the shadow covers ONLY the fields in sh_push, and if an
 *    RW field is in sh_push while sh_rw_owned is still true it is an error
 *    : fail-closed.
 * Fail-closed: every VMX error or mismatch records field
 * and reason, writes to the kernel log and stops the VM
 * (VM_SUSPEND_POWEROFF); no automatic fallback.
 * hw.vmm.vmx.nested_shadow_vmcs (tunable): read when the nested vCPU is created.
 * hw.vmm.vmx.nested_shadow_verify: after every copy, re-read the shadow and compare.
 */
static int nested_shadow_vmcs = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_shadow_vmcs, CTLFLAG_RWTUN,
    &nested_shadow_vmcs, 0,
    "nested: hardware shadow VMCS for L1's VMREAD/VMWRITE (read when the "
    "nested vCPU is created; 0 = off)");
static int nested_shadow_verify = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_shadow_verify, CTLFLAG_RWTUN,
    &nested_shadow_verify, 0,
    "nested: shadow VMCS, re-read and compare after every copy (diagnostics)");
/*
 * VPID audit, counters only: behavior does not change.
 * vpid02_vpid12_change: entries into L2 with a VPID12 different from the
 * previous one, today WITHOUT invalidating the shared VPID02 (bug D1);
 * vpid02_invvpid_*: the two VPID02 invalidations that exist today, both on
 * the current CPU only; vpid01_slowpath_claim: L2->L1 exits reflected
 * from the slow path on a CPU other than lastcpu, where lastcpu = curcpu
 * declares coherent a VPID01 never invalidated on that CPU.
 */
/*
 * all of L1's VPID12s share the VPID02, so a VPID12
 * different from the previous one needs a fresh TLB context: with
 * nested_vpid12_flush=1 an INVVPID(VPID02) is requested, executed by
 * vmx_run on the CPU of the next entry into L2 (also at the first entry:
 * the VPID02 has never been invalidated). It only invalidates more.
 * kvm-unit-tests vmx_pf_vpid_test fails without it.
 */
static int nested_vpid12_flush = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_vpid12_flush, CTLFLAG_RWTUN,
    &nested_vpid12_flush, 0,
    "nested: invalidate the shared VPID02 when the VPID12 changes (0 = off)");
/*
 * VPID tracking, read when the nested vCPU is created.
 * Separates the three meanings of lastcpu: the per-CPU host fields have
 * one CPU per VMCS (host_cpu1 of the VMCS01 and of each VMCS02); lastcpu
 * belongs ONLY to the VPID01 (CPU where its TLB is coherent, NOCPU =
 * invalidation pending) and nested no longer writes it, except NOCPU where
 * the SDM requires a flush (VMCS12 without VPID); the VPID02 has its own
 * lastcpu and its own pending request.
 * Effect: no INVVPID(VPID01) at every entry into L2 (false migration), and
 * the VPID02 invalidated on real migrations, on VPID12 change, after
 * an L1 INVVPID executed on another CPU and for deferred requests
 *; the slow path no longer declares the VPID01 coherent.
 * With a non-unique VPID02 the VMCS02 is composed without VPID
 * (vpid02_off): see vmx_nested_init.
 */
/*
 * Fallback test: with nested_vpid_test_off=1 the nested
 * vCPUs created from now on behave as if the allocator had run out of
 * VPIDs (VPID02 not unique): VMCS02 without VPID. Diagnostics only.
 */
static int nested_vpid_test_off = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_vpid_test_off, CTLFLAG_RWTUN,
    &nested_vpid_test_off, 0,
    "nested, test: vpid_track with the VPID02 treated as not unique (VMCS02 "
    "without VPID)");
NESTED_CTR(vpid02_off_vcpus,
    "vpid_track: nested vCPUs with a non-unique VPID02, VMCS02 without VPID");
/*
 * D4, test hook, OFF by default: with nested_vpid_d4_arm =
 * N, one entry in N into the nested slow path (vCPU in L2, frozen) injects a
 * deferred VPID02 invalidation request, as if L1 had written CR3 with the
 * vCPU stopped. With migratore.sh moving the thread between CPUs, the
 * request is born on one CPU and must be satisfied on the CPU of the next
 * entry into L2: if the mechanism were broken, the content tests
 * (vmx_pf_vpid_test, vmx_vpid_ctx_test) would see stale translations.
 */
static int nested_vpid_d4_arm = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_vpid_d4_arm, CTLFLAG_RWTUN,
    &nested_vpid_d4_arm, 0,
    "nested, D4 test: 1 deferred VPID02 request every N entries into the "
    "slow path in L2 (0 = off)");
NESTED_CTR(nested_vpid_d4_injected,
    "D4 test: deferred VPID02 requests injected by the hook");
/*
 * "Virtualize APIC accesses" (secondary control bit 0) for L1,
 * as a GENERAL feature, not as a cure. With the policy on
 * (read when the VM is created) the bit is offered to L1; if L1 turns it
 * on, the VMCS02 uses the HOST page of its APIC-access page (like KVM,
 * nested_get_vmcs12_pages): an L2 access that, translated by EPT12 and
 * EPT01, falls on that page gives an APIC-access exit (44) that is
 * reflected to L1, qualification included.
 * Off: nothing changes compared to before.
 */
static int nested_apic_access = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_apic_access, CTLFLAG_RWTUN,
    &nested_apic_access, 0,
    "nested: offer 'virtualize APIC accesses' to L1 (read when the "
    "VM is created; 0 = off)");
NESTED_CTR(nested_apicacc_l1_wants,
    "APIC-access: entries into L2 where L1 turned on 'virtualize APIC "
    "accesses' in the VMCS12");
NESTED_CTR(nested_apicacc_entries,
    "APIC-access: entries into L2 with the control on in the VMCS02");
NESTED_CTR(nested_apicacc_stop_page,
    "APIC-access: VM stopped, the APIC-access page L1 asked for is not "
    "RAM (no equivalent handling: no silent fallback)");
NESTED_CTR(nested_apicacc_stop_vapic,
    "APIC-access: VM stopped, L1 uses the TPR shadow but its "
    "virtual-APIC page is not RAM");
NESTED_CTR(nested_apicacc_exits,
    "APIC-access: L2 exits 44 reflected to L1");

/*
 * Reflected qualification as in KVM and b22 not offered. Per-VM policy, 0 by default.
 */
static int nested_qual_kvm = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_qual_kvm, CTLFLAG_RWTUN, &nested_qual_kvm, 0,
    "nested: reflected EPT violation qualification as in KVM and 0x48C b22 removed (read when the VM is created)");
/* Qualifications of reflected EPT violations, as L1 receives them; 0 LAPIC page, 1 the others */
#define	NESTED_Q48_N	64
static struct { volatile uint64_t k; u_long n; } nested_q48[2][NESTED_Q48_N];	/* k = qual + 1, 0 = free slot */
NESTED_CTR(nested_diag_q48_full, "nested: reflected qualifications 48 not counted (table full)");
/* Reflected exits 44 per register (EOI, LVT timer, Initial Count, ICR, other) and type (read/write) */
static u_long nested_q44[5][2];

static void
nested_q48_count(int lapic, uint64_t q)
{
	u_int h = (u_int)(q ^ (q >> 7)) % NESTED_Q48_N, i;

	for (i = 0; i < NESTED_Q48_N; i++) {
		typeof(&nested_q48[0][0]) s = &nested_q48[lapic][(h + i) % NESTED_Q48_N];

		if (s->k == q + 1 || (s->k == 0 && atomic_cmpset_64(&s->k, 0, q + 1)) || s->k == q + 1) {
			atomic_add_long(&s->n, 1);
			return;
		}
	}
	atomic_add_long(&nested_diag_q48_full, 1);
}

static int
sysctl_nested_q48(SYSCTL_HANDLER_ARGS)
{
	static const char *const reg[5] = { "EOI b0", "LVT 320", "ICNT 380", "ICR 300/310", "other" };
	struct sbuf *sb;
	int error, l, i;

	if ((error = nested_diag_sysctl_priv(req)) != 0)
		return (error);

	sb = sbuf_new_for_sysctl(NULL, NULL, 4096, req);
	for (l = 0; l < 2; l++) {
		sbuf_printf(sb, "\nreflected qualifications 48, %s:", l == 0 ? "LAPIC page" : "other pages");
		for (i = 0; i < NESTED_Q48_N; i++)
			if (nested_q48[l][i].k != 0)
				sbuf_printf(sb, " %#lx:%lu", (u_long)(nested_q48[l][i].k - 1),
				    atomic_load_long(&nested_q48[l][i].n));
	}
	sbuf_printf(sb, "\nreflected exits 44 (read/write):");
	for (i = 0; i < 5; i++)
		sbuf_printf(sb, " %s %lu/%lu", reg[i], atomic_load_long(&nested_q44[i][0]),
		    atomic_load_long(&nested_q44[i][1]));
	sbuf_printf(sb, "\n");
	error = sbuf_finish(sb);
	sbuf_delete(sb);
	return (error);
}
SYSCTL_PROC(_hw_vmm_vmx, OID_AUTO, nested_diag_q48, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_nested_q48, "A", "nested: reflected qualifications 48 and exits 44 per register");

bool
vmx_nested_qualkvm_policy(void)
{
	return (nested_qual_kvm != 0);
}

bool
vmx_nested_apicacc_policy(void)
{
	return (nested_apic_access != 0 &&
	    ((rdmsr(MSR_VMX_PROCBASED_CTLS2) >> 32) &
	    PROCBASED2_VIRTUALIZE_APIC_ACCESSES) != 0);
}

static int nested_vpid_track = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_vpid_track, CTLFLAG_RWTUN,
    &nested_vpid_track, 0,
    "nested: VPID01/VPID02 and host fields tracked separately (read when the "
    "nested vCPU is created; 0 = off)");
NESTED_CTR(vpid02_vpid12_change,
    "VPID: entries into L2 with a changed VPID12 (shared VPID02 not invalidated)");
NESTED_CTR(vpid02_invvpid_l1insn,
    "VPID: INVVPID(VPID02) for an L1 INVVPID (current CPU only)");
NESTED_CTR(vpid02_invvpid_novpid12,
    "VPID: INVVPID(VPID02) at exit from a VMCS12 without VPID (current CPU)");
NESTED_CTR(vpid02_invvpid_novpid12_slow,
    "VPID: of which with the exit reflected from the slow path");
NESTED_CTR(vpid01_slowpath_claim,
    "VPID: L2->L1 exits from the slow path with lastcpu != curcpu (VPID01 not invalidated)");
NESTED_CTR(vpid01_inrun_lastcpu_other,
    "nested: reflections in vmx_run with lastcpu neither curcpu nor NOCPU (must stay 0)");
static u_int vpid01_inrun_warned;
NESTED_CTR(nested_sh_push, "nested shadow: VMCS12 -> shadow copies");
NESTED_CTR(nested_sh_push_fields, "nested shadow: fields copied into the shadow");
NESTED_CTR(nested_sh_push_tsc, "nested shadow: TSC cycles of copies into the shadow");
NESTED_CTR(nested_sh_pull, "nested shadow: shadow -> VMCS12 copies back");
NESTED_CTR(nested_sh_pull_tsc, "nested shadow: TSC cycles of copies back");
NESTED_CTR(nested_sh_pull_changed,
    "nested shadow: RW fields found changed by L1 at the copy back");
NESTED_CTR(nested_sh_clear, "nested shadow: shadow VMCLEAR at the end of vmx_run");
NESTED_CTR(nested_sh_ctl, "nested shadow: control/bitmap/link rewrites in the VMCS01");
NESTED_CTR(nested_sh_verify, "nested shadow: verify-mode comparisons");
NESTED_CTR(nested_sh_ar_norm,
    "nested shadow: CS/SS AR normalized by the hardware (reserved bits only)");
NESTED_CTR(nested_sh_faults, "nested shadow: errors (VM stopped)");
/*
 * One-shot error injection for the fail-closed test:
 * 1 = mismatch on an RW field at the next copy back, 2 = copy into the
 * shadow of an unrecovered RW field, 3 = VMX error at the next copy into the
 * shadow. The recorded reason carries bit 0x80 (injected).
 */
static int nested_shadow_inject = 0;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, nested_shadow_inject, CTLFLAG_RW,
    &nested_shadow_inject, 0,
    "nested shadow: one-shot simulated error (1 RW, 2 overwrite, 3 VMX)");
u_long nested_sh_entry_after_fault;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_sh_entry_after_fault, CTLFLAG_RD,
    &nested_sh_entry_after_fault, 0,
    "nested shadow: entries made after a recorded error (must be 0)");
NESTED_CTR(nested_sh_blocked, "nested shadow: entries blocked by an error");
static u_long nested_sh_first_fault = 0;
SYSCTL_ULONG(_hw_vmm_vmx, OID_AUTO, nested_sh_first_fault, CTLFLAG_RD,
    &nested_sh_first_fault, 0,
    "nested shadow: first error, (reason << 32) | encoding");

#define	SHV_RW		0x1
static const struct { uint32_t enc; uint32_t fl; } shv_fields[] = {
	{ VMCS_GUEST_INTERRUPTIBILITY, SHV_RW },
	{ VMCS_GUEST_RFLAGS, SHV_RW },
	{ VMCS_GUEST_RIP, SHV_RW },
	{ VMCS_GUEST_CS_ACCESS_RIGHTS, 0 },	/* RO */
	{ VMCS_GUEST_SS_ACCESS_RIGHTS, 0 },
	{ VMCS_EXIT_REASON, 0 },
	{ VMCS_EXIT_QUALIFICATION, 0 },
	{ VMCS_EXIT_INSTRUCTION_LENGTH, 0 },
	{ VMCS_EXIT_INTR_INFO, 0 },
	{ VMCS_EXIT_INTR_ERRCODE, 0 },
	{ VMCS_IDT_VECTORING_INFO, 0 },
	{ VMCS_IDT_VECTORING_ERROR, 0 },
	{ VMCS_EXIT_INSTRUCTION_INFO, 0 },
	{ VMCS_GUEST_LINEAR_ADDRESS, 0 },
	{ VMCS_GUEST_PHYSICAL_ADDRESS, 0 },	/* 64-bit: HIGH too in the bitmap */
};
#define	SHV_N		nitems(shv_fields)
#define	SHV_ALL		((1U << SHV_N) - 1)
CTASSERT(SHV_N <= 32);
static uint32_t shv_rw_mask;		/* bits of the RW fields in shv_fields */
static uint8_t *shv_rbm, *shv_wbm;	/* VMREAD/VMWRITE bitmaps: 1 = exits */
/* error reasons (high 32 bits of nested_sh_first_fault) */
#define	SHF_VMX		1	/* VMPTRLD/VMREAD/VMWRITE/VMCLEAR on the shadow failed */
#define	SHF_GUARD	2	/* L0 touched an RW field in the VMCS12 while the shadow owned it */
#define	SHF_CLOBBER	3	/* copy into the shadow of an unrecovered RW field */
#define	SHF_VERIFY	4	/* shadow re-read differs from the VMCS12 */
#define	SHF_INJECTED	0x80	/* simulated error (nested_shadow_inject) */

static int
shv_idx(uint32_t enc)
{
	u_int i;

	for (i = 0; i < SHV_N; i++)
		if (shv_fields[i].enc == enc)
			return (i);
	return (-1);
}

/* The bitmaps are built once (under nested_field_tab_sx). */
static int
shv_global_init(void)
{
	uint32_t e;
	u_int i;

	sx_assert(&nested_field_tab_sx, SA_XLOCKED);
	if (shv_rbm != NULL)
		return (0);
	shv_rbm = malloc_aligned(PAGE_SIZE, PAGE_SIZE, M_VMX_NESTED, M_WAITOK);
	shv_wbm = malloc_aligned(PAGE_SIZE, PAGE_SIZE, M_VMX_NESTED, M_WAITOK);
	memset(shv_rbm, 0xff, PAGE_SIZE);
	memset(shv_wbm, 0xff, PAGE_SIZE);
	for (i = 0; i < SHV_N; i++) {
		e = shv_fields[i].enc;
		shv_rbm[e >> 3] &= ~(1 << (e & 7));
		if (((e >> 13) & 3) == 1)	/* 64-bit: the HIGH access too */
			shv_rbm[(e | 1) >> 3] &= ~(1 << ((e | 1) & 7));
		if (shv_fields[i].fl & SHV_RW) {
			shv_wbm[e >> 3] &= ~(1 << (e & 7));
			shv_rw_mask |= 1U << i;
		}
	}
	return (0);
}

/* Fail-closed: record, warn, stop the VM. */
static void
shv_fault(struct vmx_vcpu *vcpu, int why, uint32_t enc)
{
	struct vmx_nested *n = vcpu->nested;

	atomic_add_long(&nested_sh_faults, 1);
	atomic_cmpset_long(&nested_sh_first_fault, 0,
	    ((u_long)why << 32) | enc);
	if (!n->sh_fault)
		printf("nested shadow VMCS: vcpu%d error %d on field %#x: "
		    "VM stopped\n", vcpu->vcpuid, why, enc);
	n->sh_fault = true;
	vm_suspend(vcpu->vmx->vm, VM_SUSPEND_POWEROFF);
}

/*
 * Guard in vmcs12_read_field/vmcs12_write_field: an RW field of the mirrored
 * slot touched by L0 without a copy back. The slot does not know its vCPU:
 * it is recorded here and the vCPU's shadow stops at the next entry into L1.
 */
static void
shv_guard(struct vmcs12_cache *c, uint32_t enc)
{
	int i = shv_idx(enc);

	if (i < 0 || (shv_fields[i].fl & SHV_RW) == 0)
		return;
	atomic_add_long(&nested_sh_faults, 1);
	atomic_cmpset_long(&nested_sh_first_fault, 0,
	    ((u_long)SHF_GUARD << 32) | enc);
	c->sh_rw_owned = false;		/* only once; the VM stops */
	c->sh_guard_hit = true;
}

/*
 * shadow -> VMCS12 for the RW fields. Slow path: vCPU FROZEN, no current
 * VMCS (vmx_run does VMCLEAR of the VMCS01 and of the shadow before
 * returning), on any CPU. To be called at the start of every handler that
 * consumes the VMCS12.
 */
static int
shvmcs_pull(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c = n->sh_cache;
	uint64_t v[SHV_N], t0;
	int err = 0;
	u_int i;

	if (!n->sh_on)
		return (0);
	if (n->sh_fault)
		return (EIO);
	if (!n->sh_live || c == NULL || !c->sh_rw_owned)
		return (0);
	if (nested_shadow_inject == 1 &&
	    atomic_cmpset_int(&nested_shadow_inject, 1, 0)) {
		shv_fault(vcpu, SHF_VERIFY | SHF_INJECTED, VMCS_GUEST_RIP);
		return (EIO);
	}
	t0 = rdtsc();
	critical_enter();
	err = vmptrld(n->sh_vmcs);
	for (i = 0; i < SHV_N && err == 0; i++)
		if ((shv_rw_mask & (1U << i)) != 0 || nested_shadow_verify)
			err = vmread(shv_fields[i].enc, &v[i]);
	err |= vmclear(n->sh_vmcs);
	critical_exit();
	if (err != 0) {
		shv_fault(vcpu, SHF_VMX, 0);
		return (EIO);
	}
	c->sh_rw_owned = false;
	for (i = 0; i < SHV_N; i++) {
		uint32_t e = shv_fields[i].enc;
		uint64_t old = vmcs12_read_field(c, e);

		if ((shv_rw_mask & (1U << i)) != 0) {
			if (v[i] != old) {
				atomic_add_long(&nested_sh_pull_changed, 1);
				vmcs12_write_field(c, e, v[i]);
			}
		} else if (nested_shadow_verify && (n->sh_push & (1U << i)) == 0) {
			/* RO not written by L0 since the last copy: must match */
			atomic_add_long(&nested_sh_verify, 1);
			if (v[i] != old) {
				shv_fault(vcpu, SHF_VERIFY, e);
				return (EIO);
			}
		}
	}
	atomic_add_long(&nested_sh_pull, 1);
	atomic_add_long(&nested_sh_pull_tsc, rdtsc() - t0);
	return (0);
}

/* The mirrored VMCS12 changes (VMPTRLD) or goes away (VMCLEAR, VMXOFF). */
static void
shvmcs_set_current(struct vmx_nested *n, struct vmcs12_cache *c)
{
	if (!n->sh_on)
		return;
	KASSERT(n->sh_cache == NULL || !n->sh_cache->sh_rw_owned,
	    ("shvmcs_set_current: RW fields not recovered"));
	/* a guard that fired on the slot leaving the shadow must not be lost */
	if (n->sh_cache != NULL && n->sh_cache->sh_guard_hit)
		n->sh_fault = true;
	n->sh_cache = c;
	n->sh_live = c != NULL;
	n->sh_push = c != NULL ? SHV_ALL : 0;	/* the whole shadow must be filled */
}

/* L0 wrote field enc of VMCS12 c: it must be copied into the shadow again. */
static void
shvmcs_mark(struct vmx_nested *n, struct vmcs12_cache *c, uint32_t enc)
{
	int i;

	if (!n->sh_on || !n->sh_live || c != n->sh_cache)
		return;
	if (enc == ~0U) {
		n->sh_push = SHV_ALL;
		return;
	}
	if ((i = shv_idx(enc)) >= 0)
		n->sh_push |= 1U << i;
}

/*
 * Before every entry into L1 (vmx_run, interrupts off, VMCS01 current,
 * BEFORE the suspend checks: an error stops the VM and the next check exits
 * without entering). Copies the marked fields, then makes the VMCS01
 * consistent with the virtual state: shadowing and bitmaps on between VMXON
 * and VMXOFF, link pointer on the shadow if there is a current VMCS12, ~0
 * otherwise. Always re-reads the VMCS01's real values: bhyve rewrites the
 * secondary controls from cap.proc_ctls2 elsewhere (x2APIC, capability).
 */
/*
 * Cleanup after an error in the copy into the shadow: the shadow must not
 * stay active and the VMCS01 must become current again (errors ignored: the
 * VM stops anyway).
 */
static void
shv_fault_cleanup(struct vmx_vcpu *vcpu)
{
	(void)vmclear(vcpu->nested->sh_vmcs);
	(void)vmptrld(vcpu->vmcs01);
}

bool
vmx_shvmcs_enter(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c = n->sh_cache;
	uint64_t t0, link, want_link, proc2, rb;
	bool want_ctl;
	int err = 0, inj;
	u_int i, k = 0;

	/* synchronous fail-closed: with an error recorded we
	 * never enter again, neither L1 nor L2 */
	if (n->sh_fault || (c != NULL && c->sh_guard_hit)) {
		if (!n->sh_fault)
			shv_fault(vcpu, SHF_GUARD, 0);
		vm_suspend(vcpu->vmx->vm, VM_SUSPEND_POWEROFF);
		atomic_add_long(&nested_sh_blocked, 1);
		return (true);
	}
	if (n->in_l2)
		return (false);		/* in L2 the shadow is not in use */
	inj = nested_shadow_inject;
	if ((inj == 2 || inj == 3) &&
	    atomic_cmpset_int(&nested_shadow_inject, inj, 0)) {
		if (inj == 2) {
			shv_fault(vcpu, SHF_CLOBBER | SHF_INJECTED, 0);
			atomic_add_long(&nested_sh_blocked, 1);
			return (true);
		}
		n->sh_push |= SHV_ALL & ~shv_rw_mask;	/* force a copy... */
		n->sh_inject_vmx = true;		/* ...that fails */
	}
	if (n->sh_live && c != NULL && n->sh_push != 0) {
		if (c->sh_rw_owned && (n->sh_push & shv_rw_mask) != 0) {
			shv_fault(vcpu, SHF_CLOBBER, 0);
			atomic_add_long(&nested_sh_blocked, 1);
			return (true);
		}
		t0 = rdtsc();
		err = vmptrld(n->sh_vmcs);
		if (n->sh_inject_vmx) {
			n->sh_inject_vmx = false;
			err = EIO;
			inj = 3;	/* the reason carries 0x80 even if armed earlier */
		}
		for (i = 0; i < SHV_N && err == 0; i++) {
			if ((n->sh_push & (1U << i)) == 0)
				continue;
			err = vmwrite(shv_fields[i].enc,
			    vmcs12_read_field(c, shv_fields[i].enc));
			k++;
			if (err == 0 && nested_shadow_verify) {
				uint64_t want = vmcs12_read_field(c,
				    shv_fields[i].enc);

				err = vmread(shv_fields[i].enc, &rb);
				atomic_add_long(&nested_sh_verify, 1);
				if (err == 0 && rb != want) {
					/* AR: the hardware may drop reserved
					 * bits */
					if ((i == 3 || i == 4) &&
					    ((rb ^ want) & ~0xfffe0f00ULL) == 0) {
						atomic_add_long(&nested_sh_ar_norm, 1);
						continue;
					}
					shv_fault_cleanup(vcpu);
					shv_fault(vcpu, SHF_VERIFY,
					    shv_fields[i].enc);
					atomic_add_long(&nested_sh_blocked, 1);
					return (true);
				}
			}
		}
		if (err == 0)
			err = vmclear(n->sh_vmcs);
		if (err == 0)
			err = vmptrld(vcpu->vmcs01);	/* becomes current again; stays launched */
		if (err != 0) {
			shv_fault_cleanup(vcpu);
			shv_fault(vcpu, SHF_VMX | (inj == 3 ? SHF_INJECTED : 0), 0);
			atomic_add_long(&nested_sh_blocked, 1);
			return (true);
		}
		n->sh_push = 0;
		atomic_add_long(&nested_sh_push, 1);
		atomic_add_long(&nested_sh_push_fields, k);
		atomic_add_long(&nested_sh_push_tsc, rdtsc() - t0);
	}
	want_ctl = n->vmxon;
	want_link = (want_ctl && n->sh_live) ? vtophys(n->sh_vmcs) : ~0UL;
	proc2 = vmcs_read(VMCS_SEC_PROC_BASED_CTLS);
	if (((proc2 & PROCBASED2_VMCS_SHADOWING) != 0) != want_ctl) {
		if (want_ctl) {
			vmcs_write(VMCS_VMREAD_BITMAP, vtophys(shv_rbm));
			vmcs_write(VMCS_VMWRITE_BITMAP, vtophys(shv_wbm));
			proc2 |= PROCBASED2_VMCS_SHADOWING;
		} else
			proc2 &= ~PROCBASED2_VMCS_SHADOWING;
		vmcs_write(VMCS_SEC_PROC_BASED_CTLS, proc2);
		atomic_add_long(&nested_sh_ctl, 1);
	}
	link = vmcs_read(VMCS_LINK_POINTER);
	if (link != want_link) {
		vmcs_write(VMCS_LINK_POINTER, want_link);
		atomic_add_long(&nested_sh_ctl, 1);
	}
	if (want_link != ~0UL) {
		n->sh_active = true;	/* VMCLEAR at the end of vmx_run */
		c->sh_rw_owned = true;	/* from here the RW fields belong to the shadow */
	}
	return (false);
}

/*
 * End of vmx_run, still in the critical section on the CPU of the last
 * entry: the shadow referenced by the link pointer became active at the
 * entry (SDM 24.11.1) and must be closed HERE, before the thread can migrate.
 */
void
vmx_shvmcs_run_end(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;

	if (n->sh_fault && n->sh_vmcs != NULL) {
		(void)vmclear(n->sh_vmcs);	/* after an error: never active */
		n->sh_active = false;
		return;
	}
	if (!n->sh_active)
		return;
	n->sh_active = false;
	if (vmclear(n->sh_vmcs) != 0)
		shv_fault(vcpu, SHF_VMX, 1);
	atomic_add_long(&nested_sh_clear, 1);
}

/* Field width (bits 14:13): 0=16, 1=64, 2=32, 3=natural. */
#define	NESTED_FIELD_WIDTH(f)	(((f) >> 13) & 3)
/* HIGH access (bit 0) of a 64-bit field = upper half of the same field. */
#define	NESTED_FIELD_HIGH(f)	(NESTED_FIELD_WIDTH(f) == 1 && ((f) & 1) != 0)

static uint64_t
nested_field_mask(uint32_t field)
{
	switch (NESTED_FIELD_WIDTH(field)) {
	case 0:	return (0xffffULL);
	case 2:	return (0xffffffffULL);
	default: return (~0ULL);
	}
}

/*
 * L1 VMREAD/VMWRITE. All the instructions exit (no hardware shadowing yet:
 * that is an optimization deferred to T2) and are handled in software on the
 * current VMCS12's store. Operand decode: field in reg2 (bits 31:28),
 * value/dest in reg1 (bits 6:3) if register (bit 10), otherwise a memory
 * operand (SDM/KVM).
 */
/*
 * Stage 10, K3 (SDM vol. 3C, VMREAD/VMWRITE/INVEPT/INVVPID: outside 64-bit
 * mode register operands are 32 bits and bits 63:32 are ignored; KVM
 * kvm_register_read): the operand register as the instruction sees it. Single
 * point for the VMREAD/VMWRITE field, the VMWRITE register value and the
 * INVEPT/INVVPID type. VMX instructions in compatibility mode give #UD before
 * the exit: outside 64-bit mode only protected mode gets here.
 */
static uint64_t
nested_reg_operand(struct vmx_vcpu *vcpu, int reg)
{
	uint64_t v;

	v = vmx_get_guest_reg(vcpu, reg);
	if (vcpu->nested->exit_paging.cpu_mode != CPU_MODE_64BIT)
		v &= 0xffffffffULL;
	return (v);
}

static int
nested_vmread(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint64_t val, field64;
	uint32_t info, field;
	size_t len;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	c = nested_current_cache(n);
	if (c == NULL) { nested_vmfail_invalid(vcpu); goto done; }

	info = (uint32_t)vcpu->nested->exit_insn_info; /* captured */
	field64 = nested_reg_operand(vcpu, (info >> 28) & 0xf);
	field = (uint32_t)field64;
	/*
	 * Stage 10, K2 (SDM VMREAD/VMWRITE: in 64-bit mode a field with
	 * non-zero bits 63:32 matches no component -> VMfail(12)). Outside
	 * 64-bit mode nested_reg_operand has already zeroed them.
	 */
	if ((field64 >> 32) != 0 || !nested_field_ok(vcpu, field)) {
		nested_vmx_result(vcpu, VMXERR_UNSUPPORTED_VMCS_COMPONENT);
		goto done;
	}
	if (NESTED_FIELD_HIGH(field))
		val = vmcs12_read_field(c, field & ~1U) >> 32;
	else
		val = vmcs12_read_field(c, field) & nested_field_mask(field);
	/*
	 * #160 R7: outside 64-bit mode the operand is 32 bits (SDM VMREAD):
	 * the field's high bits are not read, and 4 bytes are written to
	 * memory, not 8 (previously: 4 bytes past the operand were overwritten).
	 */
	len = vcpu->nested->exit_paging.cpu_mode == CPU_MODE_64BIT ? 8 : 4;
	if (len == 4)
		val &= 0xffffffffULL;

	if (__predict_false(nested_diag_pfrec != 0) && field == VMCS_GUEST_CR3)
		nested_e0_cr3_read(n);		/* duration and amplifier */
	nested_oprec_note(n, OPR_VMREAD, field, val);
	if ((info >> 10) & 0x1) {
		vmx_set_guest_reg(vcpu, (info >> 3) & 0xf, val);
	} else {
		switch (nested_operand_copy(vcpu, VM_PROT_WRITE, &val, len)) {
		case NOPND_OK:
			break;
		case NOPND_INJECTED:
			return (0);
		case NOPND_HOST_FATAL:
			return (nested_operand_fail(vcpu));
		case NOPND_CONTENDED:
			return (nested_operand_contended(vcpu));
		}
	}
	nested_vmx_result(vcpu, VMXR_SUCCEED);
done:
	nested_advance_rip(vcpu);
	return (0);
}

static int
nested_vmwrite(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint64_t val, field64;
	uint32_t info, field;
	size_t len;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	c = nested_current_cache(n);
	if (c == NULL) { nested_vmfail_invalid(vcpu); goto done; }

	info = (uint32_t)vcpu->nested->exit_insn_info; /* captured */
	field64 = nested_reg_operand(vcpu, (info >> 28) & 0xf);
	field = (uint32_t)field64;

	/*
	 * #160 R7: outside 64-bit mode the source is 32 bits (SDM VMWRITE):
	 * 4 bytes are read, and a wider field has its high bits zeroed.
	 */
	len = vcpu->nested->exit_paging.cpu_mode == CPU_MODE_64BIT ? 8 : 4;
	val = 0;
	if ((info >> 10) & 0x1) {
		val = nested_reg_operand(vcpu, (info >> 3) & 0xf);
	} else {
		switch (nested_operand_copy(vcpu, VM_PROT_READ, &val, len)) {
		case NOPND_OK:
			break;
		case NOPND_INJECTED:
			return (0);
		case NOPND_HOST_FATAL:
			return (nested_operand_fail(vcpu));
		case NOPND_CONTENDED:
			return (nested_operand_contended(vcpu));
		}
	}
	/*
	 * Stage 10, K2 (SDM VMREAD/VMWRITE: in 64-bit mode a field with
	 * non-zero bits 63:32 matches no component -> VMfail(12)). Outside
	 * 64-bit mode nested_reg_operand has already zeroed them.
	 */
	if ((field64 >> 32) != 0 || !nested_field_ok(vcpu, field)) {
		nested_vmx_result(vcpu, VMXERR_UNSUPPORTED_VMCS_COMPONENT);
		goto done;
	}
	if (NESTED_FIELD_HIGH(field)) {		/* writes the upper half */
		field &= ~1U;
		val = (vmcs12_read_field(c, field) & 0xffffffffULL) |
		    (val << 32);
	} else
		val &= nested_field_mask(field);
	/* F0: VMWRITE to any field (MISC bit 29) = YES -> no RO refusal. */
	if (vmcs12_write_field(c, field, val) != 0) {
		nested_vmx_result(vcpu, VMXERR_UNSUPPORTED_VMCS_COMPONENT);
		goto done;
	}
	shvmcs_mark(n, c, field);	/* shadow RO field: must be copied again */
	nested_oprec_note(n, OPR_VMWRITE, field, val);
	c->control_dirty = true;
	c->host_dirty = true;
	nested_vmx_result(vcpu, VMXR_SUCCEED);
done:
	nested_advance_rip(vcpu);
	return (0);
}


/*
 * L1 -> L2: VMLAUNCH (is_resume=false) / VMRESUME (is_resume=true).
 * Prepares and composes the VMCS02, makes it current and lets vm_run (after
 * the goto restart) enter it. On failure it restores the VMCS01 and reflects
 * a VMfail to L1 (during bring-up, safer than suspending the VM). Always
 * returns 0: the outcome is in L1's RFLAGS (failure) or in the entry into L2.
 */
/*
 * SDM 26.2.1 checks (control fields, VMfailValid 7) and 26.2.2-26.2.4 (host
 * state and address-space size, VMfailValid 8) on the VMCS12, against the
 * VMX capabilities EXPOSED to L1 (n->vmx_msr). They used to be "deferred":
 * the composition adds the mandatory bits itself and hid L1's errors
 * (kvm-unit-tests vmx_controls_test, vmx_host_state_area_test). Slow path:
 * may read L1 memory (VTPR of the virtual-APIC page). 0 if all valid.
 */
static bool
nested_pa_ok(uint64_t pa, uint64_t align)
{
	return ((pa & (align - 1)) == 0 && (pa >> cpu_maxphyaddr) == 0);
}

/*
 * #162: EPTP valid for the EPT capabilities exposed to L1 (the virtual
 * EPT/VPID cap): memory type UC (bit 8) or WB (bit 14), 4-level page walk
 * (5 is not exposed), A/D only with bit 21, bits 11:7 zero, within
 * MAXPHYADDR. The same check serves VM entry (SDM 26.2.1.1) and
 * single-context INVEPT ("an EPTP that would cause VM entry to fail" ->
 * VMfail; KVM nested_vmx_check_eptp). It used to be written only in the
 * entry check.
 */
static bool
nested_eptp_ok(uint64_t cap, uint64_t e)
{
	uint64_t mt = e & 7;

	return (((mt == 0 && (cap & (1ULL << 8))) ||
	    (mt == 6 && (cap & (1ULL << 14)))) &&
	    ((e >> 3) & 7) == 3 &&
	    ((e & (1ULL << 6)) == 0 || (cap & (1ULL << 21)) != 0) &&
	    (e & 0xf80) == 0 && (e >> cpu_maxphyaddr) == 0);
}

static bool
nested_ctl_ok(uint32_t val, uint64_t msr)
{
	return ((val & (uint32_t)msr) == (uint32_t)msr &&
	    (val & ~(uint32_t)(msr >> 32)) == 0);
}

static bool
nested_msr_area_ok(struct vmcs12_cache *c, uint32_t addr_f, uint32_t cnt_f)
{
	uint64_t a = vmcs12_read_field(c, addr_f);
	uint64_t n = vmcs12_read_field(c, cnt_f);
	uint64_t len, last;

	if (n == 0)
		return (true);
	if ((a & 0xf) != 0 || n > NESTED_MSR_MAX_ENTRIES ||
	    (a >> cpu_maxphyaddr) != 0)
		return (false);
	len = n * sizeof(struct msr_entry);
	if (a > UINT64_MAX - (len - 1))
		return (false);
	last = a + len - 1;
	return ((last >> cpu_maxphyaddr) == 0);
}

static int
nested_check_vmentry(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t *m = n->vmx_msr;
	bool tru = (m[0] >> 55) & 1;
	uint32_t pin, proc, proc2, exitc, entryc, info;
	uint64_t misc = m[0x485 - 0x480], cap = m[0x48c - 0x480];
	uint64_t v, l1efer = 0;
	bool hostlm;
	int i;

	pin = (uint32_t)vmcs12_read_field(c, VMCS_PIN_BASED_CTLS);
	proc = (uint32_t)vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS);
	proc2 = (proc & PROCBASED_SECONDARY_CONTROLS) ?
	    (uint32_t)vmcs12_proc2(c) : 0;
	exitc = (uint32_t)vmcs12_read_field(c, VMCS_EXIT_CTLS);
	entryc = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_CTLS);

	/* --- 26.2.1.1 execution controls --- */
	if (!nested_ctl_ok(pin, m[(tru ? 0x48d : 0x481) - 0x480]) ||
	    !nested_ctl_ok(proc, m[(tru ? 0x48e : 0x482) - 0x480]) ||
	    ((proc & PROCBASED_SECONDARY_CONTROLS) &&
	    !nested_ctl_ok(proc2, m[0x48b - 0x480])))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if (vmcs12_read_field(c, VMCS_CR3_TARGET_COUNT) > ((misc >> 16) & 0x1ff))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc & PROCBASED_IO_BITMAPS) &&
	    (!nested_pa_ok(vmcs12_read_field(c, VMCS_IO_BITMAP_A), PAGE_SIZE) ||
	    !nested_pa_ok(vmcs12_read_field(c, VMCS_IO_BITMAP_B), PAGE_SIZE)))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc & PROCBASED_MSR_BITMAPS) &&
	    !nested_pa_ok(vmcs12_read_field(c, VMCS_MSR_BITMAP), PAGE_SIZE))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if (proc & PROCBASED_USE_TPR_SHADOW) {
		uint64_t va = vmcs12_read_field(c, VMCS_VIRTUAL_APIC);
		uint32_t thr = (uint32_t)vmcs12_read_field(c, VMCS_TPR_THRESHOLD);

		if (!nested_pa_ok(va, PAGE_SIZE))
			return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		if ((proc2 & PROCBASED2_VIRTUAL_INTERRUPT_DELIVERY) == 0) {
			if ((thr & ~0xfU) != 0)
				return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
			if ((proc2 & PROCBASED2_VIRTUALIZE_APIC_ACCESSES) == 0) {
				uint8_t *pg;
				void *ck;
				uint8_t vtpr;

				/* non-RAM page: the CPU reads whatever is there;
				 * not a format error -> no VMfail */
				pg = vm_gpa_hold(vcpu->vcpu, va, PAGE_SIZE,
				    VM_PROT_READ, &ck);
				if (pg != NULL) {
					vtpr = pg[0x80];
					vm_gpa_release(ck);
					if ((thr & 0xf) > (uint32_t)(vtpr >> 4))
						return (
						    VMXERR_ENTRY_INVALID_CONTROL_FIELD);
				}
			}
		}
	} else if (proc2 & (PROCBASED2_VIRTUALIZE_X2APIC_MODE |
	    PROCBASED2_APIC_REGISTER_VIRTUALIZATION |
	    PROCBASED2_VIRTUAL_INTERRUPT_DELIVERY))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((pin & PINBASED_NMI_EXITING) == 0 && (pin & PINBASED_VIRTUAL_NMI))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((pin & PINBASED_VIRTUAL_NMI) == 0 &&
	    (proc & PROCBASED_NMI_WINDOW_EXITING))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc2 & PROCBASED2_VIRTUALIZE_APIC_ACCESSES) &&
	    !nested_pa_ok(vmcs12_read_field(c, VMCS_APIC_ACCESS), PAGE_SIZE))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc2 & PROCBASED2_VIRTUALIZE_X2APIC_MODE) &&
	    (proc2 & PROCBASED2_VIRTUALIZE_APIC_ACCESSES))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc2 & PROCBASED2_VIRTUAL_INTERRUPT_DELIVERY) &&
	    (pin & PINBASED_EXTINT_EXITING) == 0)
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc2 & PROCBASED2_ENABLE_VPID) &&
	    (vmcs12_read_field(c, VMCS_VPID) & 0xffff) == 0)
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc2 & PROCBASED2_ENABLE_EPT) &&
	    !nested_eptp_ok(cap, vmcs12_read_field(c, VMCS_EPTP)))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((proc2 & PROCBASED2_UNRESTRICTED_GUEST) &&
	    (proc2 & PROCBASED2_ENABLE_EPT) == 0)
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);

	/* --- 26.2.1.2 exit controls --- */
	if (!nested_ctl_ok(exitc, m[(tru ? 0x48f : 0x483) - 0x480]))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if ((pin & PINBASED_PREMPTION_TIMER) == 0 &&
	    (exitc & VM_EXIT_SAVE_PREEMPTION_TIMER))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	if (!nested_msr_area_ok(c, VMCS_EXIT_MSR_STORE,
	    VMCS_EXIT_MSR_STORE_COUNT) ||
	    !nested_msr_area_ok(c, VMCS_EXIT_MSR_LOAD, VMCS_EXIT_MSR_LOAD_COUNT))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);

	/* --- 26.2.1.3 entry controls --- */
	if (!nested_ctl_ok(entryc, m[(tru ? 0x490 : 0x484) - 0x480]) ||
	    (entryc & (VM_ENTRY_INTO_SMM | VM_ENTRY_DEACTIVATE_DUAL_MONITOR)))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
	info = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO);
	if (info & VMCS_INTR_VALID) {
		uint32_t type = (info >> 8) & 7, vec = info & 0xff;
		bool pe = (vmcs12_read_field(c, VMCS_GUEST_CR0) & CR0_PE) != 0;
		bool ec, want;

		if (type == 1 ||
		    (type == 7 && (vec != 0 ||
		    ((m[(tru ? 0x48e : 0x482) - 0x480] >> 32) &
		    PROCBASED_MTF) == 0)) ||
		    (type == 2 && vec != 2) || (type == 3 && vec > 31))
			return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		ec = (info & (1U << 11)) != 0;
		want = type == 3 && (pe ||
		    (proc2 & PROCBASED2_UNRESTRICTED_GUEST) == 0) &&
		    (vec == 8 || (vec >= 10 && vec <= 14) || vec == 17 ||
		    vec == 21);
		if (ec != want || (info & 0x7ffff000U) != 0)
			return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		if (ec && (vmcs12_read_field(c, VMCS_ENTRY_EXCEPTION_ERROR) >>
		    16) != 0)
			return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		if (type >= 4 && type <= 6) {
			v = vmcs12_read_field(c, VMCS_ENTRY_INST_LENGTH);
			if (v > 15 || (v == 0 && (misc & (1ULL << 30)) == 0))
				return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		}
	}
	if (!nested_msr_area_ok(c, VMCS_ENTRY_MSR_LOAD,
	    VMCS_ENTRY_MSR_LOAD_COUNT))
		return (VMXERR_ENTRY_INVALID_CONTROL_FIELD);

	/* --- 26.2.2 host state --- */
	if (!nested_fixed_ok(vmcs12_read_field(c, VMCS_HOST_CR0),
	    m[0x486 - 0x480], m[0x487 - 0x480]) ||
	    !nested_fixed_ok(vmcs12_read_field(c, VMCS_HOST_CR4),
	    m[0x488 - 0x480], m[0x489 - 0x480]) ||
	    (vmcs12_read_field(c, VMCS_HOST_CR3) >> cpu_maxphyaddr) != 0 ||
	    !nested_canonical(vmcs12_read_field(c,
	    VMCS_HOST_IA32_SYSENTER_ESP)) ||
	    !nested_canonical(vmcs12_read_field(c,
	    VMCS_HOST_IA32_SYSENTER_EIP)))
		return (VMXERR_ENTRY_INVALID_HOST_STATE);
	if (exitc & VM_EXIT_LOAD_PAT) {
		v = vmcs12_read_field(c, VMCS_HOST_IA32_PAT);
		for (i = 0; i < 8; i++) {
			uint8_t t = (v >> (i * 8)) & 0xff;

			if (t == 2 || t == 3 || t > 7)
				return (VMXERR_ENTRY_INVALID_HOST_STATE);
		}
	}
	hostlm = (exitc & VM_EXIT_HOST_LMA) != 0;
	if (exitc & VM_EXIT_LOAD_EFER) {
		v = vmcs12_read_field(c, VMCS_HOST_IA32_EFER);
		if ((v & ~(EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)) != 0 ||
		    ((v & EFER_LMA) != 0) != hostlm ||
		    ((v & EFER_LME) != 0) != hostlm)
			return (VMXERR_ENTRY_INVALID_HOST_STATE);
	}
	{
		static const uint32_t sel[] = {
			VMCS_HOST_ES_SELECTOR, VMCS_HOST_CS_SELECTOR,
			VMCS_HOST_SS_SELECTOR, VMCS_HOST_DS_SELECTOR,
			VMCS_HOST_FS_SELECTOR, VMCS_HOST_GS_SELECTOR,
			VMCS_HOST_TR_SELECTOR,
		};
		for (i = 0; i < (int)nitems(sel); i++)
			if (vmcs12_read_field(c, sel[i]) & 0x7)	/* RPL, TI */
				return (VMXERR_ENTRY_INVALID_HOST_STATE);
		if (vmcs12_read_field(c, VMCS_HOST_CS_SELECTOR) == 0 ||
		    vmcs12_read_field(c, VMCS_HOST_TR_SELECTOR) == 0 ||
		    (!hostlm && vmcs12_read_field(c, VMCS_HOST_SS_SELECTOR) == 0))
			return (VMXERR_ENTRY_INVALID_HOST_STATE);
	}
	if (!nested_canonical(vmcs12_read_field(c, VMCS_HOST_FS_BASE)) ||
	    !nested_canonical(vmcs12_read_field(c, VMCS_HOST_GS_BASE)) ||
	    !nested_canonical(vmcs12_read_field(c, VMCS_HOST_GDTR_BASE)) ||
	    !nested_canonical(vmcs12_read_field(c, VMCS_HOST_IDTR_BASE)) ||
	    !nested_canonical(vmcs12_read_field(c, VMCS_HOST_TR_BASE)))
		return (VMXERR_ENTRY_INVALID_HOST_STATE);

	/* --- 26.2.4 address-space size --- */
	vm_get_register(vcpu->vcpu, VM_REG_GUEST_EFER, &l1efer);
	if (((l1efer & EFER_LMA) != 0) != hostlm)
		return (VMXERR_ENTRY_INVALID_HOST_STATE);
	if (hostlm) {
		if ((vmcs12_read_field(c, VMCS_HOST_CR4) & CR4_PAE) == 0 ||
		    !nested_canonical(vmcs12_read_field(c, VMCS_HOST_RIP)))
			return (VMXERR_ENTRY_INVALID_HOST_STATE);
	} else {
		if ((entryc & VM_ENTRY_GUEST_LMA) ||
		    (vmcs12_read_field(c, VMCS_HOST_CR4) & CR4_PCIDE) ||
		    (vmcs12_read_field(c, VMCS_HOST_RIP) >> 32) != 0)
			return (VMXERR_ENTRY_INVALID_HOST_STATE);
	}
	return (0);
}

/*
 * PAE without EPT in the VMCS12: the real CPU, at VM entry, reads the 4
 * PDPTEs from CR3's memory and checks their reserved bits (SDM 26.3.1.6).
 * The VMCS02 always uses EPT (L0's), so the CPU would take them from the
 * VMCS's PDPTE fields: they are read here (slow path, BEFORE the VMPTRLD:
 * vm_gpa_hold may sleep) and the composition writes them. Previously the
 * VMCS12's PDPTE fields were copied, which makes no sense in this case
 * (kvm-unit-tests vmx_pae_test, which then hung). Reserved: bits 2:1, 8:5,
 * from MAXPHYADDR to 62, and 63 without EFER.NX.
 */
static void
nested_load_pdptes(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t cr0, cr4, efer, cr3, *p, rsvd;
	void *ck;
	int i;

	n->pdpte_mem = n->pdpte_bad = false;
	cr0 = vmcs12_read_field(c, VMCS_GUEST_CR0);
	cr4 = vmcs12_read_field(c, VMCS_GUEST_CR4);
	if ((vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
	    PROCBASED_SECONDARY_CONTROLS) != 0 &&
	    (vmcs12_proc2(c) &
	    PROCBASED2_ENABLE_EPT) != 0)
		return;				/* with EPT12: from the VMCS12 */
	if ((cr0 & CR0_PG) == 0 || (cr4 & CR4_PAE) == 0 ||
	    (vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_GUEST_LMA) != 0)
		return;				/* not PAE paging */
	efer = vmcs12_read_field(c, VMCS_GUEST_IA32_EFER);
	/*
	 * The hardware checks EFER BEFORE the PDPTEs: with load EFER and an
	 * inconsistent EFER (LMA or LME on for a non-IA-32e L2) the entry fails
	 * with qualification 0, not 2. The PDPTEs are not evaluated here: the
	 * hardware handles it on the VMCS02 (vmx_guest_state_area_test,
	 * 'EFER_LMA/LME ... controls off').
	 */
	if ((vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_LOAD_EFER) &&
	    (efer & (EFER_LMA | EFER_LME)) != 0)
		return;
	cr3 = vmcs12_read_field(c, VMCS_GUEST_CR3) & 0xffffffe0UL;
	rsvd = 0x1e6ULL | (((1ULL << 63) - 1) & ~((1ULL << cpu_maxphyaddr) - 1));
	if ((efer & EFER_NXE) == 0)
		rsvd |= 1ULL << 63;
	p = vm_gpa_hold(vcpu->vcpu, cr3, 4 * sizeof(uint64_t), VM_PROT_READ,
	    &ck);
	if (p == NULL) {
		n->pdpte_bad = true;
		return;
	}
	for (i = 0; i < 4; i++) {
		n->pdpte[i] = p[i];
		if ((p[i] & 1) != 0 && (p[i] & rsvd) != 0)
			n->pdpte_bad = true;
	}
	vm_gpa_release(ck);
	n->pdpte_mem = true;
}

static int
nested_vmlaunch(struct vmx_vcpu *vcpu, bool is_resume)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	struct vmcs *vmcs02;
	struct vm_exit *vmexit = vm_exitinfo(vcpu->vcpu);
	int error;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	c = nested_current_cache(n);
	if (c == NULL) {
		nested_vmfail_invalid(vcpu);
		nested_advance_rip(vcpu);
		return (0);
	}
	/* SDM 26.1: VMLAUNCH/VMRESUME in the shadow of a MOV SS -> VMfail 26,
	 * before the launch state check (vmentry_movss_shadow_test) */
	{
		uint64_t gi = 0;

		vm_get_register(vcpu->vcpu,
		    VMCS_IDENT(VMCS_GUEST_INTERRUPTIBILITY), &gi);
		if (gi & VMCS_INTERRUPTIBILITY_MOVSS_BLOCKING) {
			nested_vmx_result(vcpu, VMXERR_ENTRY_MOV_SS_BLOCKING);
			nested_advance_rip(vcpu);
			return (0);
		}
	}
	/* launch state: VMLAUNCH wants clear, VMRESUME wants launched */
	if (is_resume && !c->launched) {
		nested_vmx_result(vcpu, VMXERR_VMRESUME_NONLAUNCHED_VMCS);
		nested_advance_rip(vcpu);
		return (0);
	}
	if (!is_resume && c->launched) {
		nested_vmx_result(vcpu, VMXERR_VMLAUNCH_NONCLEAR_VMCS);
		nested_advance_rip(vcpu);
		return (0);
	}
	/* SDM checks on the VMCS12's controls and host state (VMfail 7 / 8);
	 * the hardware checks guest state on the VMCS02 */
	if ((error = nested_check_vmentry(vcpu, c)) != 0) {
		nested_vmx_result(vcpu, error);
		nested_advance_rip(vcpu);
		return (0);
	}

	/* L1's I/O and MSR bitmaps: mapped here (slow path, sleeping is
	 * allowed), read by the fast path. Not mappable -> invalid control. */
	if (nested_bitmaps_map(vcpu, c) != 0) {
		nested_vmx_result(vcpu, VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		nested_advance_rip(vcpu);
		return (0);
	}

	/* L1's DR7/DEBUGCTL, read NOW (VMCS01 still vcpu->vmcs; after the
	 * VMCS02's VMPTRLD vm_get_register would unload it): if L1 does not
	 * ask for load debug controls, L2 inherits them (compose). */
	vm_get_register(vcpu->vcpu, VM_REG_GUEST_DR7, &n->l1_dr7);
	vm_get_register(vcpu->vcpu, VMCS_IDENT(VMCS_GUEST_IA32_DEBUGCTL),
	    &n->l1_debugctl);
	/* L1's TSC = host TSC + VMCS01 offset (if used): L2 sees L1's plus
	 * the VMCS12 offset. Read NOW, like DR7. */
	{
		uint64_t p01 = 0, o01 = 0;

		vm_get_register(vcpu->vcpu,
		    VMCS_IDENT(VMCS_PRI_PROC_BASED_CTLS), &p01);
		if (p01 & PROCBASED_TSC_OFFSET)
			vm_get_register(vcpu->vcpu,
			    VMCS_IDENT(VMCS_TSC_OFFSET), &o01);
		n->l1_tsc_offset = o01;
	}

	/* fixed VMCS02 host state (leaves no VMCS current) */
	if ((error = vmx_nested_vmcs02_setup(c)) != 0) {
		nested_vmx_result(vcpu, VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		nested_advance_rip(vcpu);
		return (0);
	}
	vmcs02 = (struct vmcs *)c->vmcs02;

	nested_load_pdptes(vcpu, c);		/* may sleep: before the VMPTRLD */
	vm_get_register(vcpu->vcpu, VM_REG_GUEST_EFER, &n->l1_efer);
	/*
	 * Guest state the hardware CANNOT check on the VMCS02 because the
	 * composition does not copy it: L2's PAT is virtual (guest_msrs), the
	 * VMCS02 never loads it. With load PAT every byte of GUEST_PAT must be
	 * a valid type (SDM 26.3.1.1; vmx_guest_state_area_test).
	 */
	n->gs_bad = false;
	if (vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_LOAD_PAT) {
		uint64_t pat = vmcs12_read_field(c, VMCS_GUEST_IA32_PAT);
		int b;

		for (b = 0; b < 8; b++) {
			uint8_t t = (pat >> (b * 8)) & 0xff;

			if (t == 2 || t == 3 || t > 7)
				n->gs_bad = true;
		}
	}

	/* Host page of L1's virtual-APIC page (TPR shadow in the VMCS02, see
	 * nested_compose_vmcs02): HERE, before the VMPTRLD, because vm_gpa_hold
	 * may sleep. 0 = not RAM or TPR shadow off -> emulation on CR8. */
	nested_apic_pages_release(n);	/* those from the previous entry */
	if (vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
	    PROCBASED_USE_TPR_SHADOW) {
		uint64_t va12 = vmcs12_read_field(c, VMCS_VIRTUAL_APIC);
		void *pg, *ck;

		pg = vm_gpa_hold(vcpu->vcpu, va12 & ~(uint64_t)PAGE_MASK,
		    PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, &ck);
		if (pg != NULL) {
			n->vapic_hpa = DMAP_TO_PHYS((vm_offset_t)pg);
			n->vapic_ck = ck;	/* held: see vmx_nested.h */
		}
	}

	/* Host page of L1's APIC-access page, same rule. The control counts
	 * only if L1 has the secondary group active and it was offered to it
	 * (vmx_msr 0x48B): read here from the VMCS12, not from controls already
	 * merged with L0's. */
	if (nested_l1_wants_apicacc(n, c)) {
		uint64_t aa12 = vmcs12_read_field(c, VMCS_APIC_ACCESS);
		void *pg, *ck;
		bool tpr12 = (vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
		    PROCBASED_USE_TPR_SHADOW) != 0;

		atomic_add_long(&nested_apicacc_l1_wants, 1);
		pg = vm_gpa_hold(vcpu->vcpu, aa12 & ~(uint64_t)PAGE_MASK,
		    PAGE_SIZE, VM_PROT_READ, &ck);
		if (pg != NULL) {
			n->apicacc_hpa = DMAP_TO_PHYS((vm_offset_t)pg);
			n->apicacc_ck = ck;
		}
		/*
		 * No silent fallback: turning the control off
		 * would change what L1 asked for (EPT violation or access completed
		 * instead of exit 44; the TPR no longer virtualized). Without
		 * equivalent handling the VM stops with an explicit diagnosis. This
		 * is a limit of THIS implementation (like KVM_EXIT_INTERNAL_ERROR),
		 * not an Intel rule: the controls are valid, so no invented VMfail.
		 */
		if (n->apicacc_hpa == 0 || (tpr12 && n->vapic_hpa == 0)) {
			bool pag = n->apicacc_hpa == 0;

			atomic_add_long(pag ? &nested_apicacc_stop_page :
			    &nested_apicacc_stop_vapic, 1);
			printf("nested: vcpu%d, L1 asks for 'virtualize APIC "
			    "accesses' but the %s page %#lx is not RAM: VM stopped "
			    "(limit of this implementation)\n", vcpu->vcpuid,
			    pag ? "APIC-access" : "TPR shadow virtual-APIC",
			    (u_long)(pag ? aa12 : vmcs12_read_field(c,
			    VMCS_VIRTUAL_APIC)));
			nested_apic_pages_release(n);
			vm_suspend(vcpu->vmx->vm, VM_SUSPEND_POWEROFF);
			return (0);
		}
	}

	/* Return of the L2 hypercall (L1's RAX) */
	if (n->hcall_nwait != 0)
		nested_hcall_return(vcpu, c);
	/* Shadow EPT: root prepared HERE, where sleeping is allowed. From VMPTRLD
	 * on we are in a critical section (no malloc and no vm_gpa_hold). */
	if (vmcs12_proc2(c) &
	    PROCBASED2_ENABLE_EPT)
		vmx_vept_prepare(vcpu);
	/* Entry, with the injected event and L1's CR2 */
	nested_oprec_note(n, is_resume ? OPR_RESUME : OPR_LAUNCH,
	    (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO),
	    vcpu->ctx.guest_cr2);
	/* diagpf2: #PF injected by L1 (sleeping is allowed here: vm_gpa_hold) */
	if (__predict_false(nested_diag_pfinj != 0))
		nested_diag_pfinj_note(vcpu, c);
	if (__predict_false(nested_diag_pfrec != 0))
		nested_diag_pfrec_entry(vcpu, c);
	/* The emulation is over; from here Mk2 waits for L2's exit */
	n->mk2_ep = false;
	if (n->mk2_ret != 0)
		n->mk2_in_l2 = true;

	VMPTRLD(vmcs02);
	nested_compose_vmcs02(vcpu);
	/* PER-CPU host state + HOST_CR3 (depend on the entry CPU) */
	vmwrite(VMCS_HOST_TR_BASE, vmm_get_host_trbase());
	vmwrite(VMCS_HOST_GDTR_BASE, vmm_get_host_gdtrbase());
	vmwrite(VMCS_HOST_GS_BASE, vmm_get_host_gsbase());
	vmwrite(VMCS_HOST_CR3, rcr3());
	if (n->vpid_track && c->host_cpu1 != curcpu + 1)
		atomic_add_long(&vmcs02_host_write_compose, 1);
	c->host_cpu1 = curcpu + 1;		/* vpid_track */

	/* MANDATORY safety check (only caller) */
	error = nested_vmcs02_check(vcpu);
	if (error != 0) {
		VMCLEAR(vmcs02);
		VMPTRLD(vcpu->vmcs01);		/* L1's VMCS becomes current again */
		nested_vmx_result(vcpu, VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		nested_advance_rip(vcpu);
		return (0);
	}
	/*
	 * The VMCS12's "load on entry" list (after guest state, SDM 26.4).
	 * Previously the MSR lists were zeroed and never applied. An element
	 * that cannot be loaded (e.g. FS_BASE, forbidden) is a failed VM entry:
	 * exit to L1 with reason 34 + bit 31 and qualification = 1-based index.
	 */
	{
		/* invalid PDPTEs: invalid guest state (33), qualification 2,
		 * BEFORE the MSR lists (SDM: state checks come first) */
		bool st = n->gs_bad || n->pdpte_bad;
		uint32_t fail = n->gs_bad ? 0 : n->pdpte_bad ? 2 :
		    nested_msr_list_entry(vcpu, c);
		uint32_t why = st ? EXIT_REASON_INVAL_VMCS :
		    EXIT_REASON_INVAL_MSR;

		if (st || fail != 0) {
			vcpu->vmcs = vmcs02;	/* the reflection uses the current one */
			n->in_l2 = true;
			vmexit->u.vmx.exit_reason = why | 0x80000000;
			n->synth = true;
			n->synth_intr_info = 0;
			n->synth_qual = fail;
			n->slow_reflect = true;
			nested_reflect_to_l1(vcpu, vmexit);
			n->synth = false;
			n->slow_reflect = false;
			n->synth_qual = 0;
			/* slow path: no VMCS left active on the CPU, and
			 * nextrip aligned to L1's host RIP (vm_run had already
			 * computed it from the VMLAUNCH RIP) */
			VMCLEAR(vcpu->vmcs01);
			vm_set_register(vcpu->vcpu, VM_REG_GUEST_RIP, vmexit->rip);
			return (0);
		}
	}

	if (__predict_false(vmx_nested_probe == 1)) {
		/* probe 1: VMCS02 host state against VMCS01, then VMfail (no L2) */
		nested_probe_dump("VMCS02");
		VMCLEAR(vmcs02);
		VMPTRLD(vcpu->vmcs01);
		nested_probe_dump("VMCS01");
		VMCLEAR(vcpu->vmcs01);
		nested_vmx_result(vcpu, VMXERR_ENTRY_INVALID_CONTROL_FIELD);
		nested_advance_rip(vcpu);
		return (0);
	}
	/* VMCS02 EFER after compose + MSR-load list, VMCS02 still loaded
	 *: to see where SCE is lost */
	nested_diag_efer_trace(vcpu, c);
	VMCLEAR(vmcs02);			/* vmx_run will reload it */

	/*
	 * Switch to the VMCS02: vmx_run, after vm_run's goto restart, will do
	 * VMPTRLD(vcpu->vmcs) and enter L2. L2's RIP is in the VMCS02's
	 * GUEST_RIP (copied in compose).
	 */
	vcpu->vmcs = vmcs02;
	/*
	 * The per-CPU host fields (TR/GDTR/GS base) are written only by
	 * vmx_set_pcpu_defaults, and only if lastcpu != curcpu: with the vCPU on
	 * the same CPU the VMCS02 kept bases of 0 -> at the first exit from L2
	 * the host loaded null GDT/TSS/GS -> triple fault, instant machine
	 * reset (kvm-unit-tests F2a). lastcpu is per VMCS: NOCPU forces the
	 * rewrite in the VMCS02 at the next vmx_run.
	 */
	if (!n->vpid_track) {
		if (vcpu->state.lastcpu != NOCPU)	/* do not cover a deferred request */
			vcpu->state.nocpu_why = VMX_NOCPU_NESTED_ENTRY;
		vcpu->state.lastcpu = NOCPU;
	} else if ((vmcs12_proc2(c) & PROCBASED2_ENABLE_VPID) == 0) {
		/*
		 * VMCS12 without VPID: entry and exit invalidate L1's VPID 0
		 * context, which in the emulation are the VPID01 (before L1
		 * runs again) and the VPID02 (before entering L2).
		 */
		if (vcpu->state.lastcpu != NOCPU)
			vcpu->state.nocpu_why = VMX_NOCPU_NESTED_ENTRY;
		vcpu->state.lastcpu = NOCPU;
		nested_vpid02_request(n);
	}
	/*
	 * Identity of L2's virtual TLB context: the
	 * VPID12 if the VMCS12 enables it, 0 otherwise (with VPID enabled the
	 * VPID12 cannot be 0: the entry checks refuse it). An identity different
	 * from the previous one needs a new context; also A -> disabled -> A,
	 * because the stretch without VPID used the same VPID02. The VMCS12
	 * itself does not matter: two VMCS12s with the same VPID12 are, for the
	 * architecture, the same context. The identity is updated here, after
	 * all the entry's software checks; an entry that fails in hardware
	 * finds the INVVPID already executed by vmx_run before entering, so it
	 * does not lose it (the case fixed in KVM in July 2026).
	 */
	{
		uint16_t v12 = (vmcs12_proc2(c) & PROCBASED2_ENABLE_VPID) ?
		    (vmcs12_read_field(c, VMCS_VPID) & 0xffff) : 0;

		if (n->last_vpid12_ok && v12 != n->last_vpid12)
			atomic_add_long(&vpid02_vpid12_change, 1);
		if ((nested_vpid12_flush != 0 || n->vpid_track) &&
		    (!n->last_vpid12_ok || v12 != n->last_vpid12))
			nested_vpid02_request(n);
		n->last_vpid12 = v12;
		n->last_vpid12_ok = true;
	}
	n->in_l2 = true;
	/* launched only if the entry SUCCEEDS (SDM): a failed VM entry leaves
	 * the VMCS clear. It is set now and undone in the reflection if the
	 * first entry fails (n->launching). */
	if (!is_resume)
		n->launching = true;
	c->launched = 1;			/* after VMLAUNCH the VMCS12 is launched */
	/*
	 * vm_run has ALREADY computed nextrip = L1's RIP + the VMLAUNCH length,
	 * before calling this slow path, and vmx_run writes it into the current
	 * VMCS's GUEST_RIP: without this, L2 started from the L1 instruction
	 * after the VMLAUNCH (kvm-unit-tests F2a: "VM-Fail on vmlaunch:
	 * unexpected flags 2", printed BY L2). vm_set_register(RIP) writes into
	 * the VMCS02 (now vcpu->vmcs) and aligns nextrip to L2's entry point.
	 */
	vm_set_register(vcpu->vcpu, VM_REG_GUEST_RIP,
	    vmcs12_read_field(c, VMCS_GUEST_RIP));
	/*
	 * vmx_inject_interrupts clears the STI/MOV-SS blocking if the entry RIP
	 * differs from state.nextrip (the last exit, L1's): at VMLAUNCH/VMRESUME
	 * the RIP ALWAYS changes, and it erased the blocking L1 asked for in the
	 * VMCS12 (kvm-unit-tests vmx_intr_window_test, 'blocking by STI /
	 * MOV-SS'). The reference becomes L2's RIP.
	 */
	vcpu->state.nextrip = vmcs12_read_field(c, VMCS_GUEST_RIP);
	n->l2_exit_rip = ~0UL;		/* no exit from L2 yet */
	/* Load PAT at entry: the vCPU's virtual PAT becomes L2's
	 * (kvm-unit-tests 'control field PAT': L2 reads it back with RDMSR,
	 * which bhyve serves from guest_msrs). */
	if (vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_LOAD_PAT)
		vcpu->guest_msrs[IDX_MSR_PAT] =
		    vmcs12_read_field(c, VMCS_GUEST_IA32_PAT);
	vmexit->inst_length = 0;
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_L2_ENTRIES, 1);
	return (0);
}


/* Standard "host load" segment attributes on exit to L1 (SDM "Loading
 * Host State"): CS code R/A, data RW/A, TR busy TSS. */
#define	NESTED_AR_CODE	0x0000a09b	/* P,S,DPL0,exec/read,accessed,L/D,G */
#define	NESTED_AR_DATA	0x0000c093	/* P,S,DPL0,read/write,accessed,G */
#define	NESTED_AR_TR	0x0000008b	/* P,busy 32/64 TSS */

static void
nested_load_seg(uint32_t sel_enc, uint32_t base_enc, uint32_t lim_enc,
    uint32_t ar_enc, uint16_t sel, uint64_t base, uint32_t lim, uint32_t ar)
{
	vmwrite(sel_enc, sel);
	vmwrite(base_enc, base);
	vmwrite(lim_enc, lim);
	vmwrite(ar_enc, ar);
}

/*
 * L2 -> L1 (reflection). The VMCS02 is current. Saves the exit info
 * and L2's state into the VMCS12 store, then loads the VMCS12's host state
 * into the VMCS01 guest (L1 resumes at its "host RIP"). On return the VMCS01
 * is current, in_l2=0. vmexit->rip = the VMCS12's host RIP.
 * The segment attributes and the "Loading Host State" details follow the
 * SDM from memory: to be validated on hardware (a wrong AR triple-faults L1
 * when it resumes; kut-f2a detects it).
 */
static void
nested_reflect_to_l1(struct vmx_vcpu *vcpu, struct vm_exit *vmexit)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c = nested_current_cache(n);
	struct vmcs *vmcs02 = vcpu->vmcs;
	uint64_t efer, hrip, hrsp, hcr0, hcr3, hcr4;
	uint32_t i;
	/* L2 state to copy back into the VMCS12 so L1 can read it with VMREAD */
	/*
	 * SDM 28.3: on exit ALL guest state is saved. Previously only 11
	 * fields: L1 read back L2's segments, GDTR/IDTR, SYSENTER, LDTR, PDPTEs
	 * as it had written them (kvm-unit-tests vmx_ldtr_test,
	 * vmx_mtf_pdpte_test); Hyper-V uses them to emulate the root partition.
	 * PAT, EFER, DR7 and DEBUGCTL only with their save controls (further
	 * down).
	 */
	static const uint32_t l2state[] = {
		VMCS_GUEST_RIP, VMCS_GUEST_RSP, VMCS_GUEST_RFLAGS,
		VMCS_GUEST_CR0, VMCS_GUEST_CR3, VMCS_GUEST_CR4,
		VMCS_GUEST_ES_SELECTOR, VMCS_GUEST_CS_SELECTOR,
		VMCS_GUEST_SS_SELECTOR, VMCS_GUEST_DS_SELECTOR,
		VMCS_GUEST_FS_SELECTOR, VMCS_GUEST_GS_SELECTOR,
		VMCS_GUEST_LDTR_SELECTOR, VMCS_GUEST_TR_SELECTOR,
		VMCS_GUEST_ES_LIMIT, VMCS_GUEST_CS_LIMIT, VMCS_GUEST_SS_LIMIT,
		VMCS_GUEST_DS_LIMIT, VMCS_GUEST_FS_LIMIT, VMCS_GUEST_GS_LIMIT,
		VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_TR_LIMIT,
		VMCS_GUEST_GDTR_LIMIT, VMCS_GUEST_IDTR_LIMIT,
		VMCS_GUEST_ES_ACCESS_RIGHTS, VMCS_GUEST_CS_ACCESS_RIGHTS,
		VMCS_GUEST_SS_ACCESS_RIGHTS, VMCS_GUEST_DS_ACCESS_RIGHTS,
		VMCS_GUEST_FS_ACCESS_RIGHTS, VMCS_GUEST_GS_ACCESS_RIGHTS,
		VMCS_GUEST_LDTR_ACCESS_RIGHTS, VMCS_GUEST_TR_ACCESS_RIGHTS,
		VMCS_GUEST_ES_BASE, VMCS_GUEST_CS_BASE, VMCS_GUEST_SS_BASE,
		VMCS_GUEST_DS_BASE, VMCS_GUEST_FS_BASE, VMCS_GUEST_GS_BASE,
		VMCS_GUEST_LDTR_BASE, VMCS_GUEST_TR_BASE,
		VMCS_GUEST_GDTR_BASE, VMCS_GUEST_IDTR_BASE,
		VMCS_GUEST_PENDING_DBG_EXCEPTIONS,
		VMCS_GUEST_IA32_SYSENTER_CS, VMCS_GUEST_IA32_SYSENTER_ESP,
		VMCS_GUEST_IA32_SYSENTER_EIP,
		VMCS_GUEST_PDPTE0, VMCS_GUEST_PDPTE1,
		VMCS_GUEST_PDPTE2, VMCS_GUEST_PDPTE3,
		VMCS_GUEST_INTERRUPTIBILITY, VMCS_GUEST_ACTIVITY,
	};

	if (c == NULL)
		return;
	/*
	 * FULL exit reason: vmx_run takes it with vmcs_exit_reason(), which
	 * keeps only bits 15:0 and drops bit 31 (VM entry failed). L1 saw a
	 * failed VMCS02 VM entry (reason 33, CR3 with reserved bits) as a normal
	 * exit and skipped an instruction (kvm-unit-tests vmx_pse_test /
	 * vmx_pae_test). Synthetic or slow-path exits already have the reason
	 * set by whoever generates them.
	 */
	if (!vcpu->nested->synth && !vcpu->nested->slow_reflect)
		vmexit->u.vmx.exit_reason =
		    (uint32_t)vmcs_read(VMCS_EXIT_REASON);
	/*
	 * Failed VM entry on VMLAUNCH: the VMCS12 stays clear (SDM 26.7/26.8).
	 * Previously it stayed launched and every later VMLAUNCH answered
	 * VMfail 4 instead of evaluating the controls (kvm-unit-tests
	 * vmx_controls_test / vmx_host_state_area_test: 1411 + 537 failures,
	 * mostly cascading).
	 */
	/* L2 VMCALL, waiting for its return */
	if (nested_hcall_reg != 0 &&
	    (vmexit->u.vmx.exit_reason & 0xffff) == EXIT_REASON_VMCALL)
		nested_hcall_exit(vcpu, c);
	/* The reflection in the ring (VMCS02 current) */
	if (__predict_false(nested_diag_oprec != 0)) {
		nested_oprec_note(vcpu->nested, OPR_REFL,
		    vmexit->u.vmx.exit_reason, vcpu->nested->synth ?
		    vcpu->nested->synth_qual : vmcs_read(VMCS_EXIT_QUALIFICATION));
		nested_oprec_note(vcpu->nested, OPR_REFL_RIP, 0,
		    vmcs_read(VMCS_GUEST_RIP));
		/* Physical CPU of L2's exit (field 0xc0) */
		nested_oprec_note(vcpu->nested, OPR_REFL_INFO, 0xc0, vcpu->nested->l2x_cpu);
		/* IDT-vectoring valid (delivery interrupted: reinjected vs originated #PF) */
		{
			uint32_t idtv = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_INFO);

			if ((idtv & 0x80000000) != 0)
				nested_oprec_note(vcpu->nested, OPR_REFL_IDTV, idtv,
				    vmcs_read(VMCS_IDT_VECTORING_ERROR));
		}
		/* Who removes or restores pages (hypercall) and at which GPA */
		if ((vmexit->u.vmx.exit_reason & 0xffff) == EXIT_REASON_VMCALL)
			nested_oprec_note(vcpu->nested, OPR_REFL_INFO, 18, vcpu->ctx.guest_rcx);
		else if ((vmexit->u.vmx.exit_reason & 0xffff) == EXIT_REASON_EPT_FAULT)
			nested_oprec_note(vcpu->nested, OPR_REFL_INFO, 48,
			    vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS));
	}
	if ((vmexit->u.vmx.exit_reason & 0x80000000) != 0 &&
	    vcpu->nested->launching)
		c->launched = 0;
	vcpu->nested->launching = false;
	if (__predict_false(vmx_nested_probe == 6)) {
		/* probe 6: trace the exits reflected to L1 (stops nothing) */
		static int traced6;
		if (traced6 < 64) {
			traced6++;
			printf("nested_probe REFLECT#%d reason=%#x qual=%#lx "
			    "l2rip=%#lx l2cr3=%#lx synth=%d slow=%d\n", traced6,
			    vmexit->u.vmx.exit_reason,
			    (u_long)(vcpu->nested->synth ? vcpu->nested->synth_qual :
			    vmcs_read(VMCS_EXIT_QUALIFICATION)),
			    (u_long)vmcs_read(VMCS_GUEST_RIP),
			    (u_long)vmcs_read(VMCS_GUEST_CR3),
			    vcpu->nested->synth, vcpu->nested->slow_reflect);
		}
	}
	/* 1-2. exit info + L2 state -> VMCS12 store */
	vmcs12_write_field(c, VMCS_EXIT_REASON,
	    vmexit->u.vmx.exit_reason);
	if (vcpu->nested->synth) {
		/* synthetic exit: no hardware data */
		vmcs12_write_field(c, VMCS_EXIT_QUALIFICATION,
		    vcpu->nested->synth_qual);
		vmcs12_write_field(c, VMCS_EXIT_INTR_INFO,
		    vcpu->nested->synth_intr_info);
		vmcs12_write_field(c, VMCS_EXIT_INTR_ERRCODE, 0);
		vmcs12_write_field(c, VMCS_EXIT_INSTRUCTION_LENGTH, 0);
		vmcs12_write_field(c, VMCS_EXIT_INSTRUCTION_INFO, 0);
	} else {
		vmcs12_write_field(c, VMCS_EXIT_QUALIFICATION,
		    vmcs_read(VMCS_EXIT_QUALIFICATION));
		vmcs12_write_field(c, VMCS_EXIT_INTR_INFO,
		    vmcs_read(VMCS_EXIT_INTR_INFO));
		vmcs12_write_field(c, VMCS_EXIT_INTR_ERRCODE,
		    vmcs_read(VMCS_EXIT_INTR_ERRCODE));
		vmcs12_write_field(c, VMCS_EXIT_INSTRUCTION_LENGTH,
		    vmcs_read(VMCS_EXIT_INSTRUCTION_LENGTH));
		vmcs12_write_field(c, VMCS_EXIT_INSTRUCTION_INFO,
		    vmcs_read(VMCS_EXIT_INSTRUCTION_INFO));
		/* EPT violation/misconfig: the GPA (and linear address) L1 must
		 * know to handle it. */
		vmcs12_write_field(c, VMCS_GUEST_PHYSICAL_ADDRESS,
		    vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS));
		vmcs12_write_field(c, VMCS_GUEST_LINEAR_ADDRESS,
		    vmcs_read(VMCS_GUEST_LINEAR_ADDRESS));
	}
	/*
	 * SDM: every VM exit clears the valid bit of the VM-entry
	 * interruption-information. Without this, every later VMRESUME
	 * reinjected the event into L2 (kvm-unit-tests 'Inject an event to a
	 * halted guest': #GP in L2 at rip 0xa). The IDT-vectoring info tells
	 * L1 whether the exit interrupted the delivery of an event.
	 */
	vmcs12_write_field(c, VMCS_ENTRY_INTR_INFO,
	    vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO) & ~VMCS_INTR_VALID);
	/*
	 * Event for L2 NOT yet delivered (like KVM's vmcs12_save_pending_event):
	 * it goes to L1 in the IDT-vectoring info, and L1 reinjects it at the
	 * next VMRESUME. Two places where it can be:
	 *  - vcpu->exitintinfo / pending exception: an L2 exit handled in L0
	 *    during delivery (vmx_exit_save_idtvec, b4a46ea; e.g. a shadow EPT
	 *    fault on the root's stack while it receives the clock) or an
	 *    exception L0 decided for L2;
	 *  - the VMCS02's VM-entry interruption info, composed from the VMCS12
	 *    at VMRESUME and not yet entered (synthetic exit before the entry).
	 * Previously the synthetic exit wrote IDT-vectoring 0: the root lost the
	 * event (the clock -> SYNTHETIC/CLOCK_WATCHDOG_TIMEOUT) and the one in
	 * exitintinfo was later injected into HYPER-V by vmx_inject_interrupts,
	 * i.e. into the wrong context. The same for the EPT violation reflected
	 * from the slow path: the hardware IDT-vectoring reached L1, but the
	 * copy in exitintinfo stayed and ended up in L1 as well.
	 */
	{
		uint64_t pend = 0, idt, idterr, ilen;
		uint32_t ent = vmcs_read(VMCS_ENTRY_INTR_INFO);
		bool have = vm_entry_intinfo(vcpu->vcpu, &pend) != 0;

		ilen = 0;
		if (!vcpu->nested->synth) {
			idt = vmcs_read(VMCS_IDT_VECTORING_INFO);
			idterr = vmcs_read(VMCS_IDT_VECTORING_ERROR);
			if ((idt & VMCS_IDT_VEC_VALID) == 0 && have) {
				idt = (uint32_t)pend;
				idterr = pend >> 32;
			}
		} else if (have) {
			idt = (uint32_t)pend;
			idterr = pend >> 32;
			ilen = vmcs_read(VMCS_EXIT_INSTRUCTION_LENGTH);
		} else if (ent & VMCS_INTR_VALID) {
			idt = ent;
			idterr = vmcs_read(VMCS_ENTRY_EXCEPTION_ERROR);
			ilen = vmcs_read(VMCS_ENTRY_INST_LENGTH);
		} else
			idt = idterr = 0;
		idt &= ~(1UL << 12);		/* undefined bit */
		if ((idt & VMCS_IDT_VEC_ERRCODE_VALID) == 0)
			idterr = 0;
		/* software event (int n, #BP/#OF, ICEBP): the length is needed */
		if (vcpu->nested->synth && (idt & VMCS_IDT_VEC_VALID) != 0) {
			uint32_t t = idt & VMCS_INTR_T_MASK;

			if (t == VMCS_INTR_T_SWINTR || t == VMCS_INTR_T_PRIV_SWEXCEPTION ||
			    t == VMCS_INTR_T_SWEXCEPTION)
				vmcs12_write_field(c, VMCS_EXIT_INSTRUCTION_LENGTH,
				    ilen);
		}
		if (__predict_false((idt & VMCS_IDT_VEC_VALID) != 0 &&
		    vcpu->nested->synth))
			SDT_PROBE2(vmm, vmx, nested, synth_exit, vcpu, (int)idt);
		vmcs12_write_field(c, VMCS_IDT_VECTORING_INFO, idt);
		vmcs12_write_field(c, VMCS_IDT_VECTORING_ERROR, idterr);
		/* the VMCS02 must not reinject it by itself at a future entry */
		if (ent & VMCS_INTR_VALID)
			vmcs_write(VMCS_ENTRY_INTR_INFO, 0);
	}
	for (i = 0; i < nitems(l2state); i++)
		vmcs12_write_field(c, l2state[i], vmcs_read(l2state[i]));
	/*
	 * PAT: bhyve virtualizes it in guest_msrs[IDX_MSR_PAT] (the hardware
	 * PAT stays the host's, for L1 as for L2): it is "the vCPU's current
	 * PAT". Save PAT copies the one L2 has in use.
	 */
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_SAVE_PAT)
		vmcs12_write_field(c, VMCS_GUEST_IA32_PAT,
		    vcpu->guest_msrs[IDX_MSR_PAT]);
	/*
	 * Save EFER (SDM 28.3): the VMCS12 field is updated
	 * ONLY if L1 asks for it, as KVM does. It used to be copied always, and
	 * an L1 without save EFER found the value it had written overwritten
	 * (kvm-unit-tests EFER save matrix, SAVE=0). The VMCS02 always has
	 * VM_EXIT_SAVE_EFER (L0's controls): L2's value here is correct in any
	 * case.
	 */
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_SAVE_EFER)
		vmcs12_write_field(c, VMCS_GUEST_IA32_EFER,
		    vmcs_read(VMCS_GUEST_IA32_EFER));
	/* Save preemption timer: the remainder (saved from the VMCS02) to L1. */
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_SAVE_PREEMPTION_TIMER)
		vmcs12_write_field(c, VMCS_PREEMPTION_TIMER_VALUE,
		    vmcs_read(VMCS_PREEMPTION_TIMER_VALUE));
	/* Save debug controls: L2's DR7/DEBUGCTL into the VMCS12, only if asked. */
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_SAVE_DEBUG_CONTROLS) {
		vmcs12_write_field(c, VMCS_GUEST_DR7,
		    vmcs_read(VMCS_GUEST_DR7));
		vmcs12_write_field(c, VMCS_GUEST_IA32_DEBUGCTL,
		    vmcs_read(VMCS_GUEST_IA32_DEBUGCTL));
	}
	/* [v2] IA-32e mode guest in the VMCS12 entry controls = L2's EFER.LMA */
	efer = vmcs_read(VMCS_GUEST_IA32_EFER);
	/*
	 * This write was announced by the [v2] comment ever since
	 * T2.5 (b2cf06a81e80) but was not there. On exit the processor updates
	 * the "IA-32e mode guest" entry control with the guest's IA32_EFER.LMA;
	 * the hardware does it on the VMCS02, here it is copied into the VMCS12,
	 * like KVM in prepare_vmcs12 (from the VMCS02 control). Without it, an
	 * L1 that lets L2 write CR0.PG (bhyve with unrestricted guest: CR0_MASK
	 * without PG; the UEFI firmware enters 64-bit mode by itself) found
	 * EFER.LMA=1 (save EFER) but the control at 0, and at VMRESUME the
	 * hardware refused the entry: "VM-entry failure due to invalid guest
	 * state" (33), probe 10. Not on a failed VM entry: guest state was not
	 * saved (SDM 27.8).
	 */
	if ((vmexit->u.vmx.exit_reason & 0x80000000) == 0) {
		uint32_t e12 = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_CTLS);

		if (vmcs_read(VMCS_ENTRY_CTLS) & VM_ENTRY_GUEST_LMA)
			e12 |= VM_ENTRY_GUEST_LMA;
		else
			e12 &= ~VM_ENTRY_GUEST_LMA;
		vmcs12_write_field(c, VMCS_ENTRY_CTLS, e12);
	}

	/* 3. if the VMCS12 does not use VPID, flush the VPID02; with the
	 * VMCS02 without VPID (vpid02_off) the hardware already does it on exit */
	if ((vmcs12_proc2(c) &
	    PROCBASED2_ENABLE_VPID) == 0 && !n->vpid02_off) {
		struct invvpid_desc d;
		bzero(&d, sizeof(d));
		d.vpid = n->vpid2;
		invvpid(INVVPID_TYPE_SINGLE_CONTEXT, d);
		atomic_add_long(&vpid02_invvpid_novpid12, 1);
		if (!n->in_run)
			atomic_add_long(&vpid02_invvpid_novpid12_slow, 1);
	}
	/* "Store on exit" list: L2's MSRs, with the VMCS02 still current
	 * (EFER, SYSENTER...). Not on a failed VM entry (SDM 27.8). */
	if ((vmexit->u.vmx.exit_reason & 0x80000000) == 0)
		nested_msr_list_exit(vcpu, c, true);

	/* 4. switch to VMCS01 */
	VMCLEAR(vmcs02);
	VMPTRLD(vcpu->vmcs01);
	vcpu->vmcs = vcpu->vmcs01;
	if (n->vpid_track) {
		/*
		 * VMCS01 host fields for THIS CPU, recorded. The VPID01: inside
		 * vmx_run it is aligned here (same CPU and same critical section
		 * as the next entry into L1); from the slow path the next vmx_run
		 * decides, on the real CPU.
		 */
		vmcs_write(VMCS_HOST_TR_BASE, vmm_get_host_trbase());
		vmcs_write(VMCS_HOST_GDTR_BASE, vmm_get_host_gdtrbase());
		vmcs_write(VMCS_HOST_GS_BASE, vmm_get_host_gsbase());
		n->vmcs01_host_cpu1 = curcpu + 1;
		if (n->in_run)
			vmx_vpid01_resume(vcpu);
	} else {
	/* The VMCS01 restarts on THIS CPU, but the vCPU may have migrated
	 * while it was in L2 (the rewrite went into the VMCS02): the per-CPU
	 * host fields are rewritten here, now that the VMCS01 is current. */
	vmcs_write(VMCS_HOST_TR_BASE, vmm_get_host_trbase());
	vmcs_write(VMCS_HOST_GDTR_BASE, vmm_get_host_gdtrbase());
	vmcs_write(VMCS_HOST_GS_BASE, vmm_get_host_gsbase());
	/*
	 * reflection from the
	 *
	 * slow path (nested_ept_slow: all the reflected 48s) wrote lastcpu =
	 * curcpu. If the thread is not on the CPU of the entry into L2, the
	 * VPID01 has never been invalidated here: the next vmx_run found
	 * lastcpu == curcpu and L1 restarted with the translations left on this
	 * CPU before it ran elsewhere (Hyper-V's false #PF at lapic_et_start,
	 * L2 panic). Rule: outside vmx_set_pcpu_defaults only NOCPU is written
	 * to lastcpu. From the slow path NOCPU is left: the next vmx_run, on the
	 * real CPU, rewrites the host fields and invalidates the VPID01. Inside
	 * vmx_run the CPU is the one of the entry into L2 and lastcpu is
	 * already aligned: it is not touched.
	 */
	if (n->in_run) {
		if (__predict_false(vcpu->state.lastcpu != curcpu &&
		    vcpu->state.lastcpu != NOCPU)) {
			atomic_add_long(&vpid01_inrun_lastcpu_other, 1);
			if (atomic_cmpset_int(&vpid01_inrun_warned, 0, 1))
				printf("vmm nested: reflection in vmx_run with "
				    "lastcpu %d su cpu %d (vcpu %d)\n",
				    vcpu->state.lastcpu, curcpu, vcpu->vcpuid);
		}
	} else {
		if (vcpu->state.lastcpu != curcpu) {
			atomic_add_long(&vpid01_slowpath_claim, 1);	/* audit VPID, D3 */
			nested_oprec_note(n, OPR_RECLAIM,
			    (uint32_t)vcpu->state.lastcpu, curcpu);
		}
		if (__predict_false(nested_diag_d3_break))
			vcpu->state.lastcpu = curcpu;	/* test: bug D3 */
		else {
			if (vcpu->state.lastcpu != NOCPU)	/* do not cover a deferred request */
				vcpu->state.nocpu_why = VMX_NOCPU_SLOW_REFLECT;
			vcpu->state.lastcpu = NOCPU;
		}
	}
	}

	/* 6. Loading Host State: VMCS12 host -> VMCS01 guest */
	hcr0 = (vmcs12_read_field(c, VMCS_HOST_CR0) | cr0_ones_mask) &
	    ~cr0_zeros_mask;
	hcr4 = (vmcs12_read_field(c, VMCS_HOST_CR4) | cr4_ones_mask) &
	    ~cr4_zeros_mask;
	hcr3 = vmcs12_read_field(c, VMCS_HOST_CR3);
	hrip = vmcs12_read_field(c, VMCS_HOST_RIP);
	hrsp = vmcs12_read_field(c, VMCS_HOST_RSP);
	vmwrite(VMCS_GUEST_CR0, hcr0);
	vmwrite(VMCS_GUEST_CR3, hcr3);
	vmwrite(VMCS_GUEST_CR4, hcr4);
	vmwrite(VMCS_GUEST_RIP, hrip);
	vmwrite(VMCS_GUEST_RSP, hrsp);
	vmwrite(VMCS_GUEST_RFLAGS, 0x2);		/* bit 1 fixed */
	vmwrite(VMCS_GUEST_DR7, 0x400);
	vmwrite(VMCS_GUEST_IA32_DEBUGCTL, 0);
	vmwrite(VMCS_GUEST_INTERRUPTIBILITY, 0);
	vmwrite(VMCS_GUEST_ACTIVITY, 0);		/* active */
	vmwrite(VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);
	/* SYSENTER */
	vmwrite(VMCS_GUEST_IA32_SYSENTER_CS,
	    vmcs12_read_field(c, VMCS_HOST_IA32_SYSENTER_CS));
	vmwrite(VMCS_GUEST_IA32_SYSENTER_ESP,
	    vmcs12_read_field(c, VMCS_HOST_IA32_SYSENTER_ESP));
	vmwrite(VMCS_GUEST_IA32_SYSENTER_EIP,
	    vmcs12_read_field(c, VMCS_HOST_IA32_SYSENTER_EIP));
	/*
	 * EFER (SDM 28.5.1): HOST_EFER only with "load IA32_EFER"; otherwise
	 * L1's stays (still in the VMCS01) with LMA = LME = host address-space
	 * size. HOST_EFER used to be loaded always: with test values without
	 * load EFER, L1 restarted with an inconsistent EFER, the VMCS01 VM
	 * entry failed (reason 33) and QEMU retried forever (kvm-unit-tests
	 * vmx_host_state_area_test, 470 MB of serial output). The VMCS01's
	 * "IA-32e mode guest" control must match EFER.LMA.
	 */
	{
		bool lm = (vmcs12_read_field(c, VMCS_EXIT_CTLS) &
		    VM_EXIT_HOST_LMA) != 0;
		uint32_t ent01;

		if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_LOAD_EFER)
			efer = vmcs12_read_field(c, VMCS_HOST_IA32_EFER);
		else {
			efer = vmcs_read(VMCS_GUEST_IA32_EFER);
			efer &= ~(EFER_LMA | EFER_LME);
			if (lm)
				efer |= EFER_LMA | EFER_LME;
		}
		vmwrite(VMCS_GUEST_IA32_EFER, efer);
		ent01 = (uint32_t)vmcs_read(VMCS_ENTRY_CTLS);
		if (lm)
			ent01 |= VM_ENTRY_GUEST_LMA;
		else
			ent01 &= ~VM_ENTRY_GUEST_LMA;
		vmwrite(VMCS_ENTRY_CTLS, ent01);
	}
	/* SDM "Loading Host State": on exit DR7 = 0x400, DEBUGCTL = 0. */
	vmwrite(VMCS_GUEST_DR7, 0x400);
	vmwrite(VMCS_GUEST_IA32_DEBUGCTL, 0);
	/* Load PAT on exit: L1's virtual PAT becomes HOST_PAT. */
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_LOAD_PAT)
		vcpu->guest_msrs[IDX_MSR_PAT] =
		    vmcs12_read_field(c, VMCS_HOST_IA32_PAT);
	/* host segments: selectors from the VMCS12, standard bases/limits/attributes */
	nested_load_seg(VMCS_GUEST_CS_SELECTOR, VMCS_GUEST_CS_BASE,
	    VMCS_GUEST_CS_LIMIT, VMCS_GUEST_CS_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_CS_SELECTOR), 0, 0xfffff,
	    NESTED_AR_CODE);
	nested_load_seg(VMCS_GUEST_SS_SELECTOR, VMCS_GUEST_SS_BASE,
	    VMCS_GUEST_SS_LIMIT, VMCS_GUEST_SS_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_SS_SELECTOR), 0, 0xfffff,
	    NESTED_AR_DATA);
	nested_load_seg(VMCS_GUEST_DS_SELECTOR, VMCS_GUEST_DS_BASE,
	    VMCS_GUEST_DS_LIMIT, VMCS_GUEST_DS_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_DS_SELECTOR), 0, 0xfffff,
	    NESTED_AR_DATA);
	nested_load_seg(VMCS_GUEST_ES_SELECTOR, VMCS_GUEST_ES_BASE,
	    VMCS_GUEST_ES_LIMIT, VMCS_GUEST_ES_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_ES_SELECTOR), 0, 0xfffff,
	    NESTED_AR_DATA);
	nested_load_seg(VMCS_GUEST_FS_SELECTOR, VMCS_GUEST_FS_BASE,
	    VMCS_GUEST_FS_LIMIT, VMCS_GUEST_FS_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_FS_SELECTOR),
	    vmcs12_read_field(c, VMCS_HOST_FS_BASE), 0xfffff, NESTED_AR_DATA);
	nested_load_seg(VMCS_GUEST_GS_SELECTOR, VMCS_GUEST_GS_BASE,
	    VMCS_GUEST_GS_LIMIT, VMCS_GUEST_GS_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_GS_SELECTOR),
	    vmcs12_read_field(c, VMCS_HOST_GS_BASE), 0xfffff, NESTED_AR_DATA);
	nested_load_seg(VMCS_GUEST_TR_SELECTOR, VMCS_GUEST_TR_BASE,
	    VMCS_GUEST_TR_LIMIT, VMCS_GUEST_TR_ACCESS_RIGHTS,
	    vmcs12_read_field(c, VMCS_HOST_TR_SELECTOR),
	    vmcs12_read_field(c, VMCS_HOST_TR_BASE), 0x67, NESTED_AR_TR);
	/* SDM 28.5.2: on exit LDTR = 0, unusable (it used to stay L2's:
	 * kvm-unit-tests vmx_ldtr_test) */
	nested_load_seg(VMCS_GUEST_LDTR_SELECTOR, VMCS_GUEST_LDTR_BASE,
	    VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_LDTR_ACCESS_RIGHTS, 0, 0, 0,
	    0x10000);
	vmwrite(VMCS_GUEST_GDTR_BASE, vmcs12_read_field(c, VMCS_HOST_GDTR_BASE));
	vmwrite(VMCS_GUEST_GDTR_LIMIT, 0xffff);
	vmwrite(VMCS_GUEST_IDTR_BASE, vmcs12_read_field(c, VMCS_HOST_IDTR_BASE));
	vmwrite(VMCS_GUEST_IDTR_LIMIT, 0xffff);
	vmwrite(VMCS_GUEST_FS_BASE, vmcs12_read_field(c, VMCS_HOST_FS_BASE));
	vmwrite(VMCS_GUEST_GS_BASE, vmcs12_read_field(c, VMCS_HOST_GS_BASE));

	/* L1's TSC changed by an entry list: into the VMCS01 now */
	if (n->l1_tsc_dirty) {
		vmx_set_tsc_offset(vcpu, n->l1_tsc_offset);
		n->l1_tsc_dirty = false;
	}
	/* "Load on exit" list: L1's MSRs, after host state (SDM). */
	n->msr_phase = 2;
	nested_msr_list_exit(vcpu, c, false);
	n->msr_phase = 0;
	/* On return to L1 the VMCS01 must have L1's offset */
	if (nested_tsc_offset_check)
		nested_tsc_offset_verify(vcpu, n->l1_tsc_offset, "on return to L1");

	n->in_l2 = false;
	n->emu_viol = false;		/* an emulator violation not yet
					 * delivered lapses with L2 */
	vmexit->rip = hrip;
	vmexit->inst_length = 0;
	vm_exit_intinfo(vcpu->vcpu, 0);
	if (__predict_false(vmx_nested_probe == 3)) {
		/* probe 3: reflection complete, VMCS01 ready for L1 */
		nested_probe_dump("REFLECT-VMCS01");
		vm_suspend(vcpu->vmx->vm, VM_SUSPEND_POWEROFF);
	}
	/* shadow VMCS: new exit and L2 state in the VMCS12, all to copy again
	 * (the RW fields were recovered at VMLAUNCH/VMRESUME: nothing lost) */
	shvmcs_mark(n, c, ~0U);
	SDT_PROBE1(vmm, vmx, nested, reflect, vcpu);
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_REFLECTIONS, 1);
}

/*
 * L1 events while the vCPU is in L2 (like KVM's vmx_check_nested_events).
 * Called by vmx_run BEFORE every entry into L2, with the VMCS02 current. If
 * L1 has a pending interrupt and its VMCS12 asks for exits on external
 * interrupts, the real hardware would exit to L1 with reason
 * EXTERNAL_INTERRUPT, whatever L2's IF is: a SYNTHETIC exit is made.
 * Previously the interrupt was injected into L2 (kvm-unit-tests
 * 'interrupt': "intercepted interrupt while running guest", then an
 * unrequested exit reason 7). With "acknowledge interrupt on exit" the
 * vector is accepted by the APIC and goes into the exit info; without it,
 * it stays pending and L1 takes it when it re-enables interrupts.
 * Returns true if the exit was made: vmx_run must exit
 * (VM_EXITCODE_NESTED + restart_only, as after a reflection).
 */
/*
 * TSC_OFFSET invariant, counted.
 *   at every entry into L2 (VMCS02 current): effective offset == l1_tsc_offset + VMCS12 offset (if on);
 *   at every return to L1 (VMCS01 current, after the deferred update): effective offset == l1_tsc_offset.
 * Effective = TSC_OFFSET if the TSC offsetting control is on, otherwise 0. The first eight violations are printed.
 */
static int nested_tsc_offset_check = 1;
SYSCTL_INT(_hw_vmm_vmx, OID_AUTO, tsc_offset_check, CTLFLAG_RWTUN, &nested_tsc_offset_check, 0,
    "nested: check at every entry into L2 and return to L1 that TSC_OFFSET is the expected one");
NESTED_CTR(tsc_offset_viol, "nested: entries/returns with TSC_OFFSET different from the expected one (must be 0)");
static u_int nested_tsc_offset_prints;

static void
nested_tsc_offset_verify(struct vmx_vcpu *vcpu, uint64_t want, const char *dove)
{
	uint64_t eff = (vmcs_read(VMCS_PRI_PROC_BASED_CTLS) & PROCBASED_TSC_OFFSET) ?
	    vmcs_read(VMCS_TSC_OFFSET) : 0;

	if (eff == want)
		return;
	atomic_add_long(&tsc_offset_viol, 1);
	if (atomic_fetchadd_int(&nested_tsc_offset_prints, 1) < 8)
		printf("nested: vcpu%d TSC_OFFSET %s effective %#lx expected %#lx (l1_tsc_offset %#lx)\n",
		    vcpu->vcpuid, dove, (u_long)eff, (u_long)want, (u_long)vcpu->nested->l1_tsc_offset);
}

/* Right before an entry into L2 (vmx_run, VMCS02 current). */
void
vmx_nested_tsc_check(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint64_t want;

	if (!nested_tsc_offset_check || n == NULL || !n->in_l2 ||
	    (c = nested_current_cache(n)) == NULL)
		return;
	want = n->l1_tsc_offset;
	if (vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) & PROCBASED_TSC_OFFSET)
		want += vmcs12_read_field(c, VMCS_TSC_OFFSET);
	nested_tsc_offset_verify(vcpu, want, "at entry into L2");
}

/*
 * Before every entry into L2 (vmx_run, interrupts off, VMCS02 current):
 * remainder of L1's preemption timer = absolute deadline - now.
 */
void
nested_preempt_refresh(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint64_t now = rdtsc(), rem = 0;

	if (!n->preempt_on)
		return;
	if (n->preempt_deadline > now)
		rem = (n->preempt_deadline - now) >> n->preempt_rate;
	if (rem > 0xffffffffULL)
		rem = 0xffffffffULL;
	vmwrite(VMCS_PREEMPTION_TIMER_VALUE, rem);
}

/*
 * Immediate exit (like KVM's request_immediate_exit).
 * When nested_check_events DEFERS an L1 interrupt because L2 has an event
 * to deliver, without anything else the interrupt waited for L2's next
 * natural exit: under compute load up to seconds (phase A: 3.98 M
 * deferrals, tail up to 4 s). Now L0 turns on the VMX preemption timer at 0
 * in the VMCS02: SDM 22.6.4, the exit happens after delivery of the
 * injected event and before L2's first instruction. If delivery is
 * interrupted (EPT violation on the shadow) the exit has that reason and
 * the event ends up in exitintinfo: the type 2 deferral protects it as
 * before (22dc5d5).
 *
 * The timer is an L0 resource: it is armed only if L1 does NOT use its own
 * (preempt_on); otherwise the two deadlines would need multiplexing, which
 * is not done: the case is counted (with Windows 11 + Hyper-V: never,
 * measured). The bit is removed at the next call (before the following
 * entry), and exit 52 with L0's bit is never reflected to L1
 * (nested_l2_exit).
 */
static void
nested_immexit_arm(struct vmx_vcpu *vcpu, int kind)
{
	struct vmx_nested *n = vcpu->nested;

	if (!n->imm_ok) {
		atomic_add_long(&nested_immexit_noarm_noimm, 1);
		SDT_PROBE3(vmm, vmx, nested, immexit, vcpu->vcpuid, 4, kind);
		return;
	}
	if (n->preempt_on) {
		atomic_add_long(&nested_immexit_noarm_l1timer, 1);
		vmm_stat_incr(vcpu->vcpu, VMX_NESTED_IMMEXIT_L1TIMER, 1);
		SDT_PROBE3(vmm, vmx, nested, immexit, vcpu->vcpuid, 3, kind);
		return;
	}
	vmwrite(VMCS_PIN_BASED_CTLS, vmcs_read(VMCS_PIN_BASED_CTLS) |
	    PINBASED_PREMPTION_TIMER);
	vmwrite(VMCS_PREEMPTION_TIMER_VALUE, 0);
	n->imm_armed = true;
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_IMMEXIT_ARMED, 1);
	SDT_PROBE3(vmm, vmx, nested, immexit, vcpu->vcpuid, 1, kind);
}

/* Remove L0's timer from the current VMCS02 (L1 does not use it: armed
 * only with preempt_on false). */
static void
nested_immexit_disarm(struct vmx_vcpu *vcpu)
{
	vmwrite(VMCS_PIN_BASED_CTLS, vmcs_read(VMCS_PIN_BASED_CTLS) &
	    ~PINBASED_PREMPTION_TIMER);
	vcpu->nested->imm_armed = false;
}

bool
nested_check_events(struct vmx_vcpu *vcpu, struct vm_exit *vmexit,
    uint64_t rip)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c = nested_current_cache(n);
	struct vlapic *vl = vm_lapic(vcpu->vcpu);
	int vec;

	if (c == NULL || !n->in_l2)
		return (false);
	/* L0's timer is for ONE entry: it is re-armed if still needed */
	if (n->imm_armed)
		nested_immexit_disarm(vcpu);
	/*
	 * Pending MTF (SDM 26.5.2 / like KVM's nested_vmx_mtf_pending): if L0
	 * completed an L2 instruction on its own (emulated I/O, MSR, CPUID: the
	 * RIP has advanced since the last exit) and L1 has the monitor trap
	 * flag, the hardware did not see the instruction and will not generate
	 * the trap: synthetic MTF exit to L1 (kvm-unit-tests vmx_mtf_test, 'MTF
	 * VM-exit after OUT'). Before interrupts.
	 */
	if (n->l2_exit_rip != ~0UL && rip != n->l2_exit_rip &&
	    (vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) & PROCBASED_MTF)) {
		n->l2_exit_rip = ~0UL;
		n->synth_intr_info = 0;
		n->synth_qual = 0;
		vmexit->u.vmx.exit_reason = EXIT_REASON_MTF;
		n->synth = true;
		nested_reflect_to_l1(vcpu, vmexit);
		n->synth = false;
		/*
		 * With RFLAGS.TF in L2 the single-step trap also coincides with
		 * the MTF: the MTF exit wins and the #DB stays pending (BS, bit
		 * 14), as on the real CPU (vmx_mtf_test, 'pending debug
		 * exceptions field after MTF VM-exit').
		 */
		if (vmcs12_read_field(c, VMCS_GUEST_RFLAGS) & PSL_T)
			vmcs12_write_field(c, VMCS_GUEST_PENDING_DBG_EXCEPTIONS,
			    vmcs12_read_field(c,
			    VMCS_GUEST_PENDING_DBG_EXCEPTIONS) | (1UL << 14));
		n->restart_only = true;
		vmexit->exitcode = VM_EXITCODE_NESTED;
		return (true);
	}
	{
		uint64_t pin12 = vmcs12_read_field(c, VMCS_PIN_BASED_CTLS);
		int pend;

		vec = -1;
		pend = vlapic_pending_intr(vl, &vec) ? 1 : 0;
		SDT_PROBE4(vmm, vmx, nested, chkev, vcpu, pin12, pend, vec);
		if ((pin12 & PINBASED_EXTINT_EXITING) == 0 || !pend)
			return (false);
	}

	/*
	 * DEFERRAL (like KVM's nested_run_pending): if the VMCS02 still has an
	 * event to deliver to L2 (ENTRY_INTR_INFO valid: the injection composed
	 * from the VMCS12 at VMRESUME, not yet entered) the L1 interrupt is NOT
	 * reflected now. On the real CPU L1 does not preempt L2 between the VM
	 * entry and the delivery of the injected event: false is returned, the
	 * VMRESUME delivers the event (vmx_inject_interrupts injects nothing
	 * else, same condition in vmx.c), and the L1 interrupt -- which stays
	 * pending in the vlapic -- is reflected at the next natural exit.
	 * Previously the immediate reflection skipped over the clock IPI (0xd2)
	 * that Hyper-V injected into the root's VP1: without EOI ->
	 * CLOCK_WATCHDOG on processor 1. NB: ONLY ENTRY_INTR_INFO is checked,
	 * not vm_get_intinfo: the latter (exitintinfo) is consumed by
	 * vmx_inject_interrupts, and deferring while leaving it pending created
	 * the double injection -> hard host reset (beeabe4, reverted in fec9211).
	 */
	if ((vmcs_read(VMCS_ENTRY_INTR_INFO) & VMCS_INTR_VALID) != 0) {
		SDT_PROBE4(vmm, vmx, nested, defer, vcpu->vcpuid, 1,
		    vmcs_read(VMCS_ENTRY_INTR_INFO), vec);
		nested_immexit_arm(vcpu, 1);
		return (false);
	}
	/*
	 * Same deferral when L2's event is in exitintinfo: its delivery was
	 * interrupted by an EPT violation on the shadow EPT (a third of
	 * Hyper-V's ticks follow this path), the VM exit cleared the
	 * ENTRY_INTR_INFO valid bit and L0 must reinject it. Without this, the
	 * synthetic exit returned it to L1 in the IDT-vectoring info and
	 * Hyper-V no longer reinjected it: 2 runs out of 6 after e8efe28, with
	 * synth_exit idt=0x800000d1 and no deferral.
	 *
	 * Only info1 (exitintinfo), not the pending exception: with in_l2 it is
	 * necessarily an L2 event, because vmx_exit_save_idtvec saves it in the
	 * nested branches and every reflection to L1 consumes it
	 * (vm_entry_intinfo in nested_reflect_to_l1) before L1 can VMRESUME
	 * again. And only with ENTRY_INTR_INFO NOT valid (the case above has
	 * already returned false): the two events never coexist, and
	 * vmx_inject_interrupts injects only one. beeabe4, which also checked
	 * this, reset the host without a dump; it lacked the guard in
	 * vmx_inject_interrupts (e8efe28) and the correct INT_WINDOW window
	 * (6496bc2).
	 *
	 * As above, we return BEFORE vlapic_intr_accepted: the L1 interrupt
	 * stays in IRR and is not consumed.
	 */
	{
		uint64_t info1, info2;

		vm_get_intinfo(vcpu->vcpu, &info1, &info2);
		if ((info1 & VM_INTINFO_VALID) != 0) {
			SDT_PROBE4(vmm, vmx, nested, defer, vcpu->vcpuid, 2,
			    info1, vec);
			nested_immexit_arm(vcpu, 2);
			return (false);
		}
	}

	n->synth_intr_info = 0;
	n->synth_qual = 0;
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) &
	    VM_EXIT_ACKNOWLEDGE_INTERRUPT) {
		vlapic_intr_accepted(vl, vec);
		n->synth_intr_info = vec | VMCS_INTR_T_HWINTR | VMCS_INTR_VALID;
	}
	if (__predict_false(vmx_nested_probe == 5)) {
		/* probe 5: trace the synthetic exits (stops nothing) */
		static int traced;
		if (traced < 32) {
			traced++;
			printf("nested_probe EXTINT#%d vec=%d info=%#x "
			    "pin12=%#lx exit12=%#lx l2rip=%#lx entryinfo12=%#lx\n",
			    traced, vec, n->synth_intr_info,
			    vmcs12_read_field(c, VMCS_PIN_BASED_CTLS),
			    vmcs12_read_field(c, VMCS_EXIT_CTLS),
			    vmcs_read(VMCS_GUEST_RIP),
			    vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO));
		}
	}
	vmexit->u.vmx.exit_reason = EXIT_REASON_EXT_INTR;
	n->synth = true;
	nested_reflect_to_l1(vcpu, vmexit);
	n->synth = false;
	n->restart_only = true;
	vmexit->exitcode = VM_EXITCODE_NESTED;
	return (true);
}

/*
 * L1's I/O and MSR bitmaps. The fast path (vmx_exit_process, under
 * vm_run's critical_enter) cannot call vm_gpa_hold, which may sleep: it used
 * to do it here (panic "vm_gpa_hold: invalid vcpu state 2", kvm-unit-tests
 * 'control field PAT', L2 RDMSR). Like KVM, the pages are mapped once at
 * VMLAUNCH/VMRESUME, in the slow path, and stay held while the VMCS12
 * entry exists.
 */
static void
nested_bitmaps_unmap(struct vmcs12_cache *c)
{
	if (c->ck_io_a != NULL)
		vm_gpa_release(c->ck_io_a);
	if (c->ck_io_b != NULL)
		vm_gpa_release(c->ck_io_b);
	if (c->ck_msr != NULL)
		vm_gpa_release(c->ck_msr);
	nested_msr_list_unmap(&c->ml_st);
	nested_msr_list_unmap(&c->ml_ld);
	nested_msr_list_unmap(&c->ml_en);
	c->bm_io_a = c->bm_io_b = c->bm_msr = NULL;
	c->ck_io_a = c->ck_io_b = c->ck_msr = NULL;
}

/*
 * Map a VMCS12 MSR list (SDM 24.7.2): address aligned to 16, at most
 * NESTED_MSR_MAX_ENTRIES
 * elements, page by page (previously a single page: the 512-entry lists of
 * atomic_switch_max_msrs_test made VMLAUNCH fail).
 * 0 ok or empty list; -1 invalid.
 */
static int
nested_msr_list_map(struct vmx_vcpu *vcpu, struct vmcs12_cache *c,
    uint32_t addr_f, uint32_t cnt_f, int prot, struct nested_msr_list *l)
{
	uint64_t gpa = vmcs12_read_field(c, addr_f);
	uint64_t cnt = vmcs12_read_field(c, cnt_f);
	uint64_t first, last, pg;
	int i;

	bzero(l, sizeof(*l));
	if (cnt == 0)
		return (0);
	if (!nested_msr_area_ok(c, addr_f, cnt_f))
		return (-1);
	first = trunc_page(gpa);
	last = trunc_page(gpa + cnt * sizeof(struct msr_entry) - 1);
	for (pg = first, i = 0; pg <= last; pg += PAGE_SIZE, i++) {
		l->pg[i] = vm_gpa_hold(vcpu->vcpu, pg, PAGE_SIZE, prot,
		    &l->ck[i]);
		if (l->pg[i] == NULL) {
			nested_msr_list_unmap(l);
			return (-1);
		}
	}
	l->gpa = gpa;
	l->n = (uint32_t)cnt;
	return (0);
}

static void
nested_msr_list_unmap(struct nested_msr_list *l)
{
	int i;

	for (i = 0; i < 3; i++)
		if (l->ck[i] != NULL)
			vm_gpa_release(l->ck[i]);
	bzero(l, sizeof(*l));
}

/* entry i of the list (already mapped) */
static struct msr_entry *
nested_msr_ent(struct nested_msr_list *l, uint32_t i)
{
	uint64_t off = (l->gpa & PAGE_MASK) + (uint64_t)i * sizeof(struct msr_entry);

	return ((struct msr_entry *)(l->pg[off >> PAGE_SHIFT] +
	    (off & PAGE_MASK)));
}

/*
 * Read/write an MSR "as the vCPU sees it" for the nested MSR lists.
 * live = true inside vmx_run (exit from L2): the guest's LSTAR, CSTAR,
 * STAR, SF_MASK and KGSBASE are in the hardware registers
 * (vmx_msr_guest_enter); live = false in the slow path (entry): they are in
 * guest_msrs[]. PAT and TSC_AUX are always in guest_msrs[] (PAT is virtual;
 * TSC_AUX is switched only around the VM entry). EFER, SYSENTER and
 * DEBUGCTL live in the CURRENT VMCS. 0 ok; EINVAL MSR not handled (for the
 * load lists: not allowed).
 */
/*
 * Values from L1's MSR load lists end up in host MSRs, either here with
 * wrmsr() or later in vmx_msr_guest_enter().  Reject anything WRMSR would
 * fault on, as the hardware does for its MSR-load lists (FreeBSD-SA-26:84.vmm
 * is the same problem for a direct WRMSR of TSC_AUX).
 */
static bool
nested_msr_val_ok(uint32_t idx, uint64_t val)
{
	int bits, i;
	uint8_t type;

	switch (idx) {
	case MSR_LSTAR:
	case MSR_CSTAR:
	case MSR_KGSBASE:
		bits = (cpu_stdext_feature2 & CPUID_STDEXT2_LA57) != 0 ? 57 : 48;
		return ((int64_t)(val << (64 - bits)) >> (64 - bits) ==
		    (int64_t)val);
	case MSR_SF_MASK:
	case MSR_TSC_AUX:
		return ((val >> 32) == 0);
	case MSR_PAT:
		for (i = 0; i < 8; i++) {
			type = (val >> (i * 8)) & 0xff;
			if (type == 2 || type == 3 || type > 7)
				return (false);
		}
		return (true);
	default:
		return (true);
	}
}

static int
nested_msr_rw(struct vmx_vcpu *vcpu, uint32_t idx, uint64_t *val, bool wr,
    bool live)
{
	int g = -1;
	uint32_t f = 0;

	if (wr && !nested_msr_val_ok(idx, *val))
		return (EINVAL);

	switch (idx) {
	case MSR_LSTAR:		g = IDX_MSR_LSTAR; break;
	case MSR_CSTAR:		g = IDX_MSR_CSTAR; break;
	case MSR_STAR:		g = IDX_MSR_STAR; break;
	case MSR_SF_MASK:	g = IDX_MSR_SF_MASK; break;
	case MSR_KGSBASE:	g = IDX_MSR_KGSBASE; break;
	case MSR_PAT:		g = IDX_MSR_PAT; live = false; break;
	case MSR_TSC_AUX:	g = IDX_MSR_TSC_AUX; live = false; break;
	case MSR_EFER:		f = VMCS_GUEST_IA32_EFER; break;
	case MSR_SYSENTER_CS_MSR: f = VMCS_GUEST_IA32_SYSENTER_CS; break;
	case MSR_SYSENTER_ESP_MSR: f = VMCS_GUEST_IA32_SYSENTER_ESP; break;
	case MSR_SYSENTER_EIP_MSR: f = VMCS_GUEST_IA32_SYSENTER_EIP; break;
	case MSR_DEBUGCTLMSR:	f = VMCS_GUEST_IA32_DEBUGCTL; break;
	case MSR_TSC:
		/*
		 * The MSR lists work in L1's time (SDM: the value does NOT get
		 * the VMCS12 offset): host TSC + L0's offset for L1. The VMCS02
		 * offset (L0 + L1->L2) used to be used: the saved value was
		 * higher than L2's offset (vmx_store_tsc_test,
		 * rdtsc_vmexit_diff_test, vmx_preemption_timer_expiry_test).
		 * Writing is not allowed.
		 */
		if (wr) {
			/*
			 * Writing IA32_TSC = L1's WRMSR: it changes the offset L0
			 * gives L1 (like vmx_wrmsr). In the entry list the current
			 * VMCS is the VMCS02: its offset is recomputed and the VMCS01
			 * is updated at exit; in the exit load list the VMCS01 is
			 * already current.
			 */
			struct vmx_nested *nn = vcpu->nested;
			struct vmcs12_cache *cc = nested_current_cache(nn);
			uint64_t off;

			/* Same synchronization as vmx_wrmsr (vmx_tsc_sync) */
			nn->l1_tsc_offset = vmx_tsc_sync(vcpu, *val - rdtsc());
			if (nn->msr_phase == 2) {
				vmx_set_tsc_offset(vcpu, nn->l1_tsc_offset);
				nn->l1_tsc_dirty = false;
				return (0);
			}
			off = nn->l1_tsc_offset;
			if (cc != NULL && (vmcs12_read_field(cc,
			    VMCS_PRI_PROC_BASED_CTLS) & PROCBASED_TSC_OFFSET))
				off += vmcs12_read_field(cc, VMCS_TSC_OFFSET);
			vmwrite(VMCS_TSC_OFFSET, off);
			vmwrite(VMCS_PRI_PROC_BASED_CTLS,
			    vmcs_read(VMCS_PRI_PROC_BASED_CTLS) |
			    PROCBASED_TSC_OFFSET);
			nn->l1_tsc_dirty = true;
			return (0);
		}
		/* at the instant of the hardware exit (for a synthetic one: now) */
		*val = (vcpu->nested->synth ? rdtsc() : vcpu->nested->exit_tsc) +
		    vcpu->nested->l1_tsc_offset;
		return (0);
	default:
		return (EINVAL);	/* FS/GS_BASE, x2APIC, SMM...: forbidden */
	}
	if (g >= 0) {
		if (live) {
			if (wr)
				wrmsr(idx, *val);
			else
				*val = rdmsr(idx);
		} else {
			if (wr)
				vcpu->guest_msrs[g] = *val;
			else
				*val = vcpu->guest_msrs[g];
		}
	} else {
		if (wr)
			vmwrite(f, idx == MSR_DEBUGCTLMSR ? (*val & 0x3) : *val);
		else
			*val = vmcs_read(f);
	}
	return (0);
}

/*
 * The VMCS12's "load on entry" list (slow path, VMCS02 current, after guest
 * state as per the SDM). 0 ok; otherwise the 1-based index of the element
 * that cannot be loaded (VM entry failed, reason 34).
 */
static uint32_t
nested_msr_list_entry(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct nested_msr_list *ml = &c->ml_en;	/* from nested_bitmaps_map */
	struct msr_entry *e;
	uint64_t v;
	uint32_t i, fail = 0;

	if (c->ml_en_bad)
		return (1);		/* list not readable: first entry */
	vcpu->nested->msr_phase = 1;
	for (i = 0; i < ml->n && fail == 0; i++) {
		e = nested_msr_ent(ml, i);
		v = e->val;
		if (e->reserved != 0 ||
		    nested_msr_rw(vcpu, e->index, &v, true, false) != 0)
			fail = i + 1;
	}
	vcpu->nested->msr_phase = 0;
	return (fail);
}

/*
 * Exit lists (fast path, pages already mapped): store = save L2's MSRs
 * (VMCS02 current, before the switch); load = load L1's (VMCS01 current,
 * after host state). An unhandled element is skipped: on hardware it would
 * be a VMX abort.
 */
static void
nested_msr_list_exit(struct vmx_vcpu *vcpu, struct vmcs12_cache *c,
    bool store)
{
	struct nested_msr_list *ml = store ? &c->ml_st : &c->ml_ld;
	struct msr_entry *l;
	uint32_t i, n = ml->n;
	bool live = !vcpu->nested->slow_reflect;
	uint64_t v;

	for (i = 0; i < n; i++) {
		l = nested_msr_ent(ml, i);
		if (l->reserved != 0)
			continue;
		if (store) {
			if (nested_msr_rw(vcpu, l->index, &v, false, live) == 0)
				l->val = v;
		} else {
			v = l->val;
			(void)nested_msr_rw(vcpu, l->index, &v, true, live);
		}
	}
}

/* Slow path (vCPU FROZEN). 0 if ok; -1 if a bitmap L1 requested is not
 * mappable (address not aligned or outside guest memory). */
static int
nested_bitmaps_map(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	uint32_t p12;
	uint64_t gpa;

	/*
	 * The address FORMAT (alignment, MAXPHYADDR) is checked by
	 * nested_check_vmentry; here a failed mapping (valid address but not
	 * RAM) is NOT a VMfail: the real CPU accepts the address and reads
	 * whatever is there (kvm-unit-tests vmx_controls_test, 'vmlaunch
	 * succeeds'). Bitmap not mapped = conservative fast path (reflects to
	 * L1); exit lists not mapped = ignored; entry list not mapped = VM
	 * entry failed, reason 34 (ml_en_bad).
	 */
	nested_bitmaps_unmap(c);
	c->ml_en_bad = false;
	p12 = (uint32_t)vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS);
	if (p12 & PROCBASED_IO_BITMAPS) {
		gpa = vmcs12_read_field(c, VMCS_IO_BITMAP_A);
		c->bm_io_a = vm_gpa_hold(vcpu->vcpu, trunc_page(gpa), PAGE_SIZE,
		    VM_PROT_READ, &c->ck_io_a);
		gpa = vmcs12_read_field(c, VMCS_IO_BITMAP_B);
		c->bm_io_b = vm_gpa_hold(vcpu->vcpu, trunc_page(gpa), PAGE_SIZE,
		    VM_PROT_READ, &c->ck_io_b);
	}
	if (p12 & PROCBASED_MSR_BITMAPS) {
		gpa = vmcs12_read_field(c, VMCS_MSR_BITMAP);
		c->bm_msr = vm_gpa_hold(vcpu->vcpu, trunc_page(gpa), PAGE_SIZE,
		    VM_PROT_READ, &c->ck_msr);
	}
	(void)nested_msr_list_map(vcpu, c, VMCS_EXIT_MSR_STORE,
	    VMCS_EXIT_MSR_STORE_COUNT, VM_PROT_READ | VM_PROT_WRITE, &c->ml_st);
	(void)nested_msr_list_map(vcpu, c, VMCS_EXIT_MSR_LOAD,
	    VMCS_EXIT_MSR_LOAD_COUNT, VM_PROT_READ, &c->ml_ld);
	if (nested_msr_list_map(vcpu, c, VMCS_ENTRY_MSR_LOAD,
	    VMCS_ENTRY_MSR_LOAD_COUNT, VM_PROT_READ, &c->ml_en) != 0)
		c->ml_en_bad = true;
	return (0);
}

/* Fast path: bit of an already mapped bitmap. true if set or if the
 * bitmap is not mapped (conservative: reflects to L1). */
static bool
nested_bitmap_bit(const uint8_t *bm, uint32_t bit)
{
	if (bm == NULL)
		return (true);
	return ((bm[bit >> 3] >> (bit & 7)) & 1);
}

/*
 * Routing of exits while the vCPU is in L2. Called at the start of
 * vmx_exit_process. Returns true if the exit was handled here (reflected to
 * L1): the caller must return HANDLED without touching the L1 branches.
 * ext-int/NMI stay with L0 (returns false: the normal flow handles them and
 * L2 is re-entered, with the VMCS02 still current).
 */
/* L2's RIP at this exit, for the pending MTF (nested_check_events) */
static void
n_exit_rip_record(struct vmx_vcpu *vcpu, struct vm_exit *vmexit)
{
	vcpu->nested->l2_exit_rip = vmexit->rip;
}

/*
 * Ownership of the INT_WINDOW_EXITING bit in the VMCS02.
 * The bit comes from two sources: the VMCS12 (the window is L1's, and
 * its exit must be reflected) or L0 (nested_compose_vmcs02, block, for
 * a pending L1 interrupt: L0 consumes it). Returns true if L1 does NOT ask
 * for it, i.e. if the bit belongs only to L0. An exit 7 reaching L0 while
 * L1 asked for it violates the invariant: it is counted with the winexit
 * probe.
 */
bool
nested_l0_owns_int_window(struct vmx_vcpu *vcpu)
{
	struct vmcs12_cache *c = nested_current_cache(vcpu->nested);
	uint64_t p12;
	bool l0;

	p12 = (c != NULL) ? vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) : 0;
	l0 = (p12 & PROCBASED_INT_WINDOW_EXITING) == 0;
	SDT_PROBE3(vmm, vmx, nested, winexit, vcpu->vcpuid, l0 ? 0 : 1, p12);
	return (l0);
}

void
nested_diag_ud_capture(struct vmx_vcpu *vcpu, struct vm_exit *vmexit)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmcs12_cache *c;
	uint32_t reason, intr, idtvec;
	uint64_t pend = 0, exc = 0, eb12;

	if (nested_diag_ud == 0 || n == NULL || !n->in_l2)
		return;
	reason = vmexit->u.vmx.exit_reason & 0xffff;
	intr = vmcs_read(VMCS_EXIT_INTR_INFO);
	idtvec = vmcs_read(VMCS_IDT_VECTORING_INFO);
	/* #UD causing the exit (bitmap[6]=1), or already being delivered */
	if (!((reason == EXIT_REASON_EXCEPTION &&
	    (intr & 0x800007ff) == 0x80000306) ||
	    (idtvec & 0x800007ff) == 0x80000306))
		return;

	c = nested_current_cache(n);
	eb12 = (c != NULL) ? vmcs12_read_field(c, VMCS_EXCEPTION_BITMAP) : 0;
	vm_get_intinfo(vcpu->vcpu, &pend, &exc);
	SDT_PROBE6(vmm, vmx, nested, ud_a, vcpu->vcpuid,
	    vmcs_read(VMCS_GUEST_CR3), vmcs_read(VMCS_GUEST_RIP),
	    vmcs_read(VMCS_GUEST_RSP), vmcs_read(VMCS_GUEST_CR4),
	    vmcs_read(VMCS_GUEST_IA32_EFER));
	SDT_PROBE6(vmm, vmx, nested, ud_b, vcpu->vcpuid,
	    (uint64_t)reason | ((uint64_t)(vmcs_read(VMCS_GUEST_CS_SELECTOR) & 0xffff) << 16) |
	    ((uint64_t)(uint32_t)idtvec << 32),
	    (uint64_t)(uint32_t)intr,
	    vmcs_read(VMCS_EXIT_QUALIFICATION),
	    vmcs_read(VMCS_GUEST_LINEAR_ADDRESS),
	    vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS));
	SDT_PROBE6(vmm, vmx, nested, ud_c, vcpu->vcpuid,
	    vmcs_read(VMCS_EXCEPTION_BITMAP), eb12,
	    (uint64_t)(uint32_t)vmcs_read(VMCS_ENTRY_INTR_INFO),
	    pend, n->vept_eptp12);
}

/*
 * VMCS02 MSR bitmap = OR of L0's bitmap (VMCS01)
 * and L1's (VMCS12), byte by byte over the whole page: an access passes
 * without an exit only if BOTH let it through. Previously the VMCS02 used
 * only L0's bitmap, which lets EFER, STAR, LSTAR, CSTAR, SF_MASK,
 * SYSENTER_* (and TSC/TSC_AUX for reads) through: Hyper-V intercepts them
 * but did not receive the exits, did not see Windows' WRMSR EFER|SCE and
 * reloaded its 0xd00 with LOAD_EFER -> SYSCALL with SCE=0 -> #UD in smss.
 *
 * Recomputed at every compose: L1's bitmap is ordinary memory L1 can change
 * without VMWRITE (the hardware reads it at every RDMSR/WRMSR). Known
 * limit: a change made by another L1 LP while this L2 runs is only seen at
 * the next entry.
 *
 * L1 without an MSR bitmap: every RDMSR/WRMSR exits (SDM) -> all ones. L1
 * with an active but unmappable bitmap (valid address, not RAM; not a
 * VMfail, see nested_bitmaps_map): all ones here too, consistent with the
 * routing in nested_l2_exit, which reflects to L1 in that case, but COUNTED
 * separately (VMX_NESTED_MSRBM_UNMAPPED) and reported, so it is not hidden.
 * Exit routing (L1 intercepts -> reflect, otherwise L0) does not change.
 */
static void
nested_compose_msr_bitmap(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmx_nested *n = vcpu->nested;
	const uint64_t *b01 = (const uint64_t *)vcpu->vmx->msr_bitmap;
	const uint64_t *b12;
	uint64_t *b02 = (uint64_t *)n->msr_bitmap;
	uint32_t p12;
	int i, flags = 0;

	p12 = (uint32_t)vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS);
	if (p12 & PROCBASED_MSR_BITMAPS) {
		flags |= 1;
		if (c->bm_msr == NULL) {
			vmm_stat_incr(vcpu->vcpu, VMX_NESTED_MSRBM_UNMAPPED, 1);
			if (ppsratecheck(&n->msrbm_warn_t, &n->msrbm_warn_n, 1))
				printf("vmx_nested: vcpu %d: bitmap MSR "
				    "(gpa %#lx) is not mappable, "
				    "intercepting everything\n", vcpu->vcpuid,
				    vmcs12_read_field(c, VMCS_MSR_BITMAP));
		} else
			flags |= 2;
	}
	if (flags == 3) {
		b12 = (const uint64_t *)c->bm_msr;
		for (i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++)
			b02[i] = b01[i] | b12[i];
	} else
		memset(b02, 0xff, PAGE_SIZE);
	vmwrite(VMCS_MSR_BITMAP, vtophys(n->msr_bitmap));

#define	MSRBM_PACK(o)							\
	((uint64_t)((const uint8_t *)b01)[1024 + (o)] |			\
	 (uint64_t)((const uint8_t *)b01)[3072 + (o)] << 8 |		\
	 (uint64_t)(flags == 3 ? c->bm_msr[1024 + (o)] : 0) << 16 |	\
	 (uint64_t)(flags == 3 ? c->bm_msr[3072 + (o)] : 0) << 24 |	\
	 (uint64_t)((const uint8_t *)b02)[1024 + (o)] << 32 |		\
	 (uint64_t)((const uint8_t *)b02)[3072 + (o)] << 40)
	/* SYSENTER 0x174..0x176: low MSRs, hence offset -1024 from the upper half */
	SDT_PROBE5(vmm, vmx, nested, msrbm, vcpu->vcpuid,
	    vmcs_read(VMCS_MSR_BITMAP), MSRBM_PACK(16), MSRBM_PACK(46 - 1024),
	    flags | ((vmcs_read(VMCS_PRI_PROC_BASED_CTLS) &
	    PROCBASED_MSR_BITMAPS) ? 4 : 0));
#undef	MSRBM_PACK
}

void
nested_diag_efer_trace(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct nested_msr_list *ml;
	struct msr_entry *e;
	uint64_t list_efer = 0;	/* bit63 present, bits 0..62 low value */
	uint32_t i;

	if (nested_diag_efer == 0 || c == NULL)
		return;
	/* does the VMCS12's VM-entry MSR-load list load IA32_EFER? */
	ml = &c->ml_en;
	if (!c->ml_en_bad) {
		for (i = 0; i < ml->n; i++) {
			e = nested_msr_ent(ml, i);
			if (e->index == MSR_EFER) {
				list_efer = (1ULL << 63) | (e->val & 0x7fffffffffffffffULL);
				break;
			}
		}
	}
	SDT_PROBE6(vmm, vmx, nested, efer, vcpu->vcpuid,
	    vmcs12_read_field(c, VMCS_GUEST_IA32_EFER),
	    vmcs_read(VMCS_GUEST_IA32_EFER),		/* VMCS02 current */
	    vcpu->nested->l1_efer,
	    vmcs12_read_field(c, VMCS_ENTRY_CTLS),
	    list_efer);
	SDT_PROBE4(vmm, vmx, nested, efer2, vcpu->vcpuid,
	    vcpu->nested->vept_eptp12, vmcs_read(VMCS_GUEST_IA32_EFER),
	    vcpu->nested->current_vmcs12);
}

/*
 * Probe 10 (L1 bhyve -> L2 UEFI: "VM-entry failure
 * due to invalid guest state", reason 33 qual 0 reflected to L1 with L2's
 * RIP in the firmware). At the first entry into L2 REFUSED by the HARDWARE
 * (not our synthetic exits: those do not come through here), the VMCS02's
 * guest state and controls next to the same VMCS12 fields: the difference
 * shows what the composition altered. Only vmcs_read and cache reads
 * (critical section: no waiting). At most two prints.
 */
#define	GSD_SEG(N)							\
	{ VMCS_GUEST_##N##_SELECTOR, #N },				\
	{ VMCS_GUEST_##N##_BASE, #N "_B" },				\
	{ VMCS_GUEST_##N##_LIMIT, #N "_L" },				\
	{ VMCS_GUEST_##N##_ACCESS_RIGHTS, #N "_AR" }
static void
nested_probe_gs_dump(struct vmx_vcpu *vcpu)
{
	static const struct { uint32_t enc; const char *nm; } f[] = {
		{ VMCS_EXIT_QUALIFICATION, "X_QUAL" },
		{ VMCS_PIN_BASED_CTLS, "PIN" }, { VMCS_PRI_PROC_BASED_CTLS, "PROC" },
		{ VMCS_SEC_PROC_BASED_CTLS, "PROC2" }, { VMCS_ENTRY_CTLS, "ENTRY" },
		{ VMCS_EXIT_CTLS, "EXIT" },
		{ VMCS_CR0_MASK, "CR0_MASK" }, { VMCS_CR0_SHADOW, "CR0_SHAD" },
		{ VMCS_CR4_MASK, "CR4_MASK" }, { VMCS_CR4_SHADOW, "CR4_SHAD" },
		{ VMCS_GUEST_CR0, "CR0" }, { VMCS_GUEST_CR3, "CR3" },
		{ VMCS_GUEST_CR4, "CR4" }, { VMCS_GUEST_DR7, "DR7" },
		{ VMCS_GUEST_IA32_DEBUGCTL, "DEBUGCTL" },
		{ VMCS_GUEST_IA32_EFER, "EFER" }, { VMCS_GUEST_IA32_PAT, "PAT" },
		{ VMCS_GUEST_IA32_PERF_GLOBAL_CTRL, "PERFGC" },
		{ VMCS_GUEST_IA32_SYSENTER_CS, "SE_CS" },
		{ VMCS_GUEST_IA32_SYSENTER_ESP, "SE_ESP" },
		{ VMCS_GUEST_IA32_SYSENTER_EIP, "SE_EIP" },
		{ VMCS_GUEST_RIP, "RIP" }, { VMCS_GUEST_RSP, "RSP" },
		{ VMCS_GUEST_RFLAGS, "RFLAGS" },
		GSD_SEG(ES), GSD_SEG(CS), GSD_SEG(SS), GSD_SEG(DS), GSD_SEG(FS),
		GSD_SEG(GS), GSD_SEG(LDTR), GSD_SEG(TR),
		{ VMCS_GUEST_GDTR_BASE, "GDTR_B" }, { VMCS_GUEST_GDTR_LIMIT, "GDTR_L" },
		{ VMCS_GUEST_IDTR_BASE, "IDTR_B" }, { VMCS_GUEST_IDTR_LIMIT, "IDTR_L" },
		{ VMCS_GUEST_ACTIVITY, "ACTIVITY" },
		{ VMCS_GUEST_INTERRUPTIBILITY, "INTR" },
		{ VMCS_GUEST_PENDING_DBG_EXCEPTIONS, "PEND_DBG" },
		{ VMCS_LINK_POINTER, "LINK" },
		{ VMCS_ENTRY_INTR_INFO, "N_INTINFO" },
		{ VMCS_ENTRY_EXCEPTION_ERROR, "N_ERR" },
		{ VMCS_ENTRY_INST_LENGTH, "N_ILEN" },
		{ VMCS_GUEST_PDPTE0, "PDPTE0" }, { VMCS_GUEST_PDPTE1, "PDPTE1" },
		{ VMCS_GUEST_PDPTE2, "PDPTE2" }, { VMCS_GUEST_PDPTE3, "PDPTE3" },
	};
	static int traced;
	struct vmcs12_cache *c = nested_current_cache(vcpu->nested);
	u_int i;

	if (traced >= 2)
		return;
	traced++;
	printf("nested_probe10 #%d vcpu%d: entry into L2 REFUSED by the hardware "
	    "(reason %#lx); CR0 FIXED0=%#lx FIXED1=%#lx CR4 FIXED0=%#lx "
	    "FIXED1=%#lx\n", traced, vcpu->vcpuid,
	    (u_long)vmcs_read(VMCS_EXIT_REASON),
	    (u_long)rdmsr(MSR_VMX_CR0_FIXED0), (u_long)rdmsr(MSR_VMX_CR0_FIXED1),
	    (u_long)rdmsr(MSR_VMX_CR4_FIXED0), (u_long)rdmsr(MSR_VMX_CR4_FIXED1));
	for (i = 0; i < nitems(f); i++) {
		uint64_t v2 = vmcs_read(f[i].enc);
		uint64_t v12 = c != NULL ? vmcs12_read_field(c, f[i].enc) : 0;

		printf("nested_probe10   %-9s VMCS02=%#18lx VMCS12=%#18lx%s\n",
		    f[i].nm, (u_long)v2, (u_long)v12, v2 != v12 ? "  <--" : "");
	}
	/* history of ENTRY/EFER/CR0 writes in THIS VMCS12, oldest first;
	 * resolve ra with nm on the module (base from kldstat) */
	{
		u_int end = n12hist_idx, k, from;
		uint64_t now = rdtsc();

		from = end > N12HIST ? end - N12HIST : 0;
		for (k = from; k < end; k++) {
			struct n12hist *h = &n12hist[k % N12HIST];

			if (h->c != c)
				continue;
			printf("nested_probe10 storia -%lu tsc %s %#lx -> %#lx ra=%#lx\n",
			    (u_long)(now - h->tsc),
			    h->enc == VMCS_ENTRY_CTLS ? "ENTRY" :
			    h->enc == VMCS_GUEST_IA32_EFER ? "EFER " : "CR0  ",
			    (u_long)h->old, (u_long)h->val, (u_long)h->ra);
		}
	}
}
#undef	GSD_SEG

bool
nested_l2_exit(struct vmx_vcpu *vcpu, struct vm_exit *vmexit)
{
	uint32_t reason = vmexit->u.vmx.exit_reason & 0xffff;

	vcpu->nested->l2x_cpu = curcpu;
	n_exit_rip_record(vcpu, vmexit);
	/* The entry without the intercept passed, re-arm */
	if (__predict_false(vcpu->nested->diag_pf_rearm)) {
		vcpu->nested->diag_pf_rearm = false;
		nested_diag_pf_arm(vcpu);
	}
	/* a normal exit from L2 = the entry succeeded: VMCS12 launched */
	if ((vmcs_read(VMCS_EXIT_REASON) & 0x80000000) == 0)
		vcpu->nested->launching = false;
	if (__predict_false(vmx_nested_probe == 10) &&
	    (vmcs_read(VMCS_EXIT_REASON) & 0x80000000) != 0)
		nested_probe_gs_dump(vcpu);		/* probe 10, see above */
	/*
	 * test hook, OFF by default. Here the vCPU is in L2
	 * (n->in_l2 true) and we are in a critical section: only flags are
	 * recorded (vmx_vpid_defer_request does not execute INVVPID). Once
	 * every N exits from L2 a deferred request is injected as if L1 had
	 * written CR3 with the vCPU stopped; with migratore.sh the request is
	 * born on one CPU and will be satisfied on the CPU of the next entry.
	 */
	if (__predict_false(nested_vpid_d4_arm != 0)) {
		static u_int d4_n;
		if ((++d4_n % (u_int)nested_vpid_d4_arm) == 0) {
			vmx_vpid_defer_request(vcpu);
			atomic_add_long(&nested_vpid_d4_injected, 1);
		}
	}

	switch (reason) {
	case EXIT_REASON_EXT_INTR:
		/* physical interrupt for the host: L0 handles it, re-enter L2 */
		return (false);
	case EXIT_REASON_VMX_PREEMPT:
		/*
		 * L0's immediate exit (nested_immexit_arm): NOT an expiry of L1's
		 * timer and not reflected to it. L2's event has been delivered;
		 * we stay in L2 and, before the next entry, nested_check_events
		 * delivers the deferred interrupt to L1.
		 */
		if (vcpu->nested->imm_armed) {
			vmm_stat_incr(vcpu->vcpu, VMX_NESTED_IMMEXIT_FIRED, 1);
			SDT_PROBE3(vmm, vmx, nested, immexit, vcpu->vcpuid, 2,
			    0);
			vmexit->inst_length = 0;
			return (true);
		}
		break;			/* L1 timer -> reflect */
	case EXIT_REASON_EXCEPTION: {
		uint32_t ii = (uint32_t)vmcs_read(VMCS_EXIT_INTR_INFO);
		struct vmx_nested *dn = vcpu->nested;

		/* NMI (intr_type NMI) to L0; other exceptions are reflected if
		 * in the VMCS12 exception bitmap (simplified: reflect). */
		if ((ii & 0x700) == (2 << 8))	/* type 2 = NMI */
			return (false);
		if ((ii & 0xff) == IDT_PF && dn->diag_pf_armed) {
			/*
			 * #PF intercepted on our behalf (the
			 * VMCS12 does not want it). State is captured with the
			 * VMCS02 loaded, the intercept is removed for ONE entry and
			 * the walk is deferred to the slow path; no event injected:
			 * the processor re-executes the instruction (rip unchanged).
			 */
			dn->diag_pf_ec = (uint32_t)vmcs_read(VMCS_EXIT_INTR_ERRCODE);
			dn->diag_pf_idtv = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_INFO);
			dn->diag_pf_ss_ar =
			    (uint32_t)vmcs_read(VMCS_GUEST_SS_ACCESS_RIGHTS);
			dn->diag_pf_rip = vmcs_read(VMCS_GUEST_RIP);
			dn->diag_pf_qual = vmcs_read(VMCS_EXIT_QUALIFICATION);
			dn->diag_pf_cr0 = vmcs_read(VMCS_GUEST_CR0);
			dn->diag_pf_cr3 = vmcs_read(VMCS_GUEST_CR3);
			dn->diag_pf_cr4 = vmcs_read(VMCS_GUEST_CR4);
			dn->diag_pf_efer = vmcs_read(VMCS_GUEST_IA32_EFER);
			atomic_add_long(&nested_diag_pf_hits, 1);
			if (dn->diag_pf_idtv & VMCS_IDT_VEC_VALID)
				atomic_add_long(&nested_diag_pf_vectoring, 1);
			vmcs_write(VMCS_EXCEPTION_BITMAP,
			    (uint32_t)vmcs_read(VMCS_EXCEPTION_BITMAP) &
			    ~(1u << IDT_PF));
			vmcs_write(VMCS_PF_ERROR_MASK, 0);
			vmcs_write(VMCS_PF_ERROR_MATCH, 0);
			dn->diag_pf_armed = false;
			dn->diag_pf_rearm = true;
			dn->diag_pf_pending = true;
			vmexit->inst_length = 0;
			return (true);
		}
		if ((ii & 0xff) == IDT_PF)
			atomic_add_long(&nested_diag_pf_l1_exits, 1);
		break;			/* non-NMI exception -> reflect */
	}
	case EXIT_REASON_INOUT: {
		struct vmcs12_cache *cc = nested_current_cache(vcpu->nested);
		uint32_t p12;
		if (cc == NULL) break;
		p12 = (uint32_t)vmcs12_read_field(cc, VMCS_PRI_PROC_BASED_CTLS);
		if (p12 & PROCBASED_IO_BITMAPS) {
			/*
			 * SDM: with bitmaps, "unconditional" I/O is ignored. It
			 * exits if ANY of the ports touched (1, 2 or 4 bytes) has
			 * its bit set, or if the access runs past 0xffff.
			 */
			uint64_t q = vmcs_read(VMCS_EXIT_QUALIFICATION);
			uint32_t port = (q >> 16) & 0xffff, size = (q & 7) + 1;
			uint32_t p;
			bool hit = false;

			if (port + size - 1 > 0xffff)
				break;			/* wrap -> reflect */
			for (p = port; p < port + size && !hit; p++)
				hit = nested_bitmap_bit(p < 0x8000 ?
				    cc->bm_io_a : cc->bm_io_b, p & 0x7fff);
			if (hit)
				break;			/* L1 intercepts -> reflect */
			return (false);		/* L0 handles it with L2's registers */
		}
		if (p12 & PROCBASED_IO_EXITING) break;	/* uncond -> reflect */
		return (false);			/* L0 handles it with L2's registers */
	}
	case EXIT_REASON_INTR_WINDOW:
	case EXIT_REASON_NMI_WINDOW: {
		/*
		 * L0 opens these windows to inject events into L2: to L1 only if
		 * ITS VMCS12 asks for them. They used to be always reflected
		 * (kvm-unit-tests 'interrupt': "Unknown exit reason 0x7" in L1).
		 * Otherwise the normal flow handles it (closes the window,
		 * injects, re-enters L2).
		 */
		struct vmcs12_cache *cc = nested_current_cache(vcpu->nested);
		uint32_t flag = (reason == EXIT_REASON_INTR_WINDOW) ?
		    PROCBASED_INT_WINDOW_EXITING : PROCBASED_NMI_WINDOW_EXITING;

		if (cc != NULL && (vmcs12_read_field(cc,
		    VMCS_PRI_PROC_BASED_CTLS) & flag))
			break;			/* L1 asks for it -> reflect */
		return (false);
	}
	case EXIT_REASON_CR_ACCESS: {
		/*
		 * CR8 (TPR): L0 forces CR8 exits in the VMCS02; reflected to L1
		 * only if ITS VMCS12 asks for them, otherwise L0 emulates on the
		 * vCPU's TPR, which is what L2 would see on real hardware.
		 * The other CRs (0, 3, 4): reflected as before.
		 */
		struct vmcs12_cache *cc = nested_current_cache(vcpu->nested);
		uint64_t q = vmcs_read(VMCS_EXIT_QUALIFICATION);
		uint32_t cr = q & 0xf, type = (q >> 4) & 3, p12;

		if (cc == NULL || cr != 8 || type > 1)
			break;
		p12 = (uint32_t)vmcs12_read_field(cc, VMCS_PRI_PROC_BASED_CTLS);
		if (p12 & (type == 0 ? PROCBASED_CR8_LOAD_EXITING :
		    PROCBASED_CR8_STORE_EXITING))
			break;			/* L1 intercepts -> reflect */
		/* with L1's TPR shadow, CR8 belongs to the VTPR (hardware, see
		 * nested_compose_vmcs02): never on L1's real TPR */
		if (p12 & PROCBASED_USE_TPR_SHADOW)
			break;
		return (false);			/* L0 emulates on the TPR */
	}
	case EXIT_REASON_RDMSR:
	case EXIT_REASON_WRMSR: {
		struct vmcs12_cache *cc = nested_current_cache(vcpu->nested);
		uint32_t p12, msr, base, bit;
		bool wr = (reason == EXIT_REASON_WRMSR);
		if (cc == NULL) break;
		p12 = (uint32_t)vmcs12_read_field(cc, VMCS_PRI_PROC_BASED_CTLS);
		if ((p12 & PROCBASED_MSR_BITMAPS) == 0) break; /* all -> reflect */
		/*
		 * L2's RCX. NOT vmx_get_guest_reg(vcpu, VM_REG_GUEST_RCX): that
		 * one wants the hardware register number (VMX instruction
		 * encoding: 0 RAX, 1 RCX, 2 RDX) and VM_REG_GUEST_RCX is 2,
		 * i.e. RDX. The decision was made on MSR "RDX": Windows 11 +
		 * Hyper-V, RDMSR/WRMSR of HV_X64_MSR_HYPERCALL (0x40000001) with
		 * RDX=0 taken as MSR 0, not intercepted -> handled by L0 instead
		 * of reflected: the loader read 0, enabled the hypercall page at
		 * GPA 0, the kernel called it, Hyper-V saw the root executing at
		 * GPA 0 -> triple fault -> reset (OUT 0xCF9).
		 */
		msr = (uint32_t)vcpu->ctx.guest_rcx;
		if (msr < 0x2000) { base = wr ? 2048 : 0; bit = msr; }
		else if (msr >= 0xc0000000 && msr < 0xc0002000)
			{ base = wr ? 3072 : 1024; bit = msr - 0xc0000000; }
		else break;			/* out of range -> reflect */
		if (nested_bitmap_bit(cc->bm_msr == NULL ? NULL :
		    cc->bm_msr + base, bit))
			break;			/* L1 intercepts -> reflect */
		return (false);			/* L0 handles it with L2's registers */
	}
	case EXIT_REASON_MWAIT:
	case EXIT_REASON_MONITOR: {
		struct vmcs12_cache *cc = nested_current_cache(vcpu->nested);
		uint32_t p12, flag;
		if (cc == NULL) break;
		p12 = (uint32_t)vmcs12_read_field(cc, VMCS_PRI_PROC_BASED_CTLS);
		flag = (reason == EXIT_REASON_MWAIT) ? PROCBASED_MWAIT_EXITING :
		    PROCBASED_MONITOR_EXITING;
		if (p12 & flag) break;		/* L1 intercepts -> reflect */
		vm_inject_ud(vcpu->vcpu);	/* not intercepted -> #UD in L2 */
		return (false);
	}
	case EXIT_REASON_EPT_FAULT:
	case EXIT_REASON_EPT_MISCONFIG: {
		struct vmcs12_cache *cc = nested_current_cache(vcpu->nested);
		if (cc != NULL && (vmcs12_proc2(cc) & PROCBASED2_ENABLE_EPT)) {
			if (reason == EXIT_REASON_EPT_MISCONFIG)
				break;		/* -> reflect to L1 */
			/*
			 * Violation with shadow EPT: resolved in the SLOW PATH.
			 * Here (inside vmx_run, under critical_enter) sleeping is
			 * not allowed, and vmx_vept_fault needs it (vm_gpa_hold on
			 * L1's tables, malloc). The GPA is captured, vmx_run exits
			 * STAYING in L2 (vmx.c sees ept_pending) and the
			 * instruction is re-executed (inst_length 0).
			 */
			vcpu->nested->ept_gpa =
			    vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS);
			vcpu->nested->ept_qual = vmcs_read(VMCS_EXIT_QUALIFICATION);
			SDT_PROBE5(vmm, vmx, nested, eptviol, vcpu,
			    vmcs_read(VMCS_EPTP), vmx_vept_eptp(vcpu),
			    vcpu->nested->ept_gpa, vcpu->nested->ept_qual);
			vcpu->nested->ept_pending = true;
			vmexit->inst_length = 0;
			return (true);
		}
		/* VMCS12 without EPT: L2-GPA == L1-GPA, normal L0 handling */
		return (false);
	}
	case EXIT_REASON_APIC_ACCESS:
		/*
		 * Only with "virtualize APIC accesses" in the VMCS02, which is
		 * turned on only if L1 asked for it: the exit is L1's
		 * (qualification = offset and access type), NEVER L1's own
		 * APIC access (vmx_handle_apic_access would act on L1's vlapic).
		 */
		atomic_add_long(&nested_apicacc_exits, 1);
		{
			uint64_t q = vmcs_read(VMCS_EXIT_QUALIFICATION);
			u_int off = q & 0xfff, t = (q >> 12) & 0xf;

			atomic_add_long(&nested_q44[off == 0xb0 ? 0 : off == 0x320 ? 1 : off == 0x380 ? 2 :
			    (off == 0x300 || off == 0x310) ? 3 : 4][t == 1 ? 1 : 0], 1);
		}
		break;
	default:
		break;
	}
	/* every break above means: reflect to L1 */
	nested_reflect_to_l1(vcpu, vmexit);
	return (true);
}

static int
nested_invvpid(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct invvpid_desc d;
	uint32_t info = (uint32_t)n->exit_insn_info;
	uint64_t type, cap = n->vmx_msr[0x48c - 0x480], q[2];

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	/*
	 * Full emulation (before: flush and VMsucceed for any operand;
	 * kvm-unit-tests invvpid_test, 897 failures). 16-byte descriptor in
	 * memory: VPID in bits 15:0, bits 63:16 reserved, then the linear
	 * address. Type in the register (bits 31:28 of insn_info).
	 */
	type = nested_reg_operand(vcpu, (info >> 28) & 0xf);
	/*
	 * #160: SDM INVVPID, an unadvertised type (bit 40 + type from the
	 * EPT/VPID cap) gives VMfail BEFORE reading the descriptor; then the
	 * m128 descriptor is read in a single access (before: two 8-byte
	 * halves, the second translated after reading the first, and the type
	 * checked afterwards).
	 */
	if (type > 3 || (cap & (1ULL << (40 + type))) == 0) {
		nested_vmx_result(vcpu, VMXERR_INVALID_OPERAND_TO_INVEPT_INVVPID);
		nested_advance_rip(vcpu);
		return (0);
	}
	switch (nested_operand_copy(vcpu, VM_PROT_READ, q, sizeof(q))) {
	case NOPND_OK:
		break;
	case NOPND_INJECTED:
		return (0);
	case NOPND_HOST_FATAL:
		return (nested_operand_fail(vcpu));
	case NOPND_CONTENDED:
		return (nested_operand_contended(vcpu));
	}
	nested_oprec_note(n, OPR_INVVPID, (uint32_t)type, q[0]);
	if ((q[0] >> 16) != 0 ||				/* reserved */
	    (type != 2 && (q[0] & 0xffff) == 0) ||		/* VPID 0 */
	    (type == 0 && !nested_canonical(q[1]))) {		/* address */
		nested_vmx_result(vcpu, VMXERR_INVALID_OPERAND_TO_INVEPT_INVVPID);
		nested_advance_rip(vcpu);
		return (0);
	}
	/* all of L1's VPIDs share L2's VPID02: any type is satisfied (in
	 * excess) by a single-context flush of vpid2 */
	bzero(&d, sizeof(d));
	d.vpid = n->vpid2;
	if (!n->vpid02_off) {	/* without VPID in the VMCS02 there is nothing to invalidate */
		invvpid(INVVPID_TYPE_SINGLE_CONTEXT, d);
		atomic_add_long(&vpid02_invvpid_l1insn, 1);
	}
	/* vpid_track: this is the slow path's CPU, not necessarily that
	 * of the next entry into L2 */
	if (n->vpid_track)
		nested_vpid02_request(n);
	nested_vmx_result(vcpu, VMXR_SUCCEED);
	nested_advance_rip(vcpu);
	return (0);
}

/*
 * L1 INVEPT (previously not routed: it ended up in userland). All-context
 * empties the whole shadow EPT; single-context only the roots with the same
 * EPT12 base as the descriptor's EPTP (vmx_vept_invept). vmx_run
 * invalidates the shadow EPTP's TLB at the next entry into L2. Type not
 * advertised in the EPT cap exposed to L1 (bit 25 single, 26 all) ->
 * VMfail 28. The descriptor (m128) has the EPTP in its first 8 bytes.
 */
static int
nested_invept(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	uint32_t info = (uint32_t)n->exit_insn_info;
	uint64_t type, eptp = 0, cap = n->vmx_msr[0x48c - 0x480], rip, desc[2];
	sbintime_t t0;
	u_long ns;
	int wiped, kept;

	if (!n->vmxon) { vm_inject_ud(vcpu->vcpu); return (0); }
	type = nested_reg_operand(vcpu, (info >> 28) & 0xf);
	if (!((type == 1 && (cap & (1ULL << 25))) ||
	    (type == 2 && (cap & (1ULL << 26))))) {
		nested_vmx_result(vcpu, VMXERR_INVALID_OPERAND_TO_INVEPT_INVVPID);
		nested_advance_rip(vcpu);
		return (0);
	}
	/*
	 * #160: SDM INVEPT, for EVERY advertised type the m128 descriptor is
	 * read (a #PF is possible even with all-context); the EPTP is the first
	 * 8 bytes and matters only for single-context.
	 */
	switch (nested_operand_copy(vcpu, VM_PROT_READ, desc, sizeof(desc))) {
	case NOPND_OK:
		break;
	case NOPND_INJECTED:
		return (0);
	case NOPND_HOST_FATAL:
		return (nested_operand_fail(vcpu));
	case NOPND_CONTENDED:
		return (nested_operand_contended(vcpu));
	}
	nested_oprec_note(n, OPR_INVEPT, (uint32_t)type, desc[0]);
	if (type == 1) {
		eptp = desc[0];
		/* #162: EPTP that would make a VM entry fail -> VMfail 28, no
		 * invalidation (SDM INVEPT, single-context) */
		if (!nested_eptp_ok(cap, eptp)) {
			nested_vmx_result(vcpu,
			    VMXERR_INVALID_OPERAND_TO_INVEPT_INVVPID);
			nested_advance_rip(vcpu);
			return (0);
		}
	}
	t0 = sbinuptime();
	wiped = vmx_vept_invept(vcpu, type, eptp, &kept);
	n->diag_invept_seq++;
	n->diag_invept_tsc = rdtsc();
	n->diag_invept_kept = kept;
	n->diag_invept_wiped = wiped;
	n->diag_invept_type = type;
	n->diag_invept_eptp = eptp;
	ns = (u_long)sbttons(sbinuptime() - t0);
	atomic_add_long(&nested_invept_ns_sum, ns);
	if (ns > nested_invept_ns_max)
		nested_invept_ns_max = ns;		/* approximate: no CAS */
	vm_get_register(vcpu->vcpu, VM_REG_GUEST_RIP, &rip);
	SDT_PROBE6(vmm, vmx, nested, invept2, vcpu->vcpuid, rip,
	    n->current_vmcs12, (int)type, eptp,
	    (uint64_t)wiped | (uint64_t)kept << 16);
	vmm_stat_incr(vcpu->vcpu, type == 1 ? VMX_NESTED_INVEPT_SINGLE :
	    VMX_NESTED_INVEPT_ALL, 1);
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_VEPT_WIPED, wiped);
	SDT_PROBE4(vmm, vmx, nested, invept, vcpu->vcpuid, (int)type, eptp,
	    wiped);
	nested_vmx_result(vcpu, VMXR_SUCCEED);
	nested_advance_rip(vcpu);
	return (0);
}

/*
 * L2 EPT violation with shadow EPT, in the slow path (see nested_l2_exit).
 *  - VEPT_OK: shadow installed, restart in L2 on the same instruction;
 *  - VEPT_MMIO: L2 touches a device emulated by L1 -> normal bhyve
 *    emulation on L1's GPA (vm_run: VM_EXITCODE_INST_EMUL);
 *  - VEPT_HOSTDENY: EPT12 grants but L0 refuses -> fatal vCPU latch;
 *  - VEPT_VIOL / VEPT_MISCONF: reflected to L1 (reason 48 or 49). For the
 *    violation, qualification bits 5:3 are the permissions of L1's EPT,
 *    not the shadow's. The VMCS02 keeps the exit fields even after
 *    VMCLEAR/VMPTRLD.
 */
/* true if L1 intercepts L2's external interrupts (VMCS12 pin controls) */
bool
nested_l1_intercepts_extint(struct vmx_vcpu *vcpu)
{
	struct vmcs12_cache *c = nested_current_cache(vcpu->nested);

	return (c != NULL && (vmcs12_read_field(c, VMCS_PIN_BASED_CTLS) &
	    PINBASED_EXTINT_EXITING) != 0);
}

/*
 * Probe 9 (slow path ONLY, first 8 times): L2 EPT violation about to be
 * reflected to L1. Redoes in software the walk of L2's page tables for the
 * fault's GLA, reading them through EPT12 (the reference), and for every
 * table page compares the expected host page with the one the shadow EPT
 * points to (the one the hardware reads).
 * Windows 11 + Hyper-V: fetch fault with GPA 0 on a kernel RIP.
 */
static void
nested_probe_walk(struct vmx_vcpu *vcpu, int r, uint64_t l1gpa, uint64_t perm)
{
	struct vmx_nested *n = vcpu->nested;
	struct vm_guest_paging *pg = &n->ept_emul.u.inst_emul.paging;
	uint64_t gla = n->ept_emul.u.inst_emul.gla, tgpa, l1, pte, swgpa = 0;
	uint64_t exp, sh, *p;
	void *ck;
	int lvl, fault = 0, err;
	static int count;

	if (count >= 8)
		return;
	count++;
	err = vm_gla2gpa_nofault(vcpu->vcpu, pg, gla, VM_PROT_EXECUTE, &swgpa,
	    &fault);
	printf("nested_probe EPT-REFL#%d r=%d l2gpa=%#lx qual=%#lx gla=%#lx "
	    "cr3=%#lx mode=%d/%d l1gpa=%#lx perm=%#lx | sw gpa=%#lx err=%d "
	    "fault=%d\n", count, r, (u_long)n->ept_gpa, (u_long)n->ept_qual,
	    (u_long)gla, (u_long)pg->cr3, pg->cpu_mode, pg->paging_mode,
	    (u_long)l1gpa, (u_long)perm, (u_long)swgpa, err, fault);
	if (pg->paging_mode != PAGING_MODE_64)
		return;
	tgpa = pg->cr3 & 0x000ffffffffff000ULL;
	for (lvl = 3; lvl >= 0; lvl--) {
		if (vmx_vept_l1gpa(vcpu, tgpa, VM_PROT_READ, &l1) != 0) {
			printf("nested_probe   L%d table l2gpa=%#lx: EPT12 "
			    "does not map it\n", lvl + 1, (u_long)tgpa);
			return;
		}
		p = vm_gpa_hold(vcpu->vcpu, l1 & ~(uint64_t)PAGE_MASK,
		    PAGE_SIZE, VM_PROT_READ, &ck);
		if (p == NULL) {
			printf("nested_probe   L%d table l1gpa=%#lx not RAM\n",
			    lvl + 1, (u_long)l1);
			return;
		}
		exp = DMAP_TO_PHYS((vm_offset_t)p);
		pte = p[(gla >> (12 + 9 * lvl)) & 0x1ff];
		vm_gpa_release(ck);
		sh = vmx_vept_shadow_entry(vcpu, tgpa);
		printf("nested_probe   L%d table l2gpa=%#lx l1gpa=%#lx host "
		    "expected=%#lx shadow=%#lx%s pte=%#lx\n", lvl + 1,
		    (u_long)tgpa, (u_long)l1, (u_long)exp, (u_long)sh,
		    (sh != 0 && (sh & 0x000ffffffffff000ULL) != exp) ?
		    " <-- DIFFERS" : "", (u_long)pte);
		if ((pte & 1) == 0 || (lvl > 0 && (pte & 0x80) != 0))
			return;
		tgpa = pte & 0x000ffffffffff000ULL;
	}
}

/*
 * Session 1d: EPT violation found by L0's
 * EMULATOR (vmx_vept_ptp_write: A/D in an L2 page table on a page EPT12
 * does not grant for writing), delivered here by vmx_run before re-entering
 * L2. The L2 instruction has written nothing and has already restarted (rip
 * unchanged in the VMCS02). It is reflected with nested_reflect_to_l1's
 * SYNTHETIC branch: the hardware branch would copy GPA and linear address
 * from the VMCS02's last exit, which for a movsq from MMIO is the fault on
 * the SOURCE; here GPA and linear address are those of the table entry and
 * of the walk.
 */
static int
nested_ept_emul_reflect(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vm_exit *vmexit = vm_exitinfo(vcpu->vcpu);
	struct vmcs12_cache *c;
	uint64_t gpa = n->emu_viol_gpa, gla = n->emu_viol_gla;

	/*
	 * The caller has already checked in_l2 (emu_viol => in_l2: it is born
	 * only in L2 and lapses in nested_reflect_to_l1). GPA and linear
	 * address are copied here, the qualification goes into synth_qual
	 * BEFORE the reflection: nested_reflect_to_l1 clears emu_viol but does
	 * not touch its data.
	 *
	 * The VMCS12 must be checked BEFORE consuming the
	 * cause. With c == NULL nested_reflect_to_l1 exits without reflecting,
	 * and the rest of this function would give L1 a RIP that was never
	 * prepared. Unreachable: the current VMCS12 and the caches change only
	 * when emulating L1's VMXON/VMXOFF/VMCLEAR/VMPTRLD, never between the
	 * production (in L2, with c != NULL, vmx_vept_ptp_write) and this
	 * point. If it happened: no partial reflection; the VM powers off (as
	 * for a shadow VMCS error), the host stays intact, no panic.
	 */
	c = nested_current_cache(n);
	if (c == NULL || n->current_vmcs12 != n->emu_viol_vmcs12) {
		n->emu_viol = false;
		atomic_add_long(&nested_ept12_viol_emul_nocache, 1);
		vm_suspend(vcpu->vmx->vm, VM_SUSPEND_POWEROFF);
		return (0);
	}
	n->emu_viol = false;		/* consumed: ONE reflection only */
	VMPTRLD(vcpu->vmcs);			/* the VMCS02 */
	/* also a misconfiguration (reason 49, qualification 0) */
	vmexit->u.vmx.exit_reason = n->emu_viol_reason;
	n->synth = true;
	n->synth_qual = n->emu_viol_qual;
	n->synth_intr_info = 0;
	n->slow_reflect = true;
	nested_reflect_to_l1(vcpu, vmexit);
	n->slow_reflect = false;
	n->synth = false;
	n->synth_qual = 0;
	c = nested_current_cache(n);	/* unchanged by the reflection */
	if (c != NULL) {
		/* after the reflection, before the next entry into L1: the copy
		 * into the shadow VMCS happens at entry and reads the VMCS12 at
		 * that moment; the two fields are marked here too,
		 * without relying on nested_reflect_to_l1's global mark */
		vmcs12_write_field(c, VMCS_GUEST_PHYSICAL_ADDRESS, gpa);
		shvmcs_mark(n, c, VMCS_GUEST_PHYSICAL_ADDRESS);
		/* a misconfiguration does not report the linear address (SDM) */
		if (n->emu_viol_reason == EXIT_REASON_EPT_FAULT) {
			vmcs12_write_field(c, VMCS_GUEST_LINEAR_ADDRESS, gla);
			shvmcs_mark(n, c, VMCS_GUEST_LINEAR_ADDRESS);
		}
	}
	VMCLEAR(vcpu->vmcs01);			/* no active VMCS in the slow path */
	vm_set_register(vcpu->vcpu, VM_REG_GUEST_RIP, vmexit->rip);
	/* Count the reflection BUILT, not the attempt */
	atomic_add_long(n->emu_viol_reason == EXIT_REASON_EPT_FAULT ?
	    &nested_ept12_viol_emul_reflected :
	    &nested_ept12_misconf_emul_reflected, 1);
	return (0);
}

/*
 * Arm the diagnostic intercept in the CURRENT VMCS02. Only
 * if the VMCS12 wants no #PF at all (bit 14 at 0 with mask and match at 0:
 * then no #PF exits to L1), so the intercept takes nothing away from L1.
 */
static void
nested_diag_pf_arm(struct vmx_vcpu *vcpu)
{
	struct vmcs12_cache *c = nested_current_cache(vcpu->nested);

	vcpu->nested->diag_pf_armed = false;
	if (nested_diag_pf == 0 || c == NULL)
		return;
	if ((vmcs12_read_field(c, VMCS_EXCEPTION_BITMAP) & (1u << IDT_PF)) != 0 ||
	    vmcs12_read_field(c, VMCS_PF_ERROR_MASK) != 0 ||
	    vmcs12_read_field(c, VMCS_PF_ERROR_MATCH) != 0) {
		atomic_add_long(&nested_diag_pf_skipped, 1);
		return;
	}
	vmcs_write(VMCS_EXCEPTION_BITMAP,
	    (uint32_t)vmcs_read(VMCS_EXCEPTION_BITMAP) | (1u << IDT_PF));
	vmcs_write(VMCS_PF_ERROR_MASK, PGEX_I | PGEX_U);
	vmcs_write(VMCS_PF_ERROR_MATCH, PGEX_I);
	vcpu->nested->diag_pf_armed = true;
}

/*
 * Slow path (no active VMCS, outside the exit path's
 * critical section). State captured at the exit and walk of L2's tables for
 * the fault address: for each level the EXPECTED host page (L2 table
 * translated with EPT12, L1's view) against the one the SHADOW EPT02 points
 * to (the one the processor read). First 32 times.
 */
/* Copy the 16 context registers (rdi..r15, cr2) */
static void
nested_pfrec_gpr(struct vmx_vcpu *vcpu, uint64_t *g)
{
	struct vmxctx *x = &vcpu->ctx;

	g[0] = x->guest_rdi; g[1] = x->guest_rsi; g[2] = x->guest_rdx;
	g[3] = x->guest_rcx; g[4] = x->guest_r8; g[5] = x->guest_r9;
	g[6] = x->guest_rax; g[7] = x->guest_rbx; g[8] = x->guest_rbp;
	g[9] = x->guest_r10; g[10] = x->guest_r11; g[11] = x->guest_r12;
	g[12] = x->guest_r13; g[13] = x->guest_r14; g[14] = x->guest_r15;
	g[15] = x->guest_cr2;
}

/*
 * E0 (L2's state at the LAPIC MMIO exit; the VMCS02
 * is loaded, the reflection read the guest state without changing it) and
 * E1 (the same state just delivered to L1 in the VMCS12). Fills the vCPU's
 * current record and arms it for the next entry.
 */
static void
nested_pfrec_cap_e0(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct nested_pfrec *p = &n->pfst;
	struct vmcs12_cache *c = nested_current_cache(n);
	uint64_t rip;

	rip = vmcs_read(VMCS_GUEST_RIP);	/* L2's RIP (VMCS02, before the reflection) */
	n->pfrec_building = false;
	if (nested_diag_pfrec_rippage != 0 &&
	    (rip & ~(uint64_t)PAGE_MASK) != nested_diag_pfrec_rippage)
		return;
	memset(p, 0, sizeof(*p));
	p->vcpu = vcpu->vcpuid;
	p->seq = ++n->pfrec_seq;
	p->t0 = rdtsc();
	p->rip0 = rip;
	nested_mk2_episode(n, rip);
	p->cr3_0 = vmcs_read(VMCS_GUEST_CR3);
	p->gpa0 = n->ept_gpa;
	p->gla0 = vmcs_read(VMCS_GUEST_LINEAR_ADDRESS);
	p->qual0 = n->ept_qual;
	p->cr0_0 = vmcs_read(VMCS_GUEST_CR0);
	p->cr4_0 = vmcs_read(VMCS_GUEST_CR4);
	p->efer0 = vmcs_read(VMCS_GUEST_IA32_EFER);
	p->rflags0 = vmcs_read(VMCS_GUEST_RFLAGS);
	p->csar0 = (uint32_t)vmcs_read(VMCS_GUEST_CS_ACCESS_RIGHTS);
	p->ssar0 = (uint32_t)vmcs_read(VMCS_GUEST_SS_ACCESS_RIGHTS);
	p->intr0 = (uint32_t)vmcs_read(VMCS_GUEST_INTERRUPTIBILITY);
	p->act0 = (uint32_t)vmcs_read(VMCS_GUEST_ACTIVITY);
	p->idtv0 = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_INFO);
	p->idte0 = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_ERROR);
	p->ilen0 = (uint32_t)vmcs_read(VMCS_EXIT_INSTRUCTION_LENGTH);
	p->vmcs12_0 = n->current_vmcs12;
	{
		int w;

		for (w = 0; w < NESTED_E12W; w++) {
			p->e12_0[w] = n->e12w[w].ptr != NULL ? atomic_load_64(n->e12w[w].ptr) : ~0ULL;
			p->e12_egpa[w] = n->e12w[w].egpa;
			p->e12_lvl[w] = n->e12w[w].lvl;
		}
	}
	nested_pfrec_gpr(vcpu, p->gpr0);
	n->pfrec_eptp12 = c != NULL ? vmcs12_read_field(c, VMCS_EPTP) : 0;
	n->pfrec_building = true;
	/* The episode's slot in the per-VMCS12 table (critical section: simple writes only) */
	{
		struct nested_e0slot *s = NESTED_E0SLOT(n->current_vmcs12);
		int w;

		if (s->vmcs12 != n->current_vmcs12) {
			if (s->pending != 0)
				atomic_add_long(&nested_diag_e0tab_collisions, 1);
			s->run_rip = 0;
			s->run_len = 0;
		}
		atomic_store_rel_int(&s->pending, 0);
		s->vmcs12 = n->current_vmcs12;
		s->vcpu0 = vcpu->vcpuid;
		s->n0 = n;
		s->seq = p->seq;
		s->rip0 = p->rip0;
		s->cr3_0 = p->cr3_0;
		s->t0 = p->t0;
		s->ilen0 = p->ilen0;
		s->idtv0 = p->idtv0;
		s->t_cr3 = 0;
		for (w = 0; w < NESTED_E12W; w++)
			s->e12_0[w] = p->e12_0[w];
		atomic_store_rel_int(&s->pending, 1);
	}
}

static void
nested_pfrec_cap_e1(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct nested_pfrec *p = &n->pfst;
	struct vmcs12_cache *c = nested_current_cache(n);
	uint64_t eptp12 = p->c0.l2gpa;	/* saved at E0 */

	n->pfrec_building = false;
	p->t1 = rdtsc();
	if (c != NULL) {
		p->rip1 = vmcs12_read_field(c, VMCS_GUEST_RIP);
		p->gpa1 = vmcs12_read_field(c, VMCS_GUEST_PHYSICAL_ADDRESS);
		p->gla1 = vmcs12_read_field(c, VMCS_GUEST_LINEAR_ADDRESS);
		p->qual1 = vmcs12_read_field(c, VMCS_EXIT_QUALIFICATION);
		p->reason1 = vmcs12_read_field(c, VMCS_EXIT_REASON);
	}
	memcpy(p->gpr1, p->gpr0, sizeof(p->gpr1));	/* the GPRs do not change */
	/*
	 * The code walk (vm_gpa_hold may sleep) must NOT be done here: between
	 * VMPTRLD and VMCLEAR we are in a critical section. It is deferred
	 * until after the VMCLEAR in nested_ept_slow.
	 */
	(void)eptp12;
	n->pfrec_need_walk = true;
}

/*
 * At entry into L2, if an E0/E1 episode is armed
 * on this vCPU, look at what L1 is about to inject (VMCS12 ENTRY_INTR_INFO).
 * Valid #PF (vector 14) -> full E2 and record committed to a ring; fetch
 * and data kept separate. Otherwise the episode is closed "ok". Always
 * disarms. Called at entry (vm_gpa_hold may sleep).
 */
static void
nested_diag_pfrec_entry(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	struct vmx_nested *n = vcpu->nested, *n0;
	struct nested_e0slot *s;
	struct nested_pfrec *r;
	uint32_t info, err;
	uint64_t rip, cr3, eptp12;
	u_int slot, a, v, k, cnt, oi;
	int cls, migr, w, m;
	bool ev;

	/* The first entry with the episode's VMCS12, on any vCPU, closes it */
	s = NESTED_E0SLOT(n->current_vmcs12);
	if (s->vmcs12 != n->current_vmcs12 || s->pending == 0 ||
	    !atomic_cmpset_int(&s->pending, 1, 0))
		return;
	n0 = s->n0;
	migr = vcpu->vcpuid != s->vcpu0;
	info = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO);
	ev = (info & 0x80000000) != 0;
	rip = vmcs12_read_field(c, VMCS_GUEST_RIP);
	cr3 = vmcs12_read_field(c, VMCS_GUEST_CR3);
	cls = rip == s->rip0 + s->ilen0 ? 0 : rip == s->rip0 ? 2 : 1;
	atomic_add_long(cls == 0 ? (ev ? &nested_diag_e0c_ilen_ev : &nested_diag_e0c_ilen) :
	    cls == 1 ? (ev ? &nested_diag_e0c_other_ev : &nested_diag_e0c_other) :
	    (ev ? &nested_diag_e0c_stopped_ev : &nested_diag_e0c_stopped), 1);
	nested_e0_duration(s, cls, rdtsc());
	if (n0->diag_invept_tsc != 0 && s->t0 > n0->diag_invept_tsc)
		atomic_add_long(&nested_e0_invept[cls][nested_dur_class(s->t0 - n0->diag_invept_tsc)], 1);
	if (cls == 0 && !ev)
		nested_mk_entry(n);
	if (migr)
		atomic_add_long(cls == 0 ? (ev ? &nested_diag_e0c_ilen_ev_migr : &nested_diag_e0c_ilen_migr) :
		    cls == 1 ? (ev ? &nested_diag_e0c_other_ev_migr : &nested_diag_e0c_other_migr) :
		    (ev ? &nested_diag_e0c_stopped_ev_migr : &nested_diag_e0c_stopped_migr), 1);
	/* Mask of the watched entries absent at E0 */
	m = 0;
	for (w = 0; w < NESTED_E12W; w++)
		if (s->e12_0[w] != ~0ULL && (s->e12_0[w] & 0x7) == 0)
			m |= 1 << w;
	if (cls == 0 && !ev)
		atomic_add_long(&nested_e0_mask[0][m], 1);
	else if (cls == 2)
		atomic_add_long(&nested_e0_mask[ev ? 2 : 1][m], 1);
	/* Series of stuck episodes without an event on the same rip0 (the same VMCS12 does not run on two vCPUs at once) */
	if (cls == 2 && !ev && s->run_len > 0 && s->run_rip == s->rip0) {
		s->run_len++;
	} else {
		if (s->run_len > 0)
			atomic_add_long(&nested_e0_runs[MIN(s->run_len, 4) - 1], 1);
		s->run_len = (cls == 2 && !ev) ? 1 : 0;
		s->run_rip = s->rip0;
	}
	/* Anomalous records, slots reserved per class; the pfst is that of the E0 vCPU */
	if ((cls == 1 || (cls == 2 && !ev)) && nested_diag_oprec != 0 &&
	    (a = atomic_fetchadd_int(&nested_pfrec_anom_n[cls == 2], 1)) < NESTED_ANOM_MAX) {
		r = &nested_pfrec_anom[cls == 2][a];
		memcpy(r, &n0->pfst, sizeof(*r));
		r->done = 0;
		r->kind = 2 + (cls == 2);
		r->info2 = info;
		r->t2 = rdtsc();
		r->rip_next = rip;
		r->cr3_2 = cr3;
		r->migr = migr;
		r->vcpu_close = vcpu->vcpuid;
		r->pfst_stale = r->seq != s->seq;
		for (w = 0; w < NESTED_E12W; w++)
			r->e12_2[w] = n0->e12w[w].ptr != NULL ? atomic_load_64(n0->e12w[w].ptr) : ~0ULL;
		nested_oprec_copy(n, r);
		atomic_store_rel_int(&r->done, 1);
	}
	/* A #PF matches the emulation only with the RIP stuck and the same CR3 */
	if ((info & 0x800007ff) != 0x8000030e || cls != 2 || cr3 != s->cr3_0) {
		if ((info & 0x800007ff) == 0x8000030e)
			atomic_add_long(&nested_diag_pfrec_pf_excluded, 1);
		else
			atomic_add_long(ev ? &nested_diag_pfrec_other : &nested_diag_pfrec_ok, 1);
		/* One normal episode every N, for comparison */
		if (cls == 0 && nested_diag_oprec != 0 && nested_diag_oprec_every != 0 &&
		    ++n->oprec_ok % nested_diag_oprec_every == 0 &&
		    atomic_cmpset_int(&nested_pfrec_norm_busy, 0, 1)) {
			atomic_store_rel_int(&nested_pfrec_norm.done, 0);
			memcpy(&nested_pfrec_norm, &n0->pfst, sizeof(nested_pfrec_norm));
			nested_pfrec_norm.kind = 1;
			nested_pfrec_norm.t2 = rdtsc();
			nested_pfrec_norm.info2 = info;
			nested_pfrec_norm.rip2 = nested_pfrec_norm.rip_next = rip;
			nested_pfrec_norm.cr3_2 = cr3;
			nested_pfrec_norm.migr = migr;
			nested_pfrec_norm.vcpu_close = vcpu->vcpuid;
			nested_pfrec_norm.pfst_stale = nested_pfrec_norm.seq != s->seq;
			nested_oprec_copy(n, &nested_pfrec_norm);
			atomic_store_rel_int(&nested_pfrec_norm.done, 1);
			atomic_store_rel_int(&nested_pfrec_norm_busy, 0);
		}
		return;
	}
	/* the emulation's #PF: full record (pfst of the E0 vCPU, E2 from this vCPU) */
	err = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_EXCEPTION_ERROR);
	atomic_add_long((err & PGEX_I) ? &nested_diag_pfrec_pf_fetch :
	    &nested_diag_pfrec_pf_data, 1);
	eptp12 = vmcs12_read_field(c, VMCS_EPTP);
	slot = atomic_fetchadd_int(&nested_pfrec_n, 1) % NESTED_PFREC_MAX;
	r = &nested_pfrecs[slot];
	atomic_store_rel_int(&r->done, 0);
	memcpy(r, &n0->pfst, sizeof(*r));
	r->done = 0;
	r->kind = 0;
	r->migr = migr;
	r->vcpu_close = vcpu->vcpuid;
	r->pfst_stale = r->seq != s->seq;
	r->rip_next = rip;
	r->t2 = rdtsc();
	r->info2 = info;
	r->err2 = err;
	r->cr2_2 = vcpu->ctx.guest_cr2;	/* CR2 that L1 prepares for L2 */
	r->rip2 = rip;
	r->cr3_2 = cr3;
	nested_pfrec_gpr(vcpu, r->gpr2);
	vmx_vept_diag_code(vcpu, eptp12, cr3, rip, &r->c2);
	r->inv_seq = n0->diag_invept_seq;
	r->inv_tsc = n0->diag_invept_tsc;
	r->inv_type = n0->diag_invept_type;
	r->inv_eptp = n0->diag_invept_eptp;
	r->inv_kept = n0->diag_invept_kept;
	r->inv_wiped = n0->diag_invept_wiped;
	for (w = 0; w < NESTED_E12W; w++)
		r->e12_2[w] = n0->e12w[w].ptr != NULL ? atomic_load_64(n0->e12w[w].ptr) : ~0ULL;
	nested_oprec_copy(n0, r);	/* the E0 vCPU's ring */
	/*
	 * The rings of all vCPUs, read while the others keep writing (a half-written entry is
	 * possible and harmless: this is diagnostics). The TSC is the same on all host CPUs.
	 */
	{
		struct vm *vm = vcpu->vmx->vm;
		struct vcpu *ov;
		struct vmx_vcpu *ox;

		for (v = 0; v < NESTED_ALLV && v < vm_get_maxcpus(vm); v++) {
			nested_pfrec_all_n[slot][v] = 0;
			if ((ov = vm_vcpu(vm, v)) == NULL || (ox = ov->cookie) == NULL ||
			    ox->nested == NULL)
				continue;
			oi = ox->nested->oprec_i;
			cnt = MIN(oi, NESTED_OPREC_N);
			for (k = 0; k < cnt; k++)
				nested_pfrec_all[slot][v][k] =
				    ox->nested->oprec[(oi - cnt + k) % NESTED_OPREC_N];
			nested_pfrec_all_n[slot][v] = cnt;
		}
	}
	atomic_store_rel_int(&r->done, 1);
}

static void
nested_diag_pfinj_note(struct vmx_vcpu *vcpu, struct vmcs12_cache *c)
{
	uint32_t info, err;
	uint64_t cr2, rip, cr3, eptp12, pag;
	static int printed;

	info = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO);
	if ((info & 0x800007ff) != 0x8000030e)
		return;
	atomic_add_long(&nested_diag_pfinj_all, 1);
	err = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_EXCEPTION_ERROR);
	if ((err & PGEX_I) == 0)
		return;
	atomic_add_long(&nested_diag_pfinj_fetch, 1);
	if (printed >= 16)
		return;
	printed++;
	cr2 = vcpu->ctx.guest_cr2;	/* the CR2 that L1 prepared for L2 */
	rip = vmcs12_read_field(c, VMCS_GUEST_RIP);
	cr3 = vmcs12_read_field(c, VMCS_GUEST_CR3);
	eptp12 = vmcs12_read_field(c, VMCS_EPTP);
	printf("nested_diag_pfinj #%d vcpu%d err=%#x cr2=%#lx | L2: rip=%#lx "
	    "cr3=%#lx cr0=%#lx cr4=%#lx efer=%#lx rfl=%#lx intr=%#lx act=%#lx "
	    "eptp12=%#lx\n", printed, vcpu->vcpuid, err, (u_long)cr2,
	    (u_long)rip, (u_long)cr3,
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_CR0),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_CR4),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_IA32_EFER),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_RFLAGS),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_INTERRUPTIBILITY),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_ACTIVITY), (u_long)eptp12);
	printf("nested_diag_pfinj #%d   previous reflected exit: reason=%#lx "
	    "qual=%#lx gpa=%#lx gla=%#lx idtv=%#lx/%#lx exit_intr=%#lx/%#lx "
	    "ilen=%#lx entry=%#lx exit=%#lx\n", printed,
	    (u_long)vmcs12_read_field(c, VMCS_EXIT_REASON),
	    (u_long)vmcs12_read_field(c, VMCS_EXIT_QUALIFICATION),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_PHYSICAL_ADDRESS),
	    (u_long)vmcs12_read_field(c, VMCS_GUEST_LINEAR_ADDRESS),
	    (u_long)vmcs12_read_field(c, VMCS_IDT_VECTORING_INFO),
	    (u_long)vmcs12_read_field(c, VMCS_IDT_VECTORING_ERROR),
	    (u_long)vmcs12_read_field(c, VMCS_EXIT_INTR_INFO),
	    (u_long)vmcs12_read_field(c, VMCS_EXIT_INTR_ERRCODE),
	    (u_long)vmcs12_read_field(c, VMCS_EXIT_INSTRUCTION_LENGTH),
	    (u_long)vmcs12_read_field(c, VMCS_ENTRY_CTLS),
	    (u_long)vmcs12_read_field(c, VMCS_EXIT_CTLS));
	/*
	 * 64-bit mode from the "IA-32e mode guest" entry control, not from
	 * GUEST_IA32_EFER: Hyper-V uses neither LOAD_EFER nor SAVE_EFER for
	 * its guests and that field stays a never-loaded value (0x801 seen
	 * with a 64-bit L2): the old guard skipped
	 * exactly the table comparison that was needed.
	 */
	if ((vmcs12_proc2(c) & PROCBASED2_ENABLE_EPT) == 0 ||
	    (vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_GUEST_LMA) == 0 ||
	    (vmcs12_read_field(c, VMCS_GUEST_CR4) & CR4_LA57) != 0)
		return;
	pag = vmx_vept_diag_walk(vcpu, eptp12, cr3, cr2, "cr2");
	if ((rip & ~(uint64_t)PAGE_MASK) != (cr2 & ~(uint64_t)PAGE_MASK))
		pag = vmx_vept_diag_walk(vcpu, eptp12, cr3, rip, "rip");
	/* This vCPU's last INVEPT and snapshot */
	printf("nested_diag_pfinj #%d   L1's last INVEPT on vcpu%d: #%lu, "
	    "%lu us ago (roots kept=%d emptied=%d)\n", printed,
	    vcpu->vcpuid, (u_long)vcpu->nested->diag_invept_seq,
	    vcpu->nested->diag_invept_tsc == 0 ? 0UL :
	    (u_long)((rdtsc() - vcpu->nested->diag_invept_tsc) * 1000000 /
	    tsc_freq), vcpu->nested->diag_invept_kept,
	    vcpu->nested->diag_invept_wiped);
	if (pag != 0)
		vmx_vept_diag_keepstate(vcpu, eptp12, pag);
}

static void
nested_diag_pf_walk(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vm_guest_paging pg;
	uint64_t gla = n->diag_pf_qual, tgpa, l1, pte, exp, sh, swgpa = 0, *p;
	void *ck;
	int lvl, fault = 0, err, count;
	static int count_fbsd, count_others;

	/*
	 * Under Hyper-V the root partition (Windows) is also an L2, with
	 * pageable kernel code: its supervisor fetch #PFs are legitimate. Up to
	 * 32 events in the FreeBSD kernel (from KERNBASE 0xffffffff80000000)
	 * and at most 4 of the others are printed; the counters count
	 * everything.
	 */
	if (n->diag_pf_rip >= 0xffffffff80000000ULL) {
		if (count_fbsd >= 32)
			return;
		count = ++count_fbsd;
	} else {
		if (count_others >= 4)
			return;
		count = 1000 + ++count_others;
	}
	pg.cr3 = n->diag_pf_cr3;
	pg.cpl = (n->diag_pf_ss_ar >> 5) & 3;
	pg.cpu_mode = (n->diag_pf_efer & EFER_LMA) ? CPU_MODE_64BIT :
	    CPU_MODE_PROTECTED;
	pg.paging_mode = (n->diag_pf_cr4 & CR4_LA57) ? PAGING_MODE_64_LA57 :
	    PAGING_MODE_64;
	err = vm_gla2gpa_nofault(vcpu->vcpu, &pg, gla, VM_PROT_EXECUTE, &swgpa,
	    &fault);
	printf("nested_diag_pf #%d vcpu%d rip=%#lx cr2=%#lx ec=%#x idtv=%#x "
	    "cpl=%d cr0=%#lx cr3=%#lx cr4=%#lx efer=%#lx | vista L1: gpa=%#lx "
	    "err=%d fault=%d\n", count, vcpu->vcpuid, (u_long)n->diag_pf_rip,
	    (u_long)gla, n->diag_pf_ec, n->diag_pf_idtv, pg.cpl,
	    (u_long)n->diag_pf_cr0, (u_long)n->diag_pf_cr3,
	    (u_long)n->diag_pf_cr4, (u_long)n->diag_pf_efer, (u_long)swgpa, err,
	    fault);
	if ((n->diag_pf_efer & EFER_LMA) == 0 || (n->diag_pf_cr4 & CR4_LA57))
		return;
	tgpa = n->diag_pf_cr3 & 0x000ffffffffff000ULL;
	for (lvl = 3; lvl >= 0; lvl--) {
		if (vmx_vept_l1gpa(vcpu, tgpa, VM_PROT_READ, &l1) != 0) {
			printf("nested_diag_pf   L%d table l2gpa=%#lx: EPT12 "
			    "does not map it\n", lvl + 1, (u_long)tgpa);
			return;
		}
		p = vm_gpa_hold(vcpu->vcpu, l1 & ~(uint64_t)PAGE_MASK,
		    PAGE_SIZE, VM_PROT_READ, &ck);
		if (p == NULL) {
			printf("nested_diag_pf   L%d table l1gpa=%#lx not RAM\n",
			    lvl + 1, (u_long)l1);
			return;
		}
		exp = DMAP_TO_PHYS((vm_offset_t)p);
		pte = p[(gla >> (12 + 9 * lvl)) & 0x1ff];
		vm_gpa_release(ck);
		sh = vmx_vept_shadow_entry(vcpu, tgpa);
		printf("nested_diag_pf   L%d table l2gpa=%#lx l1gpa=%#lx host "
		    "atteso=%#lx shadow=%#lx%s pte=%#lx P=%d U=%d NX=%d\n",
		    lvl + 1, (u_long)tgpa, (u_long)l1, (u_long)exp, (u_long)sh,
		    (sh != 0 && (sh & 0x000ffffffffff000ULL) != exp) ?
		    " <-- DIFFERS" : "", (u_long)pte, (int)(pte & 1),
		    (int)((pte >> 2) & 1), (int)(pte >> 63));
		if ((pte & 1) == 0 || (lvl > 0 && (pte & 0x80) != 0))
			return;
		tgpa = pte & 0x000ffffffffff000ULL;
	}
}

static int
nested_ept_slow(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vm_exit *vmexit = vm_exitinfo(vcpu->vcpu);
	struct vmcs12_cache *c;
	uint64_t l1gpa = 0, perm = 0;
	int r;

	r = vmx_vept_fault(vcpu, n->ept_gpa, n->ept_qual, &l1gpa, &perm);
	if (r == VEPT_OK) {
		atomic_add_long(&nested_ept02_faults_l0, 1);
		return (0);
	}
	if (r == VEPT_MMIO && (n->ept_qual & 0x3) != 0 &&
	    (n->ept_qual & 0x180) == 0x180) {
		/* data read/write from a linear address (like
		 * ept_emulation_fault for L1) */
		vmexit->u.inst_emul = n->ept_emul.u.inst_emul;
		vmexit->u.inst_emul.gpa = l1gpa;
		vmexit->exitcode = VM_EXITCODE_INST_EMUL;
		vmexit->inst_length = 0;
		atomic_add_long(&nested_ept_mmio_emulated, 1);
		return (0);
	}
	if (r == VEPT_MMIO || r == VEPT_HOSTDENY) {
		/*
		 * VEPT_HOSTDENY: EPT12 grants but L0 refuses (L1 page unwired, or
		 * its host protection forbids the access). Same fail-stop.
		 *
		 * #135 Phase C. EPT12 GRANTS (vmx_vept_fault has already compared the access with the permissions) but the
		 * L1-GPA has no backing in L0 and the access is not emulatable data (table walk, bit 8 = 0; fetch; no
		 * GLA). It used to fall into the reflection below: an INVENTED reason 48, with the qualification
		 * rewritten from the RWX permissions . Now: no reflection, fatal vCPU
		 * latch, its own counter (RFL counts only real violations again). This is a fail-stop, not support for
		 * L2 tables on MMIO. No VMCS is loaded here (we leave before the VMPTRLD below); the exitcode cannot
		 * stay VM_EXITCODE_NESTED with an error (KASSERT in vm_run).
		 */
		atomic_add_long(&nested_vept_mmio_unemulable, 1);
		SDT_PROBE5(vmm, vmx, nested, veptunemul, vcpu->vcpuid, n->ept_gpa,
		    n->ept_qual, l1gpa, vmexit->rip);
		vmexit->exitcode = VM_EXITCODE_BOGUS;
		vmexit->inst_length = 0;
		return (vm_fatal_latch(vcpu->vcpu, EFAULT, VM_FATAL_NESTED_VEPT,
		    vmexit->rip, n->ept_gpa, 0, NULL, 0, VM_FATAL_V_GPA));
	}
	atomic_add_long(r == VEPT_MISCONF ? &nested_ept12_misconf_reflected :
	    &nested_ept12_viol_reflected, 1);
	if ((c = nested_current_cache(n)) != NULL)
		SDT_PROBE6(vmm, vmx, nested, veptrefl, vcpu->vcpuid,
		    vmcs12_read_field(c, VMCS_EPTP), n->ept_gpa, n->ept_qual, r,
		    vmcs12_read_field(c, VMCS_HOST_RIP));
	if (__predict_false(vmx_nested_probe == 9))
		nested_probe_walk(vcpu, r, l1gpa, perm);
	VMPTRLD(vcpu->vmcs);			/* the VMCS02 */
	/*
	 * E0, L2's state at the LAPIC MMIO exit, BEFORE
	 * the reflection (afterwards, the VMCS02's GUEST_RIP is already L1's).
	 * Only for a write to the LAPIC page and with L2's RIP in the watched
	 * page.
	 */
	if (__predict_false(nested_diag_pfrec != 0) && (n->ept_qual & 0x2) != 0 &&
	    (n->ept_gpa & ~0xfffUL) == 0xfee00000UL)
		nested_pfrec_cap_e0(vcpu);
	vmexit->u.vmx.exit_reason = (r == VEPT_MISCONF) ?
	    EXIT_REASON_EPT_MISCONFIG : EXIT_REASON_EPT_FAULT;
	n->slow_reflect = true;
	nested_reflect_to_l1(vcpu, vmexit);
	n->slow_reflect = false;
	/* E1: the same state now in the VMCS12, plus the code walk; arm */
	if (__predict_false(nested_diag_pfrec != 0) && n->pfrec_building)
		nested_pfrec_cap_e1(vcpu);
	c = nested_current_cache(n);
	if (c != NULL) {
		uint64_t q = (r == VEPT_MISCONF) ? 0 :
		    ((n->ept_qual & ~0x38ULL) | ((perm & 0x7) << 3));

		/* Like KVM, bits 0-5, 7, 8 and 12; no 6, 9-11, 13 and above */
		if (r != VEPT_MISCONF && vcpu->vmx->nested_qualkvm)
			q &= 0x11bfULL;
		vmcs12_write_field(c, VMCS_EXIT_QUALIFICATION, q);
		if (r != VEPT_MISCONF)
			nested_q48_count((n->ept_gpa & ~0xfffUL) == 0xfee00000UL ? 0 : 1, q);
	}
	VMCLEAR(vcpu->vmcs01);			/* no active VMCS in the slow path */
	/*
	 * Now outside the critical section (the VMCLEAR
	 * did critical_exit) sleeping is allowed: code walk at L2's RIP captured
	 * in E0, bytes from L1's page and from EPT02.
	 */
	if (__predict_false(nested_diag_pfrec != 0) && n->pfrec_need_walk) {
		int w;

		n->pfrec_need_walk = false;
		n->e12w_reval++;
		/* EPT12 entries at a fixed pointer, once per EPTP12 and L2-GPA */
		for (w = 0; w < NESTED_E12W; w++) {
			if (nested_diag_e12w_gpa[w] == 0) {
				n->e12w[w].ptr = NULL;
				continue;
			}
			if (n->e12w[w].ptr != NULL && n->e12w[w].eptp12 == n->pfrec_eptp12 &&
			    n->e12w[w].l2gpa == nested_diag_e12w_gpa[w] &&
			    n->e12w[w].lvl == 0 &&		/* Branch not yet populated */
			    (n->e12w_reval & 4095) != 0)	/* revalidate every 4096 passes */
				continue;
			if (n->e12w[w].ptr != NULL && n->e12w[w].eptp12 == n->pfrec_eptp12 &&
			    n->e12w[w].l2gpa == nested_diag_e12w_gpa[w]) {
				uint64_t old = n->e12w[w].egpa;
				volatile uint64_t *np;

				np = vmx_vept_ept12_entry_ptr(vcpu, n->pfrec_eptp12,
				    nested_diag_e12w_gpa[w], &n->e12w[w].egpa, &n->e12w[w].lvl);
				if (np != NULL && n->e12w[w].egpa != old)
					atomic_add_long(&nested_diag_e12w_stale, 1);
				n->e12w[w].ptr = np;
				continue;
			}
			n->e12w[w].eptp12 = n->pfrec_eptp12;
			n->e12w[w].l2gpa = nested_diag_e12w_gpa[w];
			n->e12w[w].ptr = vmx_vept_ept12_entry_ptr(vcpu, n->pfrec_eptp12,
			    nested_diag_e12w_gpa[w], &n->e12w[w].egpa, &n->e12w[w].lvl);
		}
		if (nested_diag_pfrec_e0walk != 0)
			vmx_vept_diag_code(vcpu, n->pfrec_eptp12, n->pfst.cr3_0,
			    n->pfst.rip0, &n->pfst.c0);
		atomic_add_long(&nested_diag_pfrec_e0, 1);
		n->pfrec_armed = true;
	}
	vm_set_register(vcpu->vcpu, VM_REG_GUEST_RIP, vmexit->rip);
	return (0);
}

/*
 * Nested slow path (op vmmops_nested_exit): dispatch on the VMX instruction
 * that caused the exit, with the vCPU FROZEN. VMLAUNCH/VMRESUME,
 * VMREAD/VMWRITE and VMCALL are not here yet: #UD for now.
 */
/*
 * #162 R8: in VMX non-root an L1 VMX instruction exits to L0 BEFORE the
 * checks the SDM makes after the VM exit: "ELSIF in VMX non-root operation
 * THEN VM exit; ELSIF CPL > 0 THEN #GP(0)". Previously only VMXON redid
 * them: at CPL 3 L1 could execute VMPTRLD, VMWRITE, VMLAUNCH... (KVM:
 * nested_vmx_check_permission). Here, before shvmcs_pull, the operand and
 * the VMCS12: "not in VMX operation" -> #UD, then CPL > 0 -> #GP(0); no
 * VMfail, RIP unchanged (the injection restarts the instruction). L2 exits
 * reflected to L1 have already returned (restart_only). VMXON has its own
 * rules (#UD for CR4.VMXE, #GP at CPL > 0 even outside VMX, then VMfail in
 * VMX root) and stays in its handler; VMCALL is not a VMX management
 * instruction.
 *
 * The CPL read here is that of THIS exit (V4) because two conditions hold,
 * which must be kept in any future change:
 *  1. vmx.c captures exit_paging (vmx_paging_info) at EVERY exit with one of
 *     the reasons below, and that exit leaves vmx_run as VM_EXITCODE_NESTED,
 *     unhandled: no other exit can overwrite the capture before getting
 *     here;
 *  2. L2 exits are already diverted to L1 (or restart_only) before the
 *     guard: when L2 runs the capture describes L2, and it does not get here.
 *
 * Stage 10, K6 (like KVM handle_invept/handle_invvpid): INVEPT and INVVPID
 * not exposed to L1 (secondary control "enable EPT"/"enable VPID" not
 * allowed, or INVEPT capability bit 20 / INVVPID bit 32 off in the virtual
 * VMX MSRs) give #UD BEFORE the CPL check. Today L0 exposes both
 * (vmx_nested_init_msrs): a defense for future configurations.
 */
static bool
nested_inv_exposed(struct vmx_nested *n, uint32_t reason)
{
	uint64_t ctl2 = n->vmx_msr[0x48b - 0x480] >> 32, cap = n->vmx_msr[0x48c - 0x480];

	if (reason == EXIT_REASON_INVEPT)
		return ((ctl2 & PROCBASED2_ENABLE_EPT) != 0 && (cap & (1ULL << 20)) != 0);
	return ((ctl2 & PROCBASED2_ENABLE_VPID) != 0 && (cap & (1ULL << 32)) != 0);
}

static bool
nested_insn_guard(struct vmx_vcpu *vcpu, uint32_t reason)
{
	switch (reason) {
	case EXIT_REASON_VMCLEAR:
	case EXIT_REASON_VMLAUNCH:
	case EXIT_REASON_VMPTRLD:
	case EXIT_REASON_VMPTRST:
	case EXIT_REASON_VMREAD:
	case EXIT_REASON_VMRESUME:
	case EXIT_REASON_VMWRITE:
	case EXIT_REASON_VMXOFF:
	case EXIT_REASON_INVEPT:
	case EXIT_REASON_INVVPID:
		break;
	default:
		return (false);
	}
	if ((reason == EXIT_REASON_INVEPT || reason == EXIT_REASON_INVVPID) &&
	    !nested_inv_exposed(vcpu->nested, reason)) {
		vm_inject_ud(vcpu->vcpu);		/* before the CPL */
		return (true);
	}
	if (!vcpu->nested->vmxon) {
		vm_inject_ud(vcpu->vcpu);
		return (true);
	}
	if (vcpu->nested->exit_paging.cpl != 0) {	/* L1's CPL, captured at the exit (vmx_cpl) */
		vm_inject_gp(vcpu->vcpu);
		return (true);
	}
	return (false);
}

int
vmx_nested_exit(void *vcpui)
{
	struct vmx_vcpu *vcpu = vcpui;
	struct vm_exit *vmexit = vm_exitinfo(vcpu->vcpu);
	uint32_t reason = vmexit->u.vmx.exit_reason & 0xffff;

	SDT_PROBE1(vmm, vmx, nested, slowpath, vcpu);
	vmm_stat_incr(vcpu->vcpu, VMX_NESTED_SLOWPATH, 1);
	if (vcpu->nested != NULL)		/* Mk amplifier */
		nested_mk_path_slow(vcpu->nested);
	if (vcpu->nested != NULL)		/* Mk2 */
		nested_mk2_path_slow(vcpu->nested, reason);
	if (vcpu->nested != NULL)
		nested_stats_flush(vcpu);

	/*
	 * L0's mapping generation changed -> all shadow roots are emptied
	 * here, where sleeping is allowed, before anything else. vmx_run exits
	 * on purpose (vept_memgen_pending) if it notices before an entry into
	 * L2: then there is nothing else to do, restart.
	 */
	if (vcpu->nested != NULL && vcpu->nested->vept_keep) {
		vmx_vept_memgen_sync(vcpu);
		if (vcpu->nested->vept_memgen_pending) {
			vcpu->nested->vept_memgen_pending = false;
			return (0);
		}
	}

	/* Session 1d: EPT12 violation found by the emulator, delivered by
	 * vmx_run before re-entering L2. Outside L2 (invariant violated:
	 * emu_viol is born only in L2 and lapses with the exit to L1) it is
	 * discarded and the other pending items continue, without returning: a
	 * return here would skip restart_only and ept_pending */
	if (vcpu->nested != NULL && vcpu->nested->emu_viol) {
		if (vcpu->nested->in_l2)
			return (nested_ept_emul_reflect(vcpu));
		vcpu->nested->emu_viol = false;
		atomic_add_long(&nested_ept12_viol_emul_stale, 1);
	}

	/* Diagnostic walk of an intercepted #PF, then
	 * re-enter L2 (the intercept is already removed for ONE entry) */
	if (vcpu->nested != NULL && vcpu->nested->diag_pf_pending) {
		vcpu->nested->diag_pf_pending = false;
		if (vcpu->nested->in_l2)
			nested_diag_pf_walk(vcpu);
		return (0);
	}

	/* L2 exit already reflected to L1 in vmx_exit_process: here vmx_run
	 * only has to be restarted. The exit reason is L2's (e.g. VMCALL):
	 * passing it to the switch below would inject a #UD into L1. */
	if (vcpu->nested != NULL && vcpu->nested->restart_only) {
		vcpu->nested->restart_only = false;
		return (0);
	}
	/* L2 EPT violation with shadow EPT, deferred here by the fast path */
	if (vcpu->nested != NULL && vcpu->nested->ept_pending) {
		vcpu->nested->ept_pending = false;
		return (nested_ept_slow(vcpu));
	}

	/* #162 R8: VMX not active and CPL > 0, before any effect */
	if (vcpu->nested != NULL && nested_insn_guard(vcpu, reason))
		return (0);

	/*
	 * Shadow VMCS: handlers that consume the VMCS12 first
	 * take back the RW fields L1 may have written in hardware. Emulated
	 * VMREAD/VMWRITE touch only non-RW fields (RW fields do not exit).
	 */
	switch (reason) {
	case EXIT_REASON_VMXOFF:
	case EXIT_REASON_VMCLEAR:
	case EXIT_REASON_VMPTRLD:
	case EXIT_REASON_VMLAUNCH:
	case EXIT_REASON_VMRESUME:
		/* error: no handler, the VM is already suspended; the next
		 * vmx_run does not enter (vmx_shvmcs_enter) */
		if (vcpu->nested != NULL && shvmcs_pull(vcpu) != 0)
			return (0);
		break;
	default:
		break;
	}
	switch (reason) {
	case EXIT_REASON_VMXON:		return (nested_vmxon(vcpu));
	case EXIT_REASON_VMXOFF:	return (nested_vmxoff(vcpu));
	case EXIT_REASON_VMCLEAR:	return (nested_vmclear(vcpu));
	case EXIT_REASON_VMPTRLD:	return (nested_vmptrld(vcpu));
	case EXIT_REASON_VMPTRST:	return (nested_vmptrst(vcpu));
	case EXIT_REASON_VMREAD:	return (nested_vmread(vcpu));
	case EXIT_REASON_VMWRITE:	return (nested_vmwrite(vcpu));
	case EXIT_REASON_VMLAUNCH:	return (nested_vmlaunch(vcpu, false));
	case EXIT_REASON_VMRESUME:	return (nested_vmlaunch(vcpu, true));
	case EXIT_REASON_INVVPID:	return (nested_invvpid(vcpu));
	case EXIT_REASON_INVEPT:	return (nested_invept(vcpu));
	default:
		vm_inject_ud(vcpu->vcpu);
		return (0);
	}
}

/*
 * Prepare a cache entry's VMCS02 page: allocate if needed, write
 * the revision ID, VMCLEAR, then the FIXED host state via vmcs_init_host()
 * on the page made current. The PER-CPU host fields (TR/GDTR/GS base) and
 * HOST_CR3 are written by the caller at entry into L2. On return no
 * VMCS is current: the caller reloads what it needs.
 */
int
vmx_nested_vmcs02_setup(struct vmcs12_cache *c)
{
	struct vmcs *v;
	int error;

	if (c->vmcs02 == NULL)
		c->vmcs02 = malloc_aligned(sizeof(struct vmcs), PAGE_SIZE,
		    M_VMX_NESTED, M_WAITOK | M_ZERO);
	v = (struct vmcs *)c->vmcs02;
	v->identifier = vmx_revision();
	if ((error = vmclear(v)) != 0)
		return (error);
	VMPTRLD(v);
	error = vmcs_init_host();
	VMCLEAR(v);
	return (error);
}

/* adjust_ctl: make a control valid on the hardware (must-be-1 in the low
 * dword, allowed-1 in the high dword of the capability MSR). Like KVM/ACRN. */
static uint32_t
nested_adjust_ctl(uint32_t desired, u_int msr)
{
	uint64_t cap = rdmsr(msr);
	return ((desired | (uint32_t)cap) & (uint32_t)(cap >> 32));
}

/*
 * Compose the VMCS02 from the VMCS12. The VMCS02 must ALREADY be
 * current (VMPTRLD by the caller, T2.4). Reads the VMCS12 from the software
 * store; writes the VMCS02 with vmwrite. The line-by-line mapping of the composition
 * is in docs/nested/T2.3.md (to be reviewed).
 */
int
nested_compose_vmcs02(struct vmx_vcpu *vcpu)
{
	struct vmx_nested *n = vcpu->nested;
	struct vmx_vcpu *x = vcpu;
	struct vmcs12_cache *c;
	uint32_t pin, proc, proc2, exitc, entryc, excbmp;
	uint64_t g_cr0, g_cr4, m12cr0, m12cr4;
	int i;
	/* guest state copied explicitly (no hw shadowing) */
	static const uint32_t gstate[] = {
		VMCS_GUEST_ES_SELECTOR, VMCS_GUEST_CS_SELECTOR,
		VMCS_GUEST_SS_SELECTOR, VMCS_GUEST_DS_SELECTOR,
		VMCS_GUEST_FS_SELECTOR, VMCS_GUEST_GS_SELECTOR,
		VMCS_GUEST_LDTR_SELECTOR, VMCS_GUEST_TR_SELECTOR,
		VMCS_GUEST_ES_LIMIT, VMCS_GUEST_CS_LIMIT, VMCS_GUEST_SS_LIMIT,
		VMCS_GUEST_DS_LIMIT, VMCS_GUEST_FS_LIMIT, VMCS_GUEST_GS_LIMIT,
		VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_TR_LIMIT,
		VMCS_GUEST_GDTR_LIMIT, VMCS_GUEST_IDTR_LIMIT,
		VMCS_GUEST_ES_ACCESS_RIGHTS, VMCS_GUEST_CS_ACCESS_RIGHTS,
		VMCS_GUEST_SS_ACCESS_RIGHTS, VMCS_GUEST_DS_ACCESS_RIGHTS,
		VMCS_GUEST_FS_ACCESS_RIGHTS, VMCS_GUEST_GS_ACCESS_RIGHTS,
		VMCS_GUEST_LDTR_ACCESS_RIGHTS, VMCS_GUEST_TR_ACCESS_RIGHTS,
		VMCS_GUEST_ES_BASE, VMCS_GUEST_CS_BASE, VMCS_GUEST_SS_BASE,
		VMCS_GUEST_DS_BASE, VMCS_GUEST_FS_BASE, VMCS_GUEST_GS_BASE,
		VMCS_GUEST_LDTR_BASE, VMCS_GUEST_TR_BASE,
		VMCS_GUEST_GDTR_BASE, VMCS_GUEST_IDTR_BASE,
		VMCS_GUEST_CR3, VMCS_GUEST_DR7, VMCS_GUEST_RSP, VMCS_GUEST_RIP,
		VMCS_GUEST_RFLAGS, VMCS_GUEST_PENDING_DBG_EXCEPTIONS,
		VMCS_GUEST_IA32_SYSENTER_CS, VMCS_GUEST_IA32_SYSENTER_ESP,
		VMCS_GUEST_IA32_SYSENTER_EIP, VMCS_GUEST_IA32_DEBUGCTL,
		VMCS_GUEST_IA32_PAT, VMCS_GUEST_IA32_EFER,
		VMCS_GUEST_INTERRUPTIBILITY, VMCS_GUEST_ACTIVITY,
		/* with EPT and PAE paging the CPU takes the PDPTEs from here */
		VMCS_GUEST_PDPTE0, VMCS_GUEST_PDPTE1,
		VMCS_GUEST_PDPTE2, VMCS_GUEST_PDPTE3,
	};

	c = nested_current_cache(n);
	if (c == NULL)
		return (EINVAL);

	/* --- Pin-based: VMCS12 U {ext-int, NMI exiting}; posted = 0;
	 *     preemption timer ONLY if L1 asks for it --- */
	pin = (uint32_t)vmcs12_read_field(c, VMCS_PIN_BASED_CTLS);
	pin |= PINBASED_EXTINT_EXITING | PINBASED_NMI_EXITING;
	pin = nested_adjust_ctl(pin, MSR_VMX_TRUE_PINBASED_CTLS);
	pin &= ~PINBASED_POSTED_INTERRUPT;
	/*
	 * L1's preemption timer (previously always off: kvm-unit-tests
	 * 'preemption timer' looped forever waiting for exit 52). It counts at
	 * the real frequency: we expose the host's IA32_VMX_MISC rate to L1.
	 * The initial value is the VMCS12's.
	 */
	if ((vmcs12_read_field(c, VMCS_PIN_BASED_CTLS) &
	    PINBASED_PREMPTION_TIMER) == 0) {
		pin &= ~PINBASED_PREMPTION_TIMER;
		n->preempt_on = false;
	} else
	{
		/*
		 * ABSOLUTE deadline (host TSC), like KVM: the hardware timer
		 * stops while L0 handles an L2 exit, but L2's TSC advances;
		 * without correction the timer expired late by all the time
		 * spent in L0 (kvm-unit-tests vmx_preemption_timer_expiry_test,
		 * 'Last stored guest TSC < TSC deadline', intermittent). vmx_run
		 * rewrites the remainder at every re-entry
		 * (nested_preempt_refresh).
		 */
		uint64_t val = vmcs12_read_field(c, VMCS_PREEMPTION_TIMER_VALUE);

		n->preempt_rate = (int)(n->vmx_msr[0x485 - 0x480] & 0x1f);
		n->preempt_deadline = rdtsc() + (val << n->preempt_rate);
		n->preempt_on = true;
		vmwrite(VMCS_PREEMPTION_TIMER_VALUE, val);
	}
	vmwrite(VMCS_PIN_BASED_CTLS, pin);
	n->imm_armed = false;		/* pin controls just rewritten from the VMCS12 */

	/* --- Primary proc: VMCS12 U L0 requirements; I/O bitmaps=0, TPR shadow=0;
	 *     HLT = VMCS12 ONLY (not inherited from the VMCS01) --- */
	proc = (uint32_t)vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS);
	proc |= PROCBASED_IO_EXITING | PROCBASED_MSR_BITMAPS |
	    PROCBASED_MWAIT_EXITING | PROCBASED_MONITOR_EXITING |
	    PROCBASED_SECONDARY_CONTROLS | PROCBASED_CR8_LOAD_EXITING |
	    PROCBASED_CR8_STORE_EXITING;
	proc = nested_adjust_ctl(proc, MSR_VMX_TRUE_PROCBASED_CTLS);
	proc &= ~(PROCBASED_IO_BITMAPS | PROCBASED_USE_TPR_SHADOW);
	/*
	 * L1's TPR shadow (like KVM): the VMCS02 uses L1's SAME virtual-APIC
	 * page (its host page: guest memory is wired) and its threshold; the
	 * hardware virtualizes L2's CR8 on the VTPR and the "TPR below
	 * threshold" exits (43) go to L1. CR8 exits stay only if L1 asks for
	 * them. Previously the TPR shadow was always removed and L2's CR8 was
	 * emulated on L1's REAL TPR: Windows 11 + Hyper-V, the root partition
	 * raised IRQL to 15 (mov cr8, rdx=0xf) and Hyper-V's vlapic stayed at
	 * TPR 0xf0, deaf to every interrupt (DTrace: zero
	 * vlapic_set_intr_ready; CPU 1 never started).
	 * Without TPR shadow in the VMCS12 the emulation on L1's TPR remains:
	 * that is the right semantics (L2 touches L1's "physical" TPR).
	 */
	{
		uint32_t p12 = (uint32_t)vmcs12_read_field(c,
		    VMCS_PRI_PROC_BASED_CTLS);
		/* host page computed by nested_vmlaunch BEFORE the VMPTRLD:
		 * we are in a critical section here, no vm_gpa_hold */
		uint64_t hpa = (p12 & PROCBASED_USE_TPR_SHADOW) ?
		    n->vapic_hpa : 0;

		if (hpa != 0) {
			proc |= PROCBASED_USE_TPR_SHADOW;
			proc &= ~(PROCBASED_CR8_LOAD_EXITING |
			    PROCBASED_CR8_STORE_EXITING);
			proc |= p12 & (PROCBASED_CR8_LOAD_EXITING |
			    PROCBASED_CR8_STORE_EXITING);
			vmwrite(VMCS_VIRTUAL_APIC, hpa);
			vmwrite(VMCS_TPR_THRESHOLD,
			    vmcs12_read_field(c, VMCS_TPR_THRESHOLD) & 0xf);
		}
	}
	/* if L1 has a pending event of its own, turn on window exiting
	 * so L2 exits soon and the window is reflected to L1. */
	{
		int vec;
		struct vlapic *vl = vm_lapic(x->vcpu);
		if (vlapic_pending_intr(vl, &vec))
			proc |= PROCBASED_INT_WINDOW_EXITING;
		if (vm_nmi_pending(x->vcpu))
			proc |= PROCBASED_NMI_WINDOW_EXITING;
	}
	vmwrite(VMCS_PRI_PROC_BASED_CTLS, proc);

	/* --- Secondary proc: EPT=1, VPID=1, shadowing=0, APIC-virt=0 --- */
	/*
	 * L1's secondary controls only if it activated them (bit 31 of the
	 * primary controls) and only those we expose to it: otherwise the
	 * VMCS12 field must be ignored (SDM) and may hold junk. It used to be
	 * always copied into the VMCS02 (where secondary controls are always on
	 * for L0's EPT): with junk such as the mode-based execute control, L2
	 * took execute EPT violations in a continuous loop, 264,000/s
	 * (vmx_guest_state_area_test, DTrace: vm_fault at 0x40a000 type 4, no
	 * reflection).
	 */
	proc2 = 0;
	if (vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
	    PROCBASED_SECONDARY_CONTROLS)
		proc2 = (uint32_t)vmcs12_proc2(c) &
		    (uint32_t)(n->vmx_msr[0x48b - 0x480] >> 32);
	proc2 |= PROCBASED2_ENABLE_EPT | PROCBASED2_ENABLE_VPID;
	proc2 = nested_adjust_ctl(proc2, MSR_VMX_PROCBASED_CTLS2);
	if (n->vpid02_off)		/* safe fallback */
		proc2 &= ~PROCBASED2_ENABLE_VPID;
	proc2 &= ~(PROCBASED2_VMCS_SHADOWING |
	    PROCBASED2_VIRTUALIZE_APIC_ACCESSES |
	    PROCBASED2_VIRTUALIZE_X2APIC_MODE |
	    PROCBASED2_APIC_REGISTER_VIRTUALIZATION |
	    PROCBASED2_VIRTUAL_INTERRUPT_DELIVERY);
	/*
	 * L1's "virtualize APIC accesses" (nested_apic_access): the request is
	 * read from the VMCS12 (nested_l1_wants_apicacc), not from proc2
	 * already merged with L0's controls. nested_vmlaunch guarantees an
	 * APIC-access page in RAM and, if L1 uses the TPR shadow, its
	 * virtual-APIC page reproduced above; otherwise it stopped the VM
	 * before getting here. No fallback: either the control as L1 asked for
	 * it, or nothing.
	 */
	if (nested_l1_wants_apicacc(n, c) && n->apicacc_hpa != 0) {
		proc2 |= PROCBASED2_VIRTUALIZE_APIC_ACCESSES;
		vmwrite(VMCS_APIC_ACCESS, n->apicacc_hpa);
		atomic_add_long(&nested_apicacc_entries, 1);
	}
	vmwrite(VMCS_SEC_PROC_BASED_CTLS, proc2);

	/* --- Exit controls: L0's --- */
	/*
	 * PAT. bhyve never touches the real PAT (L1 runs with the host's PAT),
	 * so exit_ctls has no LOAD_PAT. But here the entry into L2 ALWAYS
	 * loaded it from the VMCS12: without LOAD_PAT on exit the host kept L2's
	 * PAT (kvm-unit-tests 'null': GUEST_PAT never written = 0 = all UC) ->
	 * extremely slow host, "frozen", USB down. Now:
	 *  - on exit the host PAT is ALWAYS reloaded (HOST_IA32_PAT is the
	 *    right one, vmcs_init_host);
	 *  - on entry L2's PAT is loaded only if L1 asks for it;
	 *  - L2's PAT is saved on exit only if L1 asks for it.
	 */
	exitc = exit_ctls | VM_EXIT_LOAD_PAT;
	if (vmcs12_read_field(c, VMCS_EXIT_CTLS) & VM_EXIT_SAVE_PAT)
		exitc |= VM_EXIT_SAVE_PAT;
	/*
	 * With the preemption timer active the remainder is ALWAYS saved: for
	 * L1 the exits handled by L0 do not exist, so at re-entry into L2 the
	 * countdown must resume where it was. It is passed to L1 only if L1
	 * asks for it (reflection).
	 */
	exitc &= ~VM_EXIT_SAVE_PREEMPTION_TIMER;
	if (pin & PINBASED_PREMPTION_TIMER)
		exitc |= VM_EXIT_SAVE_PREEMPTION_TIMER;
	exitc = nested_adjust_ctl(exitc, MSR_VMX_TRUE_EXIT_CTLS);
	vmwrite(VMCS_EXIT_CTLS, exitc);

	/* --- Entry controls: IA-32e mode guest = VMCS12; load EFER/dbg=1.
	 *     Never load PAT: L2's PAT is virtual like L1's
	 *     (guest_msrs[IDX_MSR_PAT], set in nested_vmlaunch) --- */
	entryc = (uint32_t)vmcs12_read_field(c, VMCS_ENTRY_CTLS) &
	    VM_ENTRY_GUEST_LMA;
	entryc |= VM_ENTRY_LOAD_DEBUG_CONTROLS | VM_ENTRY_LOAD_EFER;
	entryc = nested_adjust_ctl(entryc, MSR_VMX_TRUE_ENTRY_CTLS);
	entryc &= ~(VM_ENTRY_INTO_SMM | VM_ENTRY_DEACTIVATE_DUAL_MONITOR);
	vmwrite(VMCS_ENTRY_CTLS, entryc);

	/* --- Exception bitmap: VMCS12 U L0's bitmap (#MC, vec30, #DB) --- */
	excbmp = (uint32_t)vmcs12_read_field(c, VMCS_EXCEPTION_BITMAP) |
	    x->cap.exc_bitmap;
	vmwrite(VMCS_EXCEPTION_BITMAP, excbmp);
	vmwrite(VMCS_PF_ERROR_MASK, vmcs12_read_field(c, VMCS_PF_ERROR_MASK));
	vmwrite(VMCS_PF_ERROR_MATCH, vmcs12_read_field(c, VMCS_PF_ERROR_MATCH));
	/* diagnostic intercept (off by default) */
	vcpu->nested->diag_pf_rearm = false;
	nested_diag_pf_arm(vcpu);

	/* --- CR0/CR4: masks (mask12), read shadow (VMCS12), guest with the
	 *     host's fixed bits applied --- */
	m12cr0 = vmcs12_read_field(c, VMCS_CR0_MASK);
	m12cr4 = vmcs12_read_field(c, VMCS_CR4_MASK);
	vmwrite(VMCS_CR0_MASK, m12cr0);
	vmwrite(VMCS_CR4_MASK, m12cr4);
	vmwrite(VMCS_CR0_SHADOW, vmcs12_read_field(c, VMCS_CR0_SHADOW));
	vmwrite(VMCS_CR4_SHADOW, vmcs12_read_field(c, VMCS_CR4_SHADOW));
	g_cr0 = (vmcs12_read_field(c, VMCS_GUEST_CR0) | cr0_ones_mask) &
	    ~cr0_zeros_mask;
	g_cr4 = (vmcs12_read_field(c, VMCS_GUEST_CR4) | cr4_ones_mask) &
	    ~cr4_zeros_mask;
	vmwrite(VMCS_GUEST_CR0, g_cr0);
	vmwrite(VMCS_GUEST_CR4, g_cr4);

	/* --- rest of the guest state copied explicitly --- */
	for (i = 0; i < (int)nitems(gstate); i++)
		vmwrite(gstate[i], vmcs12_read_field(c, gstate[i]));
	/*
	 * Without "load IA32_EFER" in the VMCS12, L2's EFER does NOT come from
	 * the VMCS12 (SDM 26.3.2.1): it stays L1's, with LMA = IA-32e mode
	 * guest and, if CR0.PG, also LME. The VMCS02 loads EFER anyway: the
	 * VMCS12's GUEST_EFER used to end up there and the hardware refused the
	 * entry (vmx_guest_state_area_test, 'VM-Exit failure on vmresume').
	 */
	if ((vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_LOAD_EFER) == 0) {
		uint64_t e = n->l1_efer & ~(EFER_LMA | EFER_LME);

		if (vmcs12_read_field(c, VMCS_ENTRY_CTLS) & VM_ENTRY_GUEST_LMA) {
			e |= EFER_LMA;
			if (vmcs12_read_field(c, VMCS_GUEST_CR0) & CR0_PG)
				e |= EFER_LME;
		}
		vmwrite(VMCS_GUEST_IA32_EFER, e);
	}
	if (n->pdpte_mem) {			/* PAE without EPT12: from memory */
		vmwrite(VMCS_GUEST_PDPTE0, n->pdpte[0]);
		vmwrite(VMCS_GUEST_PDPTE1, n->pdpte[1]);
		vmwrite(VMCS_GUEST_PDPTE2, n->pdpte[2]);
		vmwrite(VMCS_GUEST_PDPTE3, n->pdpte[3]);
	}
	/* Without load debug controls in the VMCS12, L2's DR7/DEBUGCTL are
	 * the ones L1 had (kvm-unit-tests 'debug controls'). */
	if ((vmcs12_read_field(c, VMCS_ENTRY_CTLS) &
	    VM_ENTRY_LOAD_DEBUG_CONTROLS) == 0) {
		vmwrite(VMCS_GUEST_DR7, n->l1_dr7);
		vmwrite(VMCS_GUEST_IA32_DEBUGCTL, n->l1_debugctl);
	}

	/* --- EPTP, VPID, MSR bitmap, TSC offset, liste MSR, link pointer --- */
	/* EPTP: shadow EPT se VMCS12 usa EPT, altrimenti EPTP01. */
	if (vmcs12_proc2(c) &
	    PROCBASED2_ENABLE_EPT)
		vmwrite(VMCS_EPTP, vmx_vept_eptp(vcpu));
	else
		vmwrite(VMCS_EPTP, x->vmx->eptp);
	/* separate VPID02 for l2, so the TLB does not alias with l1 */
	vmwrite(VMCS_VPID, n->vpid02_off ? 0 : n->vpid2);
	/* HOST_RSP: in the VMCS01 vmx_init writes it ONCE (&vcpu->ctx, the
	 * stack on which vmx_exit_guest saves the guest registers);
	 * vmcs_init_host does not touch it, so in the VMCS02 it was 0 -> at
	 * the first exit from L2 the host restarted with RSP=0 -> triple fault. */
	vmwrite(VMCS_HOST_RSP, (u_long)&x->ctx);
	/* MSR bitmap: merge of L0 | L1 */
	nested_compose_msr_bitmap(x, c);
	/*
	 * TSC offset = L0's offset for L1 + L1's offset for L2 (if L1 uses
	 * it). Previously only the second: L2 saw the host's TSC, not L1's
	 * (kvm-unit-tests rdtsc_vmexit_diff_test). The TSC offsetting control
	 * must be on if the offset is not zero.
	 */
	{
		uint64_t off = n->l1_tsc_offset;

		if (vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS) &
		    PROCBASED_TSC_OFFSET)
			off += vmcs12_read_field(c, VMCS_TSC_OFFSET);
		vmwrite(VMCS_TSC_OFFSET, off);
		if (off != 0)
			vmwrite(VMCS_PRI_PROC_BASED_CTLS,
			    vmcs_read(VMCS_PRI_PROC_BASED_CTLS) |
			    PROCBASED_TSC_OFFSET);
	}
	/* MSR lists at 0 (applied in software in the slow path). */
	vmwrite(VMCS_EXIT_MSR_STORE_COUNT, 0);
	vmwrite(VMCS_EXIT_MSR_LOAD_COUNT, 0);
	vmwrite(VMCS_ENTRY_MSR_LOAD_COUNT, 0);
	vmwrite(VMCS_LINK_POINTER, ~0UL);

	/* Event to inject into L2 requested by L1 (VMCS12): info, error code
	 * and instruction length (software interrupts/exceptions). The
	 * reflection clears the valid bit at every exit, as the hardware does. */
	vmwrite(VMCS_ENTRY_INTR_INFO, vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO));
	vmwrite(VMCS_ENTRY_EXCEPTION_ERROR,
	    vmcs12_read_field(c, VMCS_ENTRY_EXCEPTION_ERROR));
	vmwrite(VMCS_ENTRY_INST_LENGTH,
	    vmcs12_read_field(c, VMCS_ENTRY_INST_LENGTH));

	c->control_dirty = false;
	SDT_PROBE5(vmm, vmx, nested, compose, vcpu,
	    vmcs12_read_field(c, VMCS_ENTRY_INTR_INFO),
	    vmcs12_read_field(c, VMCS_PIN_BASED_CTLS),
	    vmcs12_read_field(c, VMCS_PRI_PROC_BASED_CTLS),
	    (vmcs12_read_field(c, VMCS_GUEST_RFLAGS) << 32) |
	    (vmcs12_read_field(c, VMCS_GUEST_INTERRUPTIBILITY) & 0xffffffff));
	SDT_PROBE1(vmm, vmx, nested, enter_l2, vcpu);
	return (0);
}

/*
 * MANDATORY safety check before every VMLAUNCH/VMRESUME on the VMCS02.
 * Only caller: right before vmx_enter_guest. The VMCS02 must be
 * current. Returns 0 if it is safe to enter.
 */
int
nested_vmcs02_check(struct vmx_vcpu *vcpu)
{
	uint32_t pin, proc, proc2;
	uint64_t link;

	pin   = (uint32_t)vmcs_read(VMCS_PIN_BASED_CTLS);
	proc  = (uint32_t)vmcs_read(VMCS_PRI_PROC_BASED_CTLS);
	proc2 = (uint32_t)vmcs_read(VMCS_SEC_PROC_BASED_CTLS);
	link  = vmcs_read(VMCS_LINK_POINTER);

	/* L0's requirements present */
	if ((pin & (PINBASED_EXTINT_EXITING | PINBASED_NMI_EXITING)) !=
	    (PINBASED_EXTINT_EXITING | PINBASED_NMI_EXITING))
		return (EINVAL);
	if ((pin & PINBASED_POSTED_INTERRUPT) != 0)
		return (EINVAL);
	if ((proc & PROCBASED_SECONDARY_CONTROLS) == 0)
		return (EINVAL);
	/* unconditional I/O and NO I/O bitmaps */
	if ((proc & PROCBASED_IO_EXITING) == 0 ||
	    (proc & PROCBASED_IO_BITMAPS) != 0)
		return (EINVAL);
	/* HLT NOT inherited from the VMCS01: L0 must not force it here.
	 * (If present, it must come from the VMCS12; we cannot tell them apart
	 * afterwards, so this is only a reminder for review.) */
	/* shadowing off, EPT on, link pointer ~0 */
	if ((proc2 & PROCBASED2_VMCS_SHADOWING) != 0)
		return (EINVAL);
	if ((proc2 & (PROCBASED2_VIRTUALIZE_X2APIC_MODE |
	    PROCBASED2_APIC_REGISTER_VIRTUALIZATION |
	    PROCBASED2_VIRTUAL_INTERRUPT_DELIVERY)) != 0)
		return (EINVAL);
	if ((proc2 & PROCBASED2_ENABLE_EPT) == 0)
		return (EINVAL);
	if (((uint32_t)vmcs_read(VMCS_EXIT_CTLS) & VM_EXIT_LOAD_PAT) == 0)
		return (EINVAL);
	/* HOST_RSP 0 made the first L2 exit resume the host at address 0. */
	if (vmcs_read(VMCS_HOST_RSP) == 0)
		return (EINVAL);
	if (link != ~0UL)
		return (EINVAL);
	return (0);
}
