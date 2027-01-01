/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Names of the kernel's objects.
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

typedef struct hv_vm hv_vm_t;                        /* a machine; one per task */
typedef struct hv_vcpu hv_vcpu_t;                    /* a virtual processor; belongs to one thread */
typedef struct hv_nested_vm hv_nested_vm_t;
typedef struct hv_nested_vcpu hv_nested_vcpu_t;
typedef struct hv_map_entry hv_map_entry_t;
typedef struct arm_host_context arm_host_context_t;
