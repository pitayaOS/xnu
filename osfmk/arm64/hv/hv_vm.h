/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * The machine.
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
#include <sys/queue.h>
#include <os/refcnt.h>
#include <kern/bits.h>
#include <kern/locks.h>
#include <mach/vm_prot.h>
#include <mach/vm_types.h>
#include <mach/memory_object_types.h>
#include <arm64/hv/hv_interface.h>
#include <arm64/hv/hv_objects.h>
#if HV_NESTED
#include <arm64/hv/hv_compat_paranested.h>
#endif

/* At least 2 of each [T: the tests use numbers 0 and 1]. */
#define HV_VCPU_MAX      64                          /* the framework says 64 to every program */
#define HV_NESTED_VM_MAX 8

extern lck_grp_t hv_lck_grp;                         /* [T] */

struct hv_region;

#if HV_NESTED /* Guests in guests: not on the Raspberry Pi. Only for compiling Apple's unit tests with these headers. */
/* Memory that a macOS guest has given to its own guest. */
struct hv_map_entry {
	LIST_ENTRY(hv_map_entry) entry_link;         /* [T] */
	upl_t                    upl;                /* holds the pages [t] */
	uint64_t                 ipa;                /* [T] */
	uint64_t                 size;               /* [T] */
};

enum hv_nested_vcpu_state {
	NESTED_VCPU_INVALID = 0,                     /* [T]: memory filled with zeros means this */
	NESTED_VCPU_IDLE,
	NESTED_VCPU_BUSY,
};

struct hv_nested_vcpu {
	arm_guest_context_t      *kif;               /* the shared block, in the kernel's map [T] */
	enum hv_nested_vcpu_state state;             /* [t] */
	bool                      notified;          /* asked to stop [t] */
	uint64_t                  generation;        /* another one on the same core: flush the TLB [t] */
	uint64_t                  nested_ro_context_ipa;  /* [t] */
	vm_prot_t                 nested_ro_context_prot; /* [t] */
};

struct hv_nested_vm {
	hv_vm_space_t    space;                      /* MACH_PORT_NULL: not in use [t] */
	hv_nested_vcpu_t vcpu_byid[HV_VCPU_MAX];     /* structures, not pointers [T] */
};

/* One per core: which guest ran there last. */
typedef struct {
	uint64_t last_generation;
} hv_vm_percpu_t;
#endif /* HV_NESTED */

struct hv_vm {
	lck_mtx_t  *mtx;                             /* memory and the table of processors [t] */
	os_refcnt_t references;                      /* the task's, and one for each processor */
	hv_vm_isa_t isa;                             /* [t] */

	/* The guest's memory: hv_space.c. */
	uint64_t                vttbr;               /* root table and VMID, as the processor wants it */
	uint64_t                ipa_end;
	uint64_t               *root;                /* second-level table: 2048 entries of 32 MB */
	vm_offset_t            *leaf;                /* the kernel's addresses of the third-level tables */
	vm_map_t                memory;              /* a second mapping of the program's memory; nobody runs in it */
	LIST_HEAD(, hv_region)  regions;             /* what the program has mapped */

	struct {
		bool notified;                       /* asked to stop, from any thread; set atomically [t] */
		bool used;
		int  cpu;                            /* where it runs right now, or -1 */
	} vcpu_byid[HV_VCPU_MAX];                    /* structures, not pointers [T] */
	uint8_t last_on_cpu[MAX_CPUS];               /* number + 1 of the processor of this machine that ran there last */

#if HV_NESTED
	vm_map_t                           default_space;                  /* Apple's guest memory is a vm_map [t] */
	hv_vm_percpu_t                    *percpu;                         /* [t] */
	uint64_t                           guest_arm_hv_state_version;     /* [t] */
	bool                               paranested_enabled;             /* [t] */
	bool                               paranested_initialized;         /* [t] */
	const hv_paranested_measurement_t *shared_measurement;             /* [t] */
	hv_nested_vm_t                    *nested_vms[HV_NESTED_VM_MAX];   /* pointers [T] */
	bitmap_t                           nested_vm_id_online_mask[BITMAP_LEN(HV_NESTED_VM_MAX)]; /* [T] */
	uint64_t                           host_vm_id;                     /* [t] */
	LIST_HEAD(, hv_map_entry)          map_list_head;                  /* [T] */
#endif
};

/* Handlers of calls from the program: hv_trap.c. */
hv_return_t hv_vm_trap_create(uint64_t arg);
void hv_vm_release(hv_vm_t *vm);
