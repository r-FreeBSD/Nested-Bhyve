/*-
 * Copyright (C) 2021-2022 Intel Corporation.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Derived from projectacrn/acrn-hypervisor (hypervisor/arch/x86/guest:
 * nested.h, vept.h). ACRN's header and 3-clause license are retained.
 *
 * Copyright (c) 2026 Marietto.
 *
 * Constants for vmm's nested VMX virtualization (nested plan v2, task
 * T1.1). Only architectural #defines (Intel SDM vol. 3C) and the encodings
 * used by the VMCS12 cache taken from ACRN nested.h. No types, no
 * dependencies: include this header after <machine/vmm.h> and "vmcs.h".
 */
#ifndef _VMX_NESTED_H_
#define	_VMX_NESTED_H_

/*
 * "Shadow VMCS" indicator: bit 31 of the first dword (VMCS revision ID)
 * of the VMCS02 page. It must be set before the page is used as a shadow,
 * and always preceded by a VMCLEAR (SDM 25.11.3; ACRN nested.c:1051-1065).
 */
#define	VMX_VMCS_SHADOW_BIT		(1U << 31)

/*
 * Numbers of the VMX MSRs exposed to L1 that are not already in
 * specialreg.h under another name. Guarded to avoid duplicate definitions.
 */
#ifndef IA32_VMX_MISC
#define	IA32_VMX_MISC			0x485
#endif
#ifndef IA32_VMX_VMCS_ENUM
#define	IA32_VMX_VMCS_ENUM		0x48A
#endif
#ifndef IA32_VMX_VMFUNC
#define	IA32_VMX_VMFUNC			0x491
#endif

/*
 * VMX instruction error codes (SDM vol. 3C, "VM Instruction Error
 * Numbers"). Used by VMfailValid().
 */
#define	VMXERR_VMCALL_IN_VMX_ROOT		1
#define	VMXERR_VMCLEAR_INVALID_ADDRESS		2
#define	VMXERR_VMCLEAR_VMXON_POINTER		3
#define	VMXERR_VMLAUNCH_NONCLEAR_VMCS		4
#define	VMXERR_VMRESUME_NONLAUNCHED_VMCS	5
#define	VMXERR_VMRESUME_AFTER_VMXOFF		6
#define	VMXERR_ENTRY_INVALID_CONTROL_FIELD	7
#define	VMXERR_ENTRY_INVALID_HOST_STATE		8
#define	VMXERR_VMPTRLD_INVALID_ADDRESS		9
#define	VMXERR_VMPTRLD_VMXON_POINTER		10
#define	VMXERR_VMPTRLD_INCORRECT_REVISION	11
#define	VMXERR_UNSUPPORTED_VMCS_COMPONENT	12
#define	VMXERR_VMWRITE_READ_ONLY_COMPONENT	13
#define	VMXERR_VMXON_IN_VMX_ROOT		15
#define	VMXERR_ENTRY_INVALID_EXECUTIVE_VMCS	16
#define	VMXERR_ENTRY_NONLAUNCHED_EXECUTIVE	17
#define	VMXERR_ENTRY_EXECUTIVE_VMCS_PTR		18
#define	VMXERR_VMCALL_NONCLEAR_VMCS		19
#define	VMXERR_VMCALL_INVALID_EXIT_FIELD	20
#define	VMXERR_VMCALL_INCORRECT_MSEG_REVISION	22
#define	VMXERR_VMXOFF_UNDER_DUAL_MONITOR	23
#define	VMXERR_VMCALL_INVALID_SMM_MONITOR	24
#define	VMXERR_ENTRY_INVALID_VM_CONTROL_SMM	25
#define	VMXERR_ENTRY_MOV_SS_BLOCKING		26
#define	VMXERR_INVALID_OPERAND_TO_INVEPT_INVVPID 28

/* Maximum size of the per-vCPU VMCS12 cache (entries), §T1.3. */
#define	VMX_NESTED_MAX_VMCS12			4

/* Outcome of a VMX instruction in L1's RFLAGS (SDM 31.2). */
#define	VMXR_SUCCEED	0	/* VMsucceed: all flags 0 */

/* "No VMCS12" GPA for cache entries and for current_vmcs12. */
#define	VMCS12_GPA_NONE		(~0ULL)
/* Number of virtual VMX MSRs exposed to L1: 0x480..0x491. */
#define	VMX_NESTED_NMSR		(0x491 - 0x480 + 1)

#ifdef _KERNEL
#include <sys/malloc.h>
#include <machine/vmm.h>
#include <machine/vmm_instruction_emul.h>

MALLOC_DECLARE(M_VMX_NESTED);

/* vmx.c helpers exposed for nested. */
uint64_t vmx_get_guest_reg(struct vmx_vcpu *vcpu, int ident);
void	vmx_set_guest_reg(struct vmx_vcpu *vcpu, int ident, uint64_t regval);
int	vmx_getdesc(void *vcpui, int reg, struct seg_desc *desc);
void	vmx_paging_info(struct vm_guest_paging *paging);
enum vm_cpu_mode vmx_cpu_mode(void);

/* Controls/masks required by L0 (vmx.c), to compose the VMCS02. */
extern uint32_t pinbased_ctls, procbased_ctls, procbased_ctls2;
extern uint32_t exit_ctls, entry_ctls;
extern uint64_t cr0_ones_mask, cr0_zeros_mask, cr4_ones_mask, cr4_zeros_mask;
int	nested_compose_vmcs02(struct vmx_vcpu *vcpu);
int	nested_vmcs02_check(struct vmx_vcpu *vcpu);
bool	nested_l2_exit(struct vmx_vcpu *vcpu, struct vm_exit *vmexit);
/*
 * Shadow VMCS, called from vmx_run with interrupts off and
 * the VMCS of the next entry current. vmx_shvmcs_enter: true = error, do NOT
 * enter (synchronous fail-closed); the caller leaves vmx_run
 * as for a suspend. nested_sh_entry_after_fault counts entries made with an
 * error already recorded: it must stay 0.
 */
bool	vmx_shvmcs_enter(struct vmx_vcpu *vcpu);
void	vmx_shvmcs_run_end(struct vmx_vcpu *vcpu);
/* vpid_track (vmx.c): VPID01 and VMCS01 host fields on the current CPU,
 * from the L2->L1 exit inside vmx_run */
void	vmx_vpid01_resume(struct vmx_vcpu *vcpu);
void	vmx_vpid_defer_request(struct vmx_vcpu *vcpu);
bool	vmx_vpid_is_unique(uint16_t vpid);
/*
 * VPID02 invalidation requests, counter semantics:
 * vpid02_req = requests received; vpid02_req_coalesced = arrived while one
 * was already pending (merged); vpid02_req_satisfied = pending requests
 * consumed by an INVVPID(VPID02) executed on the CPU entering L2, whatever
 * its cause; vpid02_req_dropped = pending when the nested state was
 * destroyed. Invariant: req = coalesced + satisfied + dropped + pending now
 * (0 or 1 per live nested vCPU).
 */
extern u_long vpid02_req, vpid02_req_coalesced, vpid02_req_satisfied,
    vpid02_req_dropped;
extern u_long vmcs02_host_write_compose;
extern u_long nested_sh_entry_after_fault;
/* vmx_vept_fault outcomes */
#define	VEPT_OK		0	/* shadow installed */
#define	VEPT_VIOL	1	/* EPT violation to reflect to L1 */
#define	VEPT_MISCONF	2	/* EPT misconfiguration to reflect to L1 */
#define	VEPT_MMIO	3	/* L1 MMIO: emulation in L0 */
#define	VEPT_HOSTDENY	4	/* EPT12 grants, L0 refuses: fail-stop, never reflected */
/* bits 3-6 of an EPT entry (memtype, IPAT), returned by ept12_translate in *perm */
#define	VEPT_PERM_ATTR	(EPT_PG_MEMORY_TYPE(7) | EPT_PG_IGNORE_PAT)
/*
 * Records E0/E1/E2 of the
 * same episode "L2 LAPIC MMIO exit -> #PF requested by L1". They are
 * COPIED into preallocated memory and printed later (sysctl), off the
 * critical path. vept_diag_code: silent walk of the code at L2's RIP using
 * L2's page tables read from L1 memory (Hyper-V's view), and 16 bytes read
 * both from the EPT02 shadow page (the CPU's view) and from L1.
 */
struct vept_diag_code {
	uint64_t	pte[4];		/* L2's PML4..PT entries read from L1 */
	uint64_t	l2gpa;		/* final code page (L2-GPA) */
	uint64_t	l1gpa, perm;	/* EPT12 viva */
	uint64_t	shadow;		/* current EPT02 leaf */
	uint64_t	hpa_l1;		/* HPA of the L1 page (vm_gpa_hold) */
	int		r, fail_lvl, nbytes, ok_l1, ok_sh;
	uint8_t		b_l1[16], b_sh[16];
};
/*
 * Diagnostics: one L1 VMX operation (or one reflection to L1)
 * in the recorder's per-vCPU ring (nested_diag_oprec).
 */
#define	NESTED_OPREC_N	256
struct nested_oprec {
	uint64_t	tsc;
	uint64_t	val;		/* value returned/written, address, qual */
	uint32_t	field;		/* VMCS field, INVEPT/INVVPID type, reason */
	uint16_t	type;		/* OPR_* in vmx_nested.c */
	uint16_t	cpu;		/* Physical CPU of the operation */
	uint64_t	e12;		/* The code's EPT12 entry at that instant */
};
/* Watched EPT12 entries at a fixed pointer, rings of all vCPUs */
#define	NESTED_E12W	3
#define	NESTED_ALLV	8
struct nested_pfrec {
	volatile int	done;
	int		vcpu;
	int		kind;		/* 0 = #PF injected, 1 = normal episode */
	uint64_t	seq;		/* sequence number of the vCPU's E0 exits */
	uint64_t	t0, rip0, cr3_0, gpa0, gla0, qual0, gpr0[16];
	struct vept_diag_code c0;
	uint64_t	t1, rip1, gpa1, gla1, qual1, reason1, gpr1[16];
	uint64_t	t2, cr2_2, rip2, cr3_2, gpr2[16];
	uint32_t	info2, err2;
	struct vept_diag_code c2;
	uint64_t	inv_seq, inv_tsc, inv_type, inv_eptp;
	int		inv_kept, inv_wiped;
	/* E0 from the VMCS02, in addition to rip/cr3/gpa/gla/qual */
	uint64_t	cr0_0, cr4_0, efer0, rflags0;
	uint32_t	csar0, ssar0, intr0, act0, idtv0, idte0, ilen0;
	u_int		ops_n;		/* ring copied at freeze time */
	struct nested_oprec ops[NESTED_OPREC_N];
	/* The episode's VMCS12; watched EPT12 entries at E0 and E2 */
	uint64_t	vmcs12_0;
	uint64_t	e12_0[NESTED_E12W], e12_2[NESTED_E12W], e12_egpa[NESTED_E12W];
	int		e12_lvl[NESTED_E12W];
	uint64_t	rip_next;	/* RIP at the next entry (classification d) */
	/* Closed on another vCPU; E0 vCPU's pfst rewritten meanwhile */
	int		migr, pfst_stale, vcpu_close;
};

int	vmx_vept_fault(struct vmx_vcpu *vcpu, uint64_t l2gpa, uint64_t qual,
	    uint64_t *l1gpa, uint64_t *perm);			/* slow path */
uint64_t vmx_vept_shadow_entry(struct vmx_vcpu *vcpu, uint64_t l2gpa);
void	vmx_vept_diag_keepstate(struct vmx_vcpu *vcpu, uint64_t eptp12,
	    uint64_t l2gpa);
int	vmx_vept_diag_code(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t cr3,
	    uint64_t gla, struct vept_diag_code *o);
uint64_t *vmx_vept_ept12_entry_ptr(struct vmx_vcpu *vcpu, uint64_t eptp12,
	    uint64_t l2gpa, uint64_t *egpa, int *lvl);	/* May sleep */
uint64_t vmx_vept_diag_walk(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t cr3,
	    uint64_t gla, const char *tag);
int	vmx_vept_l1gpa(struct vmx_vcpu *vcpu, uint64_t gpa, int prot,
	    uint64_t *out);
int	vmx_vept_l1gpa_emul(struct vmx_vcpu *vcpu, uint64_t gpa, int prot,
	    uint64_t gla, int flags, uint64_t *out);	/* from the emulator */
int	vmx_vept_ptp_write(struct vmx_vcpu *vcpu, uint64_t ptegpa,
	    uint64_t l1held, uint64_t gla, bool *denied); /* A/D from the emulator */
void	vmx_vept_flush(struct vmx_nested *n);
int	vmx_vept_invept(struct vmx_vcpu *vcpu, uint64_t type, uint64_t eptp,
	    int *kept);
void	vmx_vept_prepare(struct vmx_vcpu *vcpu);	/* may sleep */
int	vmx_vept_l2_a_l1(struct vmx_vcpu *vcpu, uint64_t eptp12, uint64_t l2gpa,
	    uint64_t *l1gpa);	/* 067 par. 5.3.2: hypercall recorder */
uint64_t vmx_vept_eptp(struct vmx_vcpu *vcpu);	/* shadow EPTP for the VMCS02 */
/*
 * Indices of vmx_nested.st_vept[] (per-vCPU counters for the
 * EPT02 path and the EPT12 holds). The "site" holds are the only counted
 * calls: counted releases must balance successful holds at the same sites.
 */
enum {
	VST_FAULT = 0,		/* vmx_vept_fault calls */
	VST_F_RAM,		/* RAM leaf installed */
	VST_F_MMIO,		/* MMIO (BAR) leaf installed */
	VST_F_VIOL_MISSING,	/* EPT12 does not map: reflected */
	VST_F_VIOL_PERM,	/* EPT12 maps but denies the access: reflected */
	VST_F_MISCONF,		/* EPT12 malformed: reflected */
	VST_F_EMUL,		/* L1 MMIO: emulation */
	VST_F_UNREAD,		/* EPT12 table unreadable */
	VST_F_REINSTALL,	/* leaf already present rewritten */
	VST_WALK,		/* ept12_translate calls (fault + emulation) */
	VST_WALK_D1,		/* walks stopped after 1 level */
	VST_WALK_D2,
	VST_WALK_D3,
	VST_WALK_D4,		/* walks down to level 0 (4K leaf) */
	VST_H_WALK3,		/* walk holds per level (3 = PML4) */
	VST_H_WALK2,
	VST_H_WALK1,
	VST_H_WALK0,
	VST_H_L1PAGE,		/* hold of the L1-GPA page in the fault */
	VST_H_SCAN1,		/* hold of B1 pass 1 */
	VST_H_SCAN2,		/* hold of B1 pass 2 */
	VST_H_SCAN2_REUSE,	/* pass 2: pass 1 reference reused */
	VST_H_NULL,		/* (counted) holds failed */
	VST_H_RELEASE,		/* (counted) releases */
	/*
	 * Stretches of vmx_run with interrupts disabled, in TSC
	 * cycles. EXIT: from the TSC read right after vmx_enter_guest to the
	 * next enable_intr(); ENTRY: from disable_intr() to entry_tsc. L1/L2 =
	 * context of the exit / of the entry. Classes: <1, 1-5, 5-20, >=20 us.
	 */
	VST_T_EXIT_L1, VST_T_EXIT_L1_N, VST_T_EXIT_L2, VST_T_EXIT_L2_N,
	VST_T_ENT_L1, VST_T_ENT_L1_N, VST_T_ENT_L2, VST_T_ENT_L2_N,
	VST_T_EXIT_B0, VST_T_EXIT_B1, VST_T_EXIT_B2, VST_T_EXIT_B3,
	VST_T_ENT_B0, VST_T_ENT_B1, VST_T_ENT_B2, VST_T_ENT_B3,
	VST_T_RDTSC, VST_T_RDTSC_N,	/* cost of two back-to-back rdtsc, 1 exit in 256 */
	VST_N
};
void	vst_span(struct vmx_nested *n, int base, int bucket0, int imax,
	    uint64_t cycles);
void	vept_stats_flush(struct vmx_nested *n);	/* from nested_stats_flush */
/* B1 */
bool	vmx_vept_keep_enabled(void);		/* hw.vmm.vmx.vept_keep */
int	vmx_vept_ad_policy(void);		/* hw.vmm.vmx.nested_ept_ad && host A/D */
bool	vmx_nested_apicacc_policy(void);	/* hw.vmm.vmx.nested_apic_access && host */
bool	vmx_nested_qualkvm_policy(void);	/* hw.vmm.vmx.nested_qual_kvm */
void	vmx_nested_oprec_inj(struct vmx_vcpu *vcpu, uint32_t info);
void	vmx_nested_vpid01_flushed(struct vmx_vcpu *vcpu);
void	vmx_nested_reset_vector_check(struct vmx_vcpu *vcpu);	/* R2 */
void	vmx_nested_vpid01_skipped(struct vmx_vcpu *vcpu, u_long invept);
void	vmx_nested_note_l0(struct vmx_vcpu *vcpu, uint32_t type, uint32_t field, uint64_t val);
#define	VMX_OPR_L0_SKIPPED	17	/* nested_oprec: VPID01 INVVPID skipped (CPU field, val invept01_n) */
#define	VMX_OPR_L0_INVEPT	18	/* EPT01 INVEPT in vmx_pmap_activate (CPU field, val invept01_n) */
#define	VMX_OPR_L0_INVVPID	19	/* VPID01 INVVPID executed by vmx_invvpid (CPU field) */
#define	VMX_OPR_COVERED		20	/* violation covered by an INVEPT (CPU field of the last run + 1, val CPU) */
void	vmx_nested_entry_check(struct vmx_vcpu *vcpu);
void	vmx_vept_memgen_sync(struct vmx_vcpu *vcpu);	/* slow path */
int	vmx_vept_cur_slot(struct vmx_nested *n);	/* Current slot or -1 */
bool	vmx_vept_memgen_stale(struct vmx_vcpu *vcpu);	/* does not sleep */
void	vmx_vept_hw_flushed(struct vmx_vcpu *vcpu);	/* after the hw INVEPT */
void	vmx_vept_enter_check(struct vmx_vcpu *vcpu);	/* before entry */
void	vmx_nested_tsc_check(struct vmx_vcpu *vcpu);	/* Before entering L2 */
struct vmcs12_cache *nested_current_cache(struct vmx_nested *n);
uint64_t vmcs12_read_field(struct vmcs12_cache *c, uint32_t enc);
/* VMCS12 secondary controls as the CPU sees them: 0 if the primary controls
 * do not enable them (SDM: the field is then ignored and may hold junk). */
uint32_t vmcs12_proc2(struct vmcs12_cache *c);
uint16_t vpid_alloc(int vcpuid);
void vpid_free(int vpid);

struct vmx_vcpu;

/*
 * One VMCS12->VMCS02 cache entry (per vCPU, NEVER global). The
 * operational fields are filled by tasks T1.7/T1.8/T2.*; this is the shell.
 */
#define	VMCS12_NFIELDS	256	/* VMCS fields stored per VMCS12 */
struct vmcs12_field {
	uint32_t	enc;
	uint64_t	val;
};

/*
 * PERSISTENT representation of the VMCS12 in its L1 memory region.
 * The per-vCPU cache below is only an accelerator: the
 * reference copy is the region named by the VMPTRLD/VMCLEAR operand (an L1
 * GPA, never translated through EPT12). VMCLEAR, cache eviction and VMXOFF
 * write the fields there; VMPTRLD reads them back. This is needed because
 * Hyper-V migrates VMCSs between LPs (VMCLEAR on one, VMPTRLD on the other,
 * SDM 24.11.1): previously the contents were lost and the WSL2 partition's
 * VMLAUNCH got VMfail 7 (7 fields out of ~104).
 *
 * The format is implementation-defined (SDM 24.2): the first 8 bytes
 * (revision ID, abort indicator) are architectural and are NOT touched;
 * then a bhyve header and the (encoding, value) pairs serialized in 12
 * bytes, with no compiler padding. An L1 that reads the page directly is
 * not supported, as on real hardware.
 */
#define	VMCS12_MEM_MAGIC	0x32316862U	/* "bh12" */
#define	VMCS12_MEM_VERSION	1
struct vmcs12_mem_field {
	uint32_t	enc;
	uint32_t	val_lo;
	uint32_t	val_hi;
} __packed;
struct vmcs12_mem {
	uint32_t	revision;	/* architectural: written by L1 */
	uint32_t	abort;		/* architectural */
	uint32_t	magic;		/* VMCS12_MEM_MAGIC */
	uint16_t	version;	/* VMCS12_MEM_VERSION */
	uint16_t	launched;	/* launch state: 0 clear, 1 launched */
	uint32_t	nfields;	/* <= VMCS12_NFIELDS */
	uint32_t	digest;		/* FNV-1a 32 of fields[0..nfields) */
	struct vmcs12_mem_field fields[VMCS12_NFIELDS];
} __packed;
_Static_assert(sizeof(struct vmcs12_mem_field) == 12,
    "vmcs12_mem_field must take 12 bytes");
_Static_assert(sizeof(struct vmcs12_mem) <= PAGE_SIZE,
    "the VMCS12 representation does not fit in a page");

/*
 * VMCS12 MSR list (SDM 24.7.2): up to 512 entries of 16 bytes = 8 KB,
 * 16-byte aligned, so on at most 3 pages; an entry never crosses a page
 * boundary.
 */
struct nested_msr_list {
	uint64_t	gpa;
	uint32_t	n;
	uint8_t		*pg[3];
	void		*ck[3];
};

struct vmcs12_cache {
	uint64_t	vmcs12_gpa;	/* GPA of the VMCS12; VMCS12_GPA_NONE = none */
	void		*vmcs02;	/* VMCS02 page, allocated lazily */
	int		ref_cnt;
	int		launched;	/* launch state of this VMCS02 */
	int		host_cpu1;	/* vpid_track: CPU+1 of the per-CPU host
					 * fields written in this VMCS02 (0 = none) */
	bool		host_dirty;	/* host state to be rebuilt */
	bool		control_dirty;	/* controls to be recomposed */
	struct vmcs12_field fields[VMCS12_NFIELDS];  /* store software */
	int		nfields;
	/*
	 * L1's I/O (A, B) and MSR bitmaps, mapped at VMLAUNCH/VMRESUME in the
	 * slow path: the fast path (vmx_exit_process) runs in a critical
	 * section and cannot call vm_gpa_hold, which can sleep.
	 */
	uint8_t		*bm_io_a, *bm_io_b, *bm_msr;
	void		*ck_io_a, *ck_io_b, *ck_msr;
	/* L1's exit MSR lists (store, load), mapped like the bitmaps: on an
	 * exit from L2 we are in the fast path. */
	/* exit store/load, entry load: mapped BEFORE the VMPTRLD (which does
	 * critical_enter) and also read from the fast path */
	struct nested_msr_list ml_st, ml_ld, ml_en;
	bool		ml_en_bad;	/* entry list not mappable */
	/*
	 * Shadow VMCS: true while L1 may have written the
	 * shadow's RW fields in hardware since the last copy back. In that
	 * state L0 must neither read nor write those fields here:
	 * vmcs12_read_field/vmcs12_write_field check this (fail-closed).
	 */
	bool		sh_rw_owned;
	bool		sh_guard_hit;	/* the guard fired: the VM is stopped */
};

/*
 * Nested VMX state, per vCPU. Allocated when the capability goes 0->1
 * (vmx_nested_init), freed on 1->0 and at vCPU cleanup (vmx_nested_free).
 * Never shared between vCPUs.
 */
struct vmx_nested {
	bool		vmxon;		/* L1 in VMX operation (after VMXON) */
	bool		in_l2;		/* the vCPU is running in L2 */
	bool		init_pending;	/* INIT latched for the target */
	uint64_t	vmxon_ptr;	/* GPA of the VMXON region */
	uint64_t	current_vmcs12;	/* GPA of the current VMCS12, _NONE if none */
	struct vmcs12_cache cache[VMX_NESTED_MAX_VMCS12];
	uint64_t	vmx_msr[VMX_NESTED_NMSR];  /* MSR VMX 0x480..0x491 */
	uint64_t	feature_control;	/* IA32_FEATURE_CONTROL */
	char		*msr_bitmap;	/* merged L0|L1 MSR bitmap page */
	/*
	 * Hardware shadow VMCS for L1's VMREAD/VMWRITE,
	 * invisible to L1. sh_on is fixed when the nested vCPU is created.
	 * Field ownership: RO fields (exit information, CS/SS AR) always
	 * belong to the VMCS12 and the shadow holds a copy; RW fields
	 * (INTERRUPTIBILITY, RFLAGS, RIP) belong to the shadow from when L1
	 * enters it (cache->sh_rw_owned) until the copy back. sh_push: fields
	 * L0 changed in the VMCS12 that must be copied into the shadow before
	 * the next entry into L1 (NEVER a full copy over unrecovered RW fields).
	 */
	bool		sh_on;
	bool		sh_live;	/* the shadow mirrors sh_cache */
	bool		sh_active;	/* referenced by an entry in this vmx_run */
	bool		sh_fault;	/* error: the VM stops (fail-closed) */
	bool		sh_inject_vmx;	/* test: the next copy fails */
	uint32_t	sh_push;	/* mask of fields to copy again */
	struct vmcs	*sh_vmcs;	/* shadow VMCS page */
	struct vmcs12_cache *sh_cache;	/* mirrored slot */
	int		evict_next;	/* next slot to evict (round robin) */
	/*
	 * Immediate exit: VMX preemption timer at 0 in the
	 * VMCS02, armed by L0 when it defers an L1 interrupt because L2 has an
	 * event to deliver. imm_ok: the CPU has the timer in its pin controls.
	 * imm_armed: the bit in the current VMCS02 belongs to L0, not to L1.
	 */
	bool		imm_ok;
	bool		imm_armed;
	struct timeval	msrbm_warn_t;	/* ratelimit: L1 bitmap not mappable */
	int		msrbm_warn_n;
	uint64_t	*vept_root;	/* shadow EPT root, NULL if absent */
	uint64_t	vept_eptp12;	/* EPTP12 mirrored by the shadow */
	uint16_t	vpid2;		/* separate VPID for L2 */
	/* VPID audit: last VPID12 entered, and whether the L2->L1
	 * exit happens inside vmx_run (critical section on the CPU of the next
	 * entry) or in the slow path */
	uint16_t	last_vpid12;
	bool		last_vpid12_ok;
	bool		in_run;
	bool		vpid02_flush_pending;	/* INVVPID(VPID02) before the next entry into L2 */
	/* vpid_track: host fields and TLB tracked separately
	 * from lastcpu. CPUs are stored +1, 0 = none. */
	bool		vpid_track;	/* fixed when the nested vCPU is created */
	bool		vpid02_off;	/* vpid_track with a non-unique VPID02
					 * (VPID01, fallback space, 0): VMCS02
					 * WITHOUT VPID, hardware flushes on every
					 * entry/exit */
	int		vmcs01_host_cpu1;	/* CPU of the VMCS01 host fields */
	int		vpid02_lastcpu1;	/* CPU where the VPID02 TLB is coherent */
	bool		restart_only;	/* L2 exit already reflected: the slow
					 * path only has to restart vmx_run */
	bool		synth;		/* SYNTHETIC L2->L1 exit (no hardware
					 * exit): the VMCS12 exit fields come
					 * from synth_intr_info */
	uint32_t	synth_intr_info;
	uint64_t	synth_qual;	/* qualification of the synthetic exit */
	bool		ept_pending;	/* L2 EPT violation to resolve in the
					 * slow path (shadow EPT), staying in L2 */
	uint64_t	ept_gpa;	/* its L2 GPA, captured at exit */
	uint64_t	ept_qual;	/* its qualification (access type) */
	struct vm_exit	ept_emul;	/* L2 paging for a possible MMIO
					 * emulation (vmexit_inst_emul, with
					 * the VMCS02 still loaded) */
	bool		emu_viol;	/* session 1d: EPT violation found by
					 * the EMULATOR (A/D in an L2 page table
					 * on a page without W in EPT12), to be
					 * reflected to L1 before the next entry
					 * into L2 */
	uint64_t	emu_viol_gpa;	/* L2 GPA of the table entry */
	uint64_t	emu_viol_gla;	/* linear address being translated */
	/*
	 * Supervisor-mode
	 * instruction-fetch #PF in L2 intercepted by L0 in the VMCS02 when the
	 * VMCS12 does not intercept #PF. No behavior change: it is recorded,
	 * walked in the slow path, and L2 is re-entered for ONE entry without
	 * the intercept so the processor re-executes the instruction.
	 */
	bool		diag_pf_armed;	/* the VMCS02 intercepts on our behalf */
	bool		diag_pf_rearm;	/* re-arm at the next exit from L2 */
	bool		diag_pf_pending; /* walk to do in the slow path */
	uint32_t	diag_pf_ec;	/* #PF error code */
	uint32_t	diag_pf_idtv;	/* IDT-vectoring info of the exit */
	uint32_t	diag_pf_ss_ar;	/* SS access rights (CPL) */
	uint64_t	diag_pf_rip;
	uint64_t	diag_pf_qual;	/* linear address of the fault */
	uint64_t	diag_pf_cr0;
	uint64_t	diag_pf_cr3;
	uint64_t	diag_pf_cr4;
	uint64_t	diag_pf_efer;
	uint64_t	emu_viol_qual;	/* qualification for the VMCS12 */
	uint64_t	emu_viol_vmcs12; /* current VMCS12 when produced: the
					  * reflection goes to THAT one */
	uint32_t	emu_viol_reason; /* EXIT_REASON_EPT_FAULT (48) o
					  * EXIT_REASON_EPT_MISCONFIG (49) */
	bool		slow_reflect;	/* reflection called from the slow path:
					 * guest MSRs are in guest_msrs[], NOT in
					 * the hardware registers */
	uint64_t	l1_tsc_offset;	/* VMCS01 TSC offset at VMLAUNCH */
	uint64_t	l2_exit_rip;	/* L2 RIP at the last exit (~0: none
					 * since VMLAUNCH/VMRESUME): if it changed
					 * at entry, L0 completed an instruction */
	uint64_t	exit_tsc;	/* host TSC at the last exit from L2 */
	bool		preempt_on;	/* L1's preemption timer active */
	uint64_t	vapic_hpa;	/* host page of L1's virtual-APIC page
					 * (TPR shadow in the VMCS02); 0 = none */
	uint64_t	apicacc_hpa;	/* host page of L1's APIC-access page
					 * ("virtualize APIC accesses" in the
					 * VMCS02); 0 = L1 does not ask for it */
	/*
	 * References (vm_gpa_hold) to the two pages above, HELD while the
	 * VMCS02 may use them (like the mapping KVM
	 * keeps): the page is neither moved nor freed under the HPA. They are
	 * released on recomputation (next VMLAUNCH/VMRESUME) and in
	 * vmx_nested_free. NULL = no reference held.
	 */
	void		*vapic_ck;
	void		*apicacc_ck;
	uint64_t	preempt_deadline; /* its deadline, absolute host TSC */
	int		preempt_rate;	/* IA32_VMX_MISC[4:0] */
	uint64_t	pdpte[4];	/* L2 PDPTEs read from CR3 memory */
	bool		pdpte_mem;	/* ...to be used in the VMCS02 (PAE without EPT12) */
	bool		pdpte_bad;	/* one has reserved bits: VM entry failed */
	bool		gs_bad;		/* invalid guest state detected in
					 * software (fields the VMCS02 does not
					 * use as they are: GUEST_PAT) */
	uint64_t	l1_efer;	/* L1's EFER at VMLAUNCH */
	bool		launching;	/* VMLAUNCH in progress: if the first entry
					 * fails the VMCS12 goes back to clear */
	bool		l1_tsc_dirty;	/* l1_tsc_offset changed (IA32_TSC in an
					 * entry list): to be copied into the
					 * VMCS01 at the next exit */
	int		msr_phase;	/* 1 entry list (VMCS02 current),
					 * 2 exit load list (VMCS01) */
	uint64_t	l1_dr7;		/* L1's DR7/DEBUGCTL at VMLAUNCH: */
	uint64_t	l1_debugctl;	/* L2 inherits them without load debug */
	/*
	 * Exit fields CAPTURED with the current VMCS01 (in vmx_exit_process),
	 * because in the slow path (vm_run, vCPU FROZEN) the VMCS is NOT loaded
	 * and a raw vmcs_read panics ("vmcs_read error 1"). The nested handler
	 * uses these instead of re-reading; for guest state it uses the
	 * register API.
	 */
	uint64_t	exit_qual;	/* VMCS_EXIT_QUALIFICATION */
	uint64_t	exit_insn_info;	/* VMCS_EXIT_INSTRUCTION_INFO */
	uint64_t	exit_insn_length; /* VMCS_EXIT_INSTRUCTION_LENGTH */
	struct vm_guest_paging exit_paging; /* cr3/cpl/cpu_mode/paging_mode */
	/*
	 * Shadow roots per EPTP12 (at the end: the offsets above are used by
	 * DTrace). vept_root/vept_eptp12 are the CURRENT root, one of these.
	 * Hyper-V with VBS alternates two EPTs (VTL0/VTL1) ~1300 times per
	 * second: with a single root every switch emptied it completely
	 * . Like the TLB, a root stays valid
	 * until L1 executes INVEPT.
	 */
#define	VEPT_NROOTS	4
	struct vept_slot {
		uint64_t	*root;		/* NULL: free slot */
		uint64_t	eptp12;
		uint64_t	used;		/* last use (vept_tick), LRU */
	}		vept_slot[VEPT_NROOTS];
	uint64_t	vept_tick;
	/*
	 * Diagnostics, at the end so the offsets DTrace uses do not move.
	 * The SIM page is attached once, at the SIMP WRMSR, and kept
	 * (vm_gpa_hold_global): the entry path only has to dereference it.
	 */
	/*
	 * Shadow EPT diagnostics (phase C): for each root,
	 * the EPT12 tables walked to build it, with their FIRST snapshot. Only
	 * with hw.vmm.vmx.vept_diag; at the end so the offsets used by DTrace
	 * do not move.
	 */
	struct vept_obs	*vept_obs[VEPT_NROOTS];
	/*
	 * shadow EPT kept across INVEPT, with
	 * range invalidation of only the translations that depend on changed
	 * EPT12 entries. vept_keep is hw.vmm.vmx.vept_keep read when the nested
	 * state is created: off means everything works as before (31b286d).
	 */
	bool		vept_keep;
	bool		vept_ad;	/* phase A2: A/D active on the CURRENT root (EPTP12 bit 6) */
	bool		vept_memgen_pending;	/* vmx_run: generation changed */
	bool		vept_flush_pending;	/* shadow reduced: hw INVEPT due */
	struct vept_kslot {
		uint64_t	memgen;		/* generation of L0's mappings */
		uint64_t	leaves;		/* live shadow leaves */
		bool		nokeep;		/* leaf not wired, or MMIO */
		bool		force_full;	/* the next INVEPT empties everything */
		bool		wipe_now;	/* walk: empty before re-entering */
		/*
		 * After
		 * an INVEPT, L1 may change EPT12 without another INVEPT on this LP
		 * until the LP re-enters the partition (SDM: an LP caches
		 * translations for X only while it is executing X). The kept root
		 * must therefore be revalidated at the first entry.
		 */
		bool		to_validate;	/* INVEPT seen, re-entry not yet validated */
		sbintime_t	t_invept;	/* time of the last INVEPT on this slot */
		uint64_t	other_eptp12;	/* last other EPTP12 run in the meantime */
		uint32_t	others_n;	/* entries into other slots since its INVEPT */
		uint8_t		marked_mode;	/* value of vept_keep_reentry when marked (1 or 2) */
		/* HPA verification: reservoir of L2-GPAs of leaves
		 * installed since the last flush, no pointers */
#define	VEPT_VS_N	128
		uint64_t	vs_gpa[VEPT_VS_N];
		uint64_t	vs_n;		/* leaves seen since the flush */
		uint64_t	vs_rng;		/* xorshift64 */
		uint32_t	vs_start;	/* rotation between one INVEPT and the next */
	}		vept_ks[VEPT_NROOTS];
	/*
	 * Guest time in L2 and in L1 and entries into L2,
	 * counted per vCPU in the fast path (no shared variables) and added to
	 * the global hw.vmm.vmx.nested_* counters in the slow path.
	 */
	uint64_t	st_l2_entries;
	uint64_t	st_l2_tsc;
	uint64_t	st_l1_tsc;
	/*
	 * Counters for the EPT02 path and for the
	 * EPT12 table holds, per vCPU (same scheme as above), added to the
	 * hw.vmm.vmx.vst_* globals by vept_stats_flush.
	 */
	uint64_t	st_vept[64];
	uint64_t	st_vept_pk_peak;	/* maximum references held */
	uint64_t	st_tmax[4];	/* Maximum stretch lengths, cycles */
	/*
	 * INVEPT instrumentation, diagnostics ONLY, at the end
	 * so earlier DTrace offsets do not move. Classifies the cause of every
	 * shadow INVEPT at every entry into L2; does not change behavior.
	 * vept_flush_cause: bit 1 = L1 INVEPT, bit 2 = changed EPT12 entries.
	 * vept_invept_cpu1[i]: CPU+1 of the last INVEPT for slot i (0 = never).
	 */
	uint8_t		vept_flush_cause;
	uint8_t		vept_invept_cpu1[VEPT_NROOTS];
	/*
	 * READ-ONLY diagnostic hook, at the end so earlier
	 * DTrace offsets do not move. Per-vCPU sequence number of diag58
	 * events (L2 exit and physical INVEPT). Does not change behavior.
	 */
	uint32_t	diag58_seq;
	/*
	 * Last L1 INVEPT processed by THIS
	 * vCPU (sequence number, TSC, roots kept/emptied), read by the
	 * nested_diag_pfinj capture. At the end: DTrace offsets unchanged.
	 */
	uint64_t	diag_invept_seq;
	uint64_t	diag_invept_tsc;
	int		diag_invept_kept;
	int		diag_invept_wiped;
	uint64_t	diag_invept_type;
	uint64_t	diag_invept_eptp;
	/* E0/E1 episode in progress on this vCPU */
	struct nested_pfrec pfst;
	bool		pfrec_building;	/* E0 done, E1 missing (in this exit) */
	bool		pfrec_need_walk;	/* E1 scalars done, walk after the VMCLEAR */
	uint64_t	pfrec_eptp12;	/* EPTP12 for the deferred walk */
	bool		pfrec_armed;	/* E0+E1 done, waiting for the entry */
	uint64_t	pfrec_seq;
	/* Recorder of L1 VMX operations */
	struct nested_oprec oprec[NESTED_OPREC_N];
	u_int		oprec_i;
	uint64_t	oprec_ok;	/* normal episodes, for "one every N" */
	/* Watched EPT12 entries, resolved once per EPTP12 */
	struct {
		uint64_t	eptp12, l2gpa, egpa;
		volatile uint64_t *ptr;	/* DMAP of the entry (wired L1 memory) */
		int		lvl;
	} e12w[NESTED_E12W];
	u_int		e12w_reval;	/* Slow-path passes, for revalidation */
	int		l2x_cpu;	/* Physical CPU of L2's last exit (inside vmx_run) */
	/* L2 hypercall waiting for its return (hypercall recorder) */
	/* One slot per VMCS12 (the root and the WSL VM's processors run on the same vCPU) */
#define	HCALL_WAITS	4
	struct nested_hcall_wait {
		uint64_t	vmcs12;		/* 0 = free slot */
		uint64_t	eptp12;		/* 069 par. 2: EPTP12 at the VMCALL (0 = L2 without EPT) */
		uint64_t	rcx, rdx, r8;
		sbintime_t	t;
	}		hcall_att[HCALL_WAITS];
	int		hcall_nwait;		/* slots in use */
	int		mk_ret;		/* Starting CPU + 1 to return to (0 = none) */
	bool		mk_unbind;	/* Mk: bound thread to unbind at the next slow path */
	bool		mk_armato3;	/* Mk mode 3: migration between L2's next exit and the reflection */
	/*
	 * 0 = never) and the CPU on which the
	 * VPID01 was invalidated (INVVPID or EPT01 INVEPT) after that run.
	 */
	int		l1_last_cpu1;
	cpuset_t	l1_flushed;
	/* Last VPID01 INVVPID skipped by vmx_invvpid (eptgen changed): CPU + 1
	 * (0 = none) and the value of vmx->invept01_n[] on that CPU at that moment */
	int		skipped_cpu1;
	u_long		skipped_invept;
	/* Starting CPU + 1 */
	bool		mk2_ep;
	bool		mk2_in_l2;
	int		mk2_ret;
};
void	nested_stats_flush(struct vmx_vcpu *vcpu);

int	vmx_nested_init(struct vmx_vcpu *vcpu);
int	vmx_nested_exit(void *vcpui);
void	nested_vmx_result(struct vmx_vcpu *vcpu, int errnum);
void	nested_vmfail_invalid(struct vmx_vcpu *vcpu);
/* L1 events to deliver before re-entering L2 (vmx_run). */
void	nested_preempt_refresh(struct vmx_vcpu *vcpu);
bool	nested_l1_intercepts_extint(struct vmx_vcpu *vcpu);
bool	nested_check_events(struct vmx_vcpu *vcpu, struct vm_exit *vmexit,
	    uint64_t rip);
/* Controlled-stop probes (hw.vmm.vmx.nested_probe, vmx.c). */
extern int vmx_nested_probe;
void	nested_probe_dump(const char *tag);
int	vmx_nested_vmcs02_setup(struct vmcs12_cache *c);
void	vmx_nested_free(struct vmx_vcpu *vcpu);
/* true if the VMCS02 INT_WINDOW bit belongs only to L0 (see vmx_nested.c) */
bool	nested_l0_owns_int_window(struct vmx_vcpu *vcpu);
/* capture state at a #UD in L2 (hw.vmm.vmx.diag_ud); read-only */
void	nested_diag_ud_capture(struct vmx_vcpu *vcpu, struct vm_exit *vmexit);
void	nested_diag_efer_trace(struct vmx_vcpu *vcpu, struct vmcs12_cache *c);
/* VPID02 invalidation request (counter semantics above) */
static __inline void
nested_vpid02_request(struct vmx_nested *n)
{

	atomic_add_long(&vpid02_req, 1);
	if (n->vpid02_flush_pending)
		atomic_add_long(&vpid02_req_coalesced, 1);
	n->vpid02_flush_pending = true;
}
#endif /* _KERNEL */

#endif /* _VMX_NESTED_H_ */
