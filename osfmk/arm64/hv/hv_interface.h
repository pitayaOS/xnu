/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * What a program (through Hypervisor.framework of macOS 26.5, 25F71) and the kernel exchange.
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md. Apple's file of this name is not published. Names and types come
 * from Apple's published unit tests (tests/unit/hypervisor, tests/unit/mocks/osfmk/mock_hv*) and how they use them.
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this
 * file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <mach/vm_param.h>
#include <arm64/hv/hv_kern_types.h>

/*
 * Where is it from? Behind each name:
 *   [T] fixed by Apple's tests: with another type they do not compile, or cannot pass
 *   [t] the tests use it so; another width, or a plain void *, would do too
 *   [S] from a study of the interface
 * Numbers, order and offsets are all [S].
 */

/*
 * The entry: svc 0x80 with x16 = HV_TRAP_NUMBER, the call in x0, one 64-bit argument in x1; hv_return_t comes back in x0.
 */
#define HV_TRAP_NUMBER (-5)

enum {
	TRAP_HV_CAPABILITIES          = 0,           /* hv_capabilities_t *; a guest can ask for it too [t] */
	TRAP_HV_VM_CREATE             = 1,           /* hv_vm_create_t * */
	TRAP_HV_VM_DESTROY            = 2,
	TRAP_HV_VM_MAP                = 3,           /* hv_vm_map_item_t * */
	TRAP_HV_VM_UNMAP              = 4,           /* hv_vm_map_item_t * */
	TRAP_HV_VM_PROTECT            = 5,           /* hv_vm_map_item_t * */
	TRAP_HV_VCPU_CREATE           = 6,           /* hv_vcpu_create_t * */
	TRAP_HV_VCPU_DESTROY          = 7,
	TRAP_HV_VCPU_SYNC             = 8,           /* write what is still in the processor into the block */
	TRAP_HV_VCPU_RUN              = 9,
	TRAP_HV_VCPU_RUN_CANCEL       = 10,          /* a mask: bit n is processor n */
	TRAP_HV_VCPU_SET_ADDRESS_SPACE = 11,         /* 11 to 17: not needed here, answered with HV_UNSUPPORTED */
	TRAP_HV_VM_MONITOR_DATA_ABORT = 17,
	TRAP_HV_COUNT                 = 18,
};

/* An address space of guest-physical memory. Its number is the name of a Mach port [t: compared with MACH_PORT_NULL]. */
typedef uint64_t hv_vm_space_t;                      /* [T] */
#define HV_VM_SPACE_DEFAULT ((hv_vm_space_t)0)       /* the machine's own */

typedef enum : uint32_t {
	_HV_VM_ISA_GENERIC = 1,                      /* what the framework asks for */
	_HV_VM_ISA_APPLE   = 3,                      /* needs Apple's private entitlements; not here */
} hv_vm_isa_t;

/* Argument of "create a machine". 28 bytes: copying more would read past the program's structure. */
typedef struct __attribute__((packed, aligned(4))) {
	uint64_t    min_ipa;                         /* [T] */
	uint64_t    ipa_size;                        /* in bytes [T] */
	uint32_t    granule;                         /* 4096 or 16384 [t] */
	uint32_t    flags;                           /* [t] */
	hv_vm_isa_t isa;                             /* [t] */
} hv_vm_create_t;
_Static_assert(sizeof(hv_vm_create_t) == 28, "hv_vm_create_t");

/* Argument of "map", "unmap" and "protect". */
typedef struct {
	uint64_t          uva;                       /* address in the program [T] */
	uint64_t          ipa;                       /* address in the guest [T] */
	uint64_t          size;                      /* [T] */
	hv_memory_flags_t flags;                     /* [t] */
	hv_vm_space_t     space;                     /* HV_VM_SPACE_DEFAULT [S] */
} hv_vm_map_item_t;
_Static_assert(sizeof(hv_vm_map_item_t) == 40, "hv_vm_map_item_t");

/* Argument of "create a virtual processor" [S]. */
typedef struct {
	uint64_t id;                                 /* in: 0 to 63 */
	uint64_t context;                            /* out: address of the shared block in the program */
} hv_vcpu_create_t;

/* Answer of "describe the machine" [S]. Packed: from max_ipa_bits_4k on nothing is aligned. */
typedef struct __attribute__((packed)) {
	uint64_t features[8];
	uint64_t control_bits[13];                   /* what a program may set; in the order of arm_guest_controls_t, about */
	uint64_t actlr_bits;
	uint64_t ctr_el0;
	uint64_t dczid_el0;
	uint64_t clidr_el1;
	uint64_t ccsidr_instruction[8];
	uint64_t ccsidr_data[8];
	uint64_t id_aa64[11];                        /* DFR0 DFR1 ISAR0 ISAR1 MMFR0 MMFR1 MMFR2 PFR0 PFR1 SMFR0 ZFR0 */
	uint8_t  gic_fault;
	uint64_t max_ipa_bits_4k;                    /* neither may be 0: the framework takes the smaller one */
	uint64_t max_ipa_bits_16k;
	uint16_t max_svl;
} hv_capabilities_t;
_Static_assert(sizeof(hv_capabilities_t) == 435, "hv_capabilities_t");

/* Why the guest stopped. */
enum : uint32_t {                                    /* [t] */
	ARM_VMEXIT_REASON_NONE      = 0,             /* stopped by the program */
	ARM_VMEXIT_REASON_SYNC      = 1,             /* the guest's exception; vmexit_esr describes it */
	ARM_VMEXIT_REASON_SERROR    = 2,             /* [S] */
	ARM_VMEXIT_REASON_IRQ       = 3,             /* [S] */
	ARM_VMEXIT_REASON_FIQ       = 4,             /* to the program: its timer is due */
	ARM_VMEXIT_REASON_MEMORY    = 6,             /* [S] */
	ARM_VMEXIT_REASON_UNDEFINED = 7,             /* the framework gives the guest an undefined instruction [S] */
	ARM_VMEXIT_REASON_REGISTER  = 8,             /* [S] */
	ARM_VMEXIT_REASON_HOST_AST  = 11,            /* the Mac has other work; the framework calls again at once */
};

#define HV_TIMER_MASK (1ULL << 0)                    /* in rw.controls.timer: a due timer does not stop the guest */

/* Bits in rw.changed and ro.valid. Registers that are in no group are always in the block after an exit [S]. */
#define HV_GROUP_SYSREGS  (1ULL << 0)                /* banked_sysregs */
#define HV_GROUP_DEBUG    (1ULL << 1)                /* debug */
#define HV_GROUP_CONTROLS (1ULL << 2)                /* controls */
#define HV_GROUP_GIC      (1ULL << 3)                /* GICv3; the Raspberry Pi has none */
#define HV_GROUP_PAC      (1ULL << 61)               /* keys for pointer authentication */
#define HV_GROUPS_PRIVATE 0xdfc0000000000010ULL      /* 4, 54 to 60, 62, 63: "run" answers HV_UNSUPPORTED */

/*
 * What the program asks for (rw) and what is really used (ro). The program can write any value at any time: read each
 * one once, and never give one to the processor unchecked.
 */
typedef struct {
	uint64_t hcr_el2;
	uint64_t hacr_el2;                           /* Apple's processors only */
	uint64_t cptr_el2;
	uint64_t mdcr_el2;
	uint64_t vmpidr_el2;
	uint64_t vpidr_el2;
	uint64_t virtual_timer_offset;               /* guest's CNTVCT_EL0 = mach_absolute_time() - this [t] */
	uint64_t fine_grained_traps[5];              /* newer processors only */
	uint64_t cnthctl_el2;
	uint64_t timer;                              /* HV_TIMER_MASK; not in any group: read it at each entry [t] */
	uint64_t apple_private[3];
	uint64_t ich_hcr_el2;
	uint64_t ich_lr_el2[8];
	uint64_t hcrx_el2;
} arm_guest_controls_t;
_Static_assert(sizeof(arm_guest_controls_t) == 216, "arm_guest_controls_t");

/*
 * The block of memory that a virtual processor shares with the program: one page that the program may write and one that
 * it can only read. A whole number of pages [T: aligned_alloc(PAGE_SIZE, sizeof) must succeed].
 */
typedef union {
	struct {
		uint64_t reserved_000;
		struct {
			uint64_t    x[31];           /* [T] */
			uint64_t    reserved_100;
			uint64_t    pc;
			uint32_t    cpsr;            /* from the program: refuse EL2 and EL3 */
			uint32_t    reserved_114[11];
			uint64_t    q[32][2];        /* not __uint128_t: that would move the block by 8 bytes */
			uint32_t    fpsr;
			uint32_t    fpcr;
			uint64_t    reserved_348;
		} regs;
		struct {
			uint64_t mdscr_el1;
			uint64_t tpidr_el1;
			uint64_t tpidr_el0;
			uint64_t tpidrro_el0;
			uint64_t sp_el0;
			uint64_t sp_el1;
			uint64_t par_el1;
			uint64_t csselr_el1;
			uint64_t newer[5];           /* two private, SCXTNUM_EL0, TPIDR2_EL0, SMPRI_EL1 */
		} shared_sysregs;
		struct {
			uint64_t ttbr0_el1;
			uint64_t ttbr1_el1;
			uint64_t tcr_el1;
			uint64_t elr_el1;
			uint64_t far_el1;
			uint64_t esr_el1;
			uint64_t mair_el1;
			uint64_t amair_el1;
			uint64_t vbar_el1;
			uint64_t cntv_cval_el0;      /* [t] */
			uint64_t cntp_cval_el0;
			uint64_t actlr_el1;
			uint64_t sctlr_el1;
			uint64_t cpacr_el1;
			uint64_t spsr_el1;
			uint64_t afsr0_el1;
			uint64_t afsr1_el1;
			uint64_t contextidr_el1;
			uint64_t cntv_ctl_el0;       /* must be 5 when the timer is reported [t] */
			uint64_t cntp_ctl_el0;
			uint64_t cntkctl_el1;
			uint64_t ich_vmcr_el2;
			uint64_t scxtnum_el1;
			uint64_t smcr_el1;
		} banked_sysregs;
		struct {
			struct {
				uint64_t value;
				uint64_t control;
			} breakpoint[16], watchpoint[16];
			uint64_t mdccint_el1;
			uint64_t osdtrrx_el1;
			uint64_t osdtrtx_el1;
			uint64_t claim;
		} debug;
		uint64_t             gic_active_priorities[2];
		arm_guest_controls_t controls;
		uint64_t             reserved_780;
		uint64_t             changed;        /* HV_GROUP_*: set by the program, set to 0 by each "run" */
		uint64_t             time_in_guest;  /* the kernel adds to it */
		uint8_t              apple_private_798[240];
		uint64_t             pac_keys[10];
	};
	uint8_t page[16384];
} arm_guest_rw_context_t;

typedef union {
	struct {
		uint64_t version;                    /* ARM_HV_STATE_VER */
		struct {
			uint32_t vmexit_reason;      /* ARM_VMEXIT_REASON_* [t] */
			uint64_t vmexit_esr;         /* the low 32 bits of ESR_EL2 [t] */
			uint64_t vmexit_iss;
			uint64_t vmexit_far;
			uint64_t vmexit_ipa;         /* the whole address, with the offset in the page */
		} exit;
		arm_guest_controls_t controls;
		uint64_t             valid;          /* HV_GROUP_*: the copy in the block is current */
		uint64_t             kernel[2];      /* the framework does not look here */
		uint64_t             gic[3];
		uint64_t             svcr;           /* must be 0 */
		uint16_t             svl;
		uint64_t             sme_state;
		uint64_t             amx_state;
	};
	uint8_t page[16384];
} arm_guest_ro_context_t;

typedef struct {
	arm_guest_rw_context_t rw;
	arm_guest_ro_context_t ro;
} arm_guest_context_t;

/*
 * The structures here are those of macOS 26.5 and 26.7.5. macOS 27.3.1 has the same ones, but some of them begin elsewhere in
 * the block: these. All others, and all calls and their arguments, are the same (seen on a Mac with 27.3.1, through the
 * framework's public functions).
 */
typedef struct {
	uint64_t version;                            /* another one than the framework's own: it ends the process */
	uint16_t capabilities;                       /* size of the answer; what is behind hv_capabilities_t stays 0 */
	uint16_t debug;                              /* in the page that the program writes */
	uint16_t controls;
	uint16_t changed;
	uint16_t time_in_guest;
	uint16_t valid;                              /* in the other one */
} hv_layout_t;

#define HV_LAYOUT_OF_26 { \
	.version = 0x2068797003000000ULL, .capabilities = sizeof(hv_capabilities_t), \
	.debug = offsetof(arm_guest_rw_context_t, debug), .controls = offsetof(arm_guest_rw_context_t, controls), \
	.changed = offsetof(arm_guest_rw_context_t, changed), \
	.time_in_guest = offsetof(arm_guest_rw_context_t, time_in_guest), .valid = offsetof(arm_guest_ro_context_t, valid) }
#define HV_LAYOUT_OF_27 { \
	.version = 0x2068797003000004ULL, .capabilities = 475, \
	.debug = 0x488, .controls = 0x920, .changed = 0xa08, .time_in_guest = 0xa10, .valid = 0x110 }

#define HV_AT(field, offset) _Static_assert(offsetof(arm_guest_context_t, field) == (offset), #field)
HV_AT(rw.regs.x, 0x008);
HV_AT(rw.regs.pc, 0x108);
HV_AT(rw.regs.cpsr, 0x110);
HV_AT(rw.regs.q, 0x140);
HV_AT(rw.regs.fpsr, 0x340);
HV_AT(rw.regs.fpcr, 0x344);
HV_AT(rw.shared_sysregs.mdscr_el1, 0x350);
HV_AT(rw.shared_sysregs.csselr_el1, 0x388);
HV_AT(rw.shared_sysregs.newer, 0x390);
HV_AT(rw.banked_sysregs.ttbr0_el1, 0x3b8);
HV_AT(rw.banked_sysregs.cntv_cval_el0, 0x400);
HV_AT(rw.banked_sysregs.cntp_cval_el0, 0x408);
HV_AT(rw.banked_sysregs.actlr_el1, 0x410);
HV_AT(rw.banked_sysregs.cntv_ctl_el0, 0x448);
HV_AT(rw.banked_sysregs.cntp_ctl_el0, 0x450);
HV_AT(rw.debug.breakpoint, 0x478);
HV_AT(rw.debug.watchpoint, 0x578);
HV_AT(rw.debug.mdccint_el1, 0x678);
HV_AT(rw.gic_active_priorities, 0x698);
HV_AT(rw.controls, 0x6a8);
HV_AT(rw.controls.hacr_el2, 0x6b0);
HV_AT(rw.controls.cptr_el2, 0x6b8);
HV_AT(rw.controls.mdcr_el2, 0x6c0);
HV_AT(rw.controls.vmpidr_el2, 0x6c8);
HV_AT(rw.controls.vpidr_el2, 0x6d0);
HV_AT(rw.controls.virtual_timer_offset, 0x6d8);
HV_AT(rw.controls.fine_grained_traps, 0x6e0);
HV_AT(rw.controls.cnthctl_el2, 0x708);
HV_AT(rw.controls.timer, 0x710);
HV_AT(rw.controls.apple_private, 0x718);
HV_AT(rw.controls.ich_hcr_el2, 0x730);
HV_AT(rw.controls.ich_lr_el2, 0x738);
HV_AT(rw.controls.hcrx_el2, 0x778);
HV_AT(rw.changed, 0x788);
HV_AT(rw.time_in_guest, 0x790);
HV_AT(rw.pac_keys, 0x888);
HV_AT(ro.version, 0x4000);
HV_AT(ro.exit.vmexit_reason, 0x4008);
HV_AT(ro.exit.vmexit_esr, 0x4010);
HV_AT(ro.exit.vmexit_iss, 0x4018);
HV_AT(ro.exit.vmexit_far, 0x4020);
HV_AT(ro.exit.vmexit_ipa, 0x4028);
HV_AT(ro.controls, 0x4030);
HV_AT(ro.controls.virtual_timer_offset, 0x4060);
HV_AT(ro.controls.hcrx_el2, 0x4100);
HV_AT(ro.valid, 0x4108);
HV_AT(ro.gic, 0x4120);
HV_AT(ro.svcr, 0x4138);
HV_AT(ro.svl, 0x4140);
HV_AT(ro.sme_state, 0x4148);
HV_AT(ro.amx_state, 0x4150);
_Static_assert(offsetof(hv_capabilities_t, ctr_el0) == 0xb0, "ctr_el0");
_Static_assert(offsetof(hv_capabilities_t, id_aa64) == 0x148, "id_aa64");
_Static_assert(offsetof(hv_capabilities_t, max_ipa_bits_4k) == 0x1a1, "max_ipa_bits_4k");
_Static_assert(offsetof(hv_capabilities_t, max_svl) == 0x1b1, "max_svl");
_Static_assert(sizeof(arm_guest_context_t) == 0x8000, "arm_guest_context_t");
#undef HV_AT

/* For a guest that runs guests itself. The Raspberry Pi's processor cannot do that. */
typedef struct hv_nested_call_params hv_nested_call_params_t;
