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
/*
 * This kernel starts macOS 26 and macOS 27. Where the two need different things from it, `macos27` says which one runs.
 */
#ifndef _KERN_MACOS27_H_
#define _KERN_MACOS27_H_

#include <stdbool.h>
#include <mach/shared_region.h>

/* Set by amfi_interface_register(), before the first program starts. */
extern bool macos27;

/* The shared cache of macOS 27 and its slide need more than the 6 GB of macOS 26. */
static inline uint64_t
shared_region_size(void)
{
#if defined(__arm64__)
	if (macos27) {
		return 0x200000000ULL;
	}
#endif
	return SHARED_REGION_SIZE;
}

#endif /* _KERN_MACOS27_H_ */
