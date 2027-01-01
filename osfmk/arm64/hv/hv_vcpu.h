/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * The virtual processor.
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
#include <stdbool.h>
#include <stddef.h>
#include <mach/vm_types.h>
#include <arm64/hv/hv_interface.h>
#include <arm64/hv/hv_objects.h>
#include <arm64/hv/hv_switch.h>

/*
 * What the switch to the guest and back needs. hv_switch.s knows the offsets (hv_switch.h). It is also the stack while
 * the guest runs, so it has to be aligned to 16 bytes.
 */
struct arm_host_context {
	arm_guest_context_t *guest_context;          /* the block of the guest that runs now [T] */
	uint64_t             trail;                  /* the UART's address: say each step there; 0: no */
	uint64_t             scratch[2];

	/* The guest's, worked out by the kernel. Nothing of it is read from the page that the program can write. */
	struct {
		uint64_t hcr_el2;
		uint64_t cptr_el2;
		uint64_t mdcr_el2;
		uint64_t cnthctl_el2;
		uint64_t vmpidr_el2;
		uint64_t vpidr_el2;
		uint64_t cntvoff_el2;
		uint64_t vtcr_el2;
		uint64_t vttbr_el2;
		uint64_t spsr_el2;
	} guest;

	/* The Mac's, saved on entry. */
	struct {
		uint64_t sp_el0;
		uint64_t sp_el2;
		uint64_t tpidr_el1;
		uint64_t tpidr_el0;
		uint64_t tpidrro_el0;
		uint64_t hcr_el2;
		uint64_t cptr_el2;
		uint64_t mdcr_el2;
		uint64_t cnthctl_el2;
		uint64_t mdscr_el1;
		uint64_t vbar_el2;
		uint64_t vmpidr_el2;
		uint64_t vpidr_el2;
		uint64_t unused;
	} host;

	/* Why the guest stopped. */
	struct {
		uint64_t type;                       /* HV_EXIT_* */
		uint64_t esr_el2;
		uint64_t far_el2;
		uint64_t hpfar_el2;
		uint64_t par_el1;                    /* the guest's own translation of far, for a permission fault */
	} exit;

	uint64_t             flush_local_tlb;        /* before entering [t] */
#if HV_NESTED
	vm_map_t             guest_map;              /* its memory [T] */
#endif
} __attribute__((aligned(16)));

#define HV_SWITCH_AT(field, offset) _Static_assert(offsetof(struct arm_host_context, field) == (offset), #field)
HV_SWITCH_AT(guest_context, HV_SWITCH_CONTEXT);
HV_SWITCH_AT(trail, HV_SWITCH_TRAIL);
HV_SWITCH_AT(scratch, HV_SWITCH_SCRATCH);
HV_SWITCH_AT(guest, HV_SWITCH_GUEST);
HV_SWITCH_AT(host, HV_SWITCH_HOST);
HV_SWITCH_AT(exit, HV_SWITCH_EXIT);
HV_SWITCH_AT(flush_local_tlb, HV_SWITCH_FLUSH);
#undef HV_SWITCH_AT

typedef struct hv_debug_pair {
	uint64_t value;
	uint64_t control;
} hv_debug_pair_t;

struct hv_vcpu {
	arm_host_context_t   host_context;           /* a structure, not a pointer [T] */
	arm_guest_context_t *kif;                    /* the shared block, in the kernel's map [T] */
	mach_vm_address_t    user_address;           /* the same in the program */
	/* Parts of the block that are not in the same place in each macOS; hv_layout_t. */
	arm_guest_controls_t *asked;
	struct hv_debug_pair *debug_registers;       /* 16 breakpoints, 16 watchpoints */
	uint64_t             *changed;
	uint64_t             *time_in_guest;
	hv_vm_t             *vm;                     /* [T] */
	uint64_t             id;
	bool                 has_run;
	bool                 had_mmu;                /* the guest has had its MMU on */
	bool                 debug;                  /* one of these is on: */
	hv_debug_pair_t      breakpoint[16];         /* the guest's, checked; the Mac's while the guest runs */
	hv_debug_pair_t      watchpoint[16];
#if HV_NESTED
	uint64_t             generation;             /* [t] */
	hv_nested_vcpu_t    *nested_vcpu;            /* NULL: the guest itself runs [T] */
#endif
};

/* The processor that belongs to the current thread [t]. */
hv_vcpu_t *hv_get_vcpu(void);
void hv_set_vcpu(hv_vcpu_t *vcpu);                   /* [T] */

/* Handlers of calls from the program. */
hv_return_t hv_trap_vcpu_run(uint64_t arg);          /* [t] */
#if HV_NESTED
hv_return_t hv_trap_vcpu_set_address_space(hv_vm_space_t space); /* [T] */
#endif

/* hv_switch.s: enters the guest and returns when it stops [T]. All interrupts have to be off. */
void hv_enter_guest(arm_guest_context_t *guest_context, arm_host_context_t *host_context);

/*
 * The board's: does the virtual timer of EL1 interrupt this core? The kernel at EL2 does not use that timer itself.
 * All interrupts have to be off.
 */
void ml_guest_timer_interrupt(bool on);

/* hv_switch.s: removes all of a machine's entries from all TLBs. */
void hv_flush_tlb(uint64_t vttbr, uint64_t vtcr, uint64_t hcr);

#define HV_HCR_TLB ((1ULL << 0) | (1ULL << 31) | (1ULL << 34)) /* VM, RW, E2H */
