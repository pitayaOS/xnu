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
#ifndef _ARM64_CORTEX_A76_ASM_H_
#define _ARM64_CORTEX_A76_ASM_H_

#include <pexpert/arm64/board_config.h>

#if ARM_SPECTRE_BHB_LOOP
#include <arm64/static_if_asm.h>

/*
 * CLEAR_BRANCH_HISTORY <register>
 *
 * Pushes what user space or a virtual machine left in the processor's history of branches out of it, before the kernel's
 * first indirect branch (CVE-2022-23960). There must be none between the vector and here.
 *
 * Changes the register and the flags.
 */
.macro CLEAR_BRANCH_HISTORY tmp
	STATIC_BRANCH_IF_DISABLED(clear_branch_history, Lbranch_history_done_\@)
	mov		\tmp, #(ARM_SPECTRE_BHB_LOOP)
Lbranch_history_loop_\@:
	b		Lbranch_history_next_\@
Lbranch_history_next_\@:
	subs	\tmp, \tmp, #1
	b.ne	Lbranch_history_loop_\@
	dsb		nsh									// No speculation past here with the old history
	isb
Lbranch_history_done_\@:
.endmacro
#else
.macro CLEAR_BRANCH_HISTORY tmp
.endmacro
#endif /* ARM_SPECTRE_BHB_LOOP */

#endif /* _ARM64_CORTEX_A76_ASM_H_ */
