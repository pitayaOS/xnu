/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * First version: Tanuj Ravi Rao, September 2026, https://github.com/tansanrao/xnu; see CREDITS.md.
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
/*
 * Starts the statically linked libpthread. It must register before machine_lockdown(), which seals
 * the shims' function table.
 */

#include <mach/kmod.h>
#include <kern/debug.h>
#include <kern/startup.h>

extern kern_return_t pthread_start(kmod_info_t *info, void *data);

__startup_func
static void
pthread_static_start(void)
{
	kern_return_t result = pthread_start(NULL, NULL);
	if (result != KERN_SUCCESS) {
		panic("static pthread component failed to start: %d", result);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, pthread_static_start);
