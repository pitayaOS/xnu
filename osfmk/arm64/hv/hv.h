/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * What the rest of the kernel needs.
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

#include <arm64/hv/hv_interface.h>

/* sleh.c: svc 0x80 with x16 = HV_TRAP_NUMBER. */
hv_return_t hv_trap(uint64_t call, uint64_t arg);

/* pcb.c and machine_task.c call these when a thread or task with a target ends [t]. */
void hv_callback_thread_destroy(void *target);
void hv_callback_task_destroy(void *target);
