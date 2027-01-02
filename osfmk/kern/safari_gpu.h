/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, January 2027; see CREDITS.md.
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
/* The GPU's plug-in for Safari's web pages, see bsd/kern/safari_gpu.c */
#ifndef _KERN_SAFARI_GPU_H_
#define _KERN_SAFARI_GPU_H_

#include <sys/cdefs.h>
#include <stdbool.h>

struct proc;

__BEGIN_DECLS

extern bool safari_gpu_waits;           /* not safarigpu=0, and WindowServer has not started yet */
extern int safari_gpu;                  /* sysctl kern.safari_gpu. 1: the plug-in is shown to Safari. 2: no longer named to it */

void safari_gpu_begin(void);
const char *safari_gpu_name(const char *plugin);
void safari_gpu_exit(struct proc *p, int status, bool code_signing);

__END_DECLS

#endif /* _KERN_SAFARI_GPU_H_ */
