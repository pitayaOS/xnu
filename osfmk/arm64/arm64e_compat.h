/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md.
 *
 * Portions Copyright (c) 1999-2003 Apple Computer, Inc. All Rights
 * Reserved.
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
#ifndef ARM64E_COMPAT_H
#define ARM64E_COMPAT_H
#include <mach/memory_object_types.h>
#include <mach/mach_types.h>
#include <mach/thread_status.h>
#include <stdbool.h>

/* Undefined-instruction trap from a 64-bit user thread. True: resume at the PC in `state`. */
extern bool arm64e_compat_fixup(arm_saved_state_t *state);
extern void arm64e_out_of_stub(arm_saved_state_t *state);
extern bool arm64e_step_in_stub(arm_saved_state_t *state);

/* EOR3 in a kext. */
extern bool arm64e_kext_fixup(arm_context_t *context);

/* a64e_dyld=1: dyld's vnode and the file range of its __text. */
struct vnode;
extern void arm64e_compat_dyld(struct vnode *vnode, uint64_t text, uint64_t end);

/* The current process ends with an error. */
extern void arm64e_compat_failed(void);

/* Before a program runs, loaded from `start` to `end`: with a64e_stubs, a big one gets room for stubs near its code. */
extern void arm64e_compat_program(vm_map_t map, uint64_t start, uint64_t end);

/* Before vm_map_fork() locks the map, and after it has copied the map's entries. */
extern void arm64e_compat_fork(vm_map_t parent);
extern void arm64e_compat_forked(vm_map_t parent);

/* Patches all kexts of a kernel collection. Call before it is mapped read-only. */
extern void arm64e_compat_kexts(const void *collection, uintptr_t slide);

/* True if the cached page at `at` is validated and begins with these load commands. */
extern bool arm64e_compat_checked(memory_object_control_t file, uint64_t at, const void *commands, size_t bytes);

/*
 * Drops the pages with replaced instructions. Call before the file is written, truncated or mapped
 * writable. The file's writer count must already be raised, except with `ever`: nothing is replaced
 * in the file from then on. `ever` is for a truncate without an open file and for writable
 * mappings, which can outlive their descriptor.
 */
extern void arm64e_compat_written(memory_object_control_t file, bool ever);
extern bool arm64e_compat_reading(memory_object_control_t file, uint64_t from, uint64_t bytes);
/* A file of the shared cache with replaced instructions; between begin and end a piece of it is as on the disk. */
extern bool arm64e_compat_cache_file(memory_object_control_t file);
extern void arm64e_compat_cache_begin(memory_object_control_t file, uint64_t from, uint64_t bytes);
extern void arm64e_compat_cache_end(memory_object_control_t file);
extern void arm64e_compat_read(memory_object_control_t file);

#endif
