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
/* The GPU's plug-in for WindowServer, see bsd/kern/gpu_page.c */
#ifndef _KERN_GPU_PAGE_H_
#define _KERN_GPU_PAGE_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vnode;
struct mount;
struct vfs_context;

__BEGIN_DECLS

extern bool gpu_page_awaits_mount, gpu_page_in_use;

int gpu_page_copy(const char *plugin);
int gpu_answer(char *plugin, size_t size);
void gpu_page_mounted(struct vfs_context *ctx, struct mount *mp);
void gpu_page_begin(void);
void gpu_page_end(void);
void gpu_plugin_mapped(struct vnode *file);
bool gpu_folder_is_empty(struct vnode *folder);

bool current_proc_is_windowserver(void);                        /* kern_exec.c */
bool current_proc_starts_windowserver(void);

int IOGraphicsForWindowServer(char *plugin, size_t size);       /* IOKitBSDInit.cpp */
void IOHideMetalPlugin(bool hide);
bool IOInRecovery(void);
bool IOPageInMemory(const uint8_t **data, size_t *length, uint8_t sum[32], const char **wrong);

__END_DECLS

#endif /* _KERN_GPU_PAGE_H_ */
