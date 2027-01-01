/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * The guest's memory: second-stage tables with 16 KB pages, and the program's pages behind them.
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
#include <arm64/hv/hv_interface.h>
#include <arm64/hv/hv_objects.h>

#define HV_IPA_BITS 36                               /* 64 GB: one second-level table */

void hv_space_startup(void);                         /* once, at boot */

/* Makes the machine's own space, empty [t]. */
hv_return_t hv_space_create_default(hv_vm_t *vm, const hv_vm_create_t *args);
void hv_space_destroy(hv_vm_t *vm);

hv_return_t hv_space_map(hv_vm_t *vm, const hv_vm_map_item_t *item);
hv_return_t hv_space_unmap(hv_vm_t *vm, const hv_vm_map_item_t *item);
hv_return_t hv_space_protect(hv_vm_t *vm, const hv_vm_map_item_t *item);

hv_return_t hv_space_fault(hv_vm_t *vm, uint64_t ipa);

/* Writes what the program has put into the memory out of the caches, for a guest that runs without them. */
void hv_space_clean(hv_vm_t *vm);

uint64_t hv_space_vtcr(void);

/* For kern.hv: pages that are held fixed for guests, and valid entries in their tables. */
uint64_t hv_space_held_pages(void);
uint64_t hv_space_entries(void);

#if HV_NESTED
/* Makes another one and writes its number to out_asid [T]. */
hv_return_t hv_space_create(hv_vm_t *vm, uint64_t min_ipa, uint64_t ipa_size, uint32_t granule, uint64_t *out_asid);
#endif
