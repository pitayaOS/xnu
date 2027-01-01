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
#include <pexpert/arm64/board_config.h>

#if HAS_ERRATA_4193800 || ARM_SPECTRE_BHB_LOOP
#include <arm64/tlb.h>
#include <kern/misc_protos.h>
#include <kern/startup.h>
#include <machine/static_if.h>

/*
 * What the kernel does about faults of the Cortex-A76 (r4p1). Both are on by default. Switched off with a
 * boot argument they cost one NOP each.
 *
 * tlbi_twice=0: Arm's erratum 4193800, CVE-2025-10263 (Software Developer Errata Notice SDEN-885749). See
 * sync_tlb_flush() in tlb.h.
 *
 * bhb=0: CVE-2022-23960, "Spectre-BHB". A program or a virtual machine can fill the history of branches so that an indirect
 * branch in the kernel is predicted wrongly. 24 taken branches on the way into the kernel push that history out (Arm,
 * "Spectre-BHB: Speculative Target Reuse Attacks"). See CLEAR_BRANCH_HISTORY in cortex_a76_asm.h.
 */
#if HAS_ERRATA_4193800
STATIC_IF_KEY_DEFINE_TRUE(tlbi_twice);
#endif
#if ARM_SPECTRE_BHB_LOOP
STATIC_IF_KEY_DEFINE_TRUE(clear_branch_history);
#endif

__static_if_init_func
static void
cortex_a76_static_if_init(const char *args)
{
#if HAS_ERRATA_4193800
	if (static_if_boot_arg_uint64(args, "tlbi_twice", 1) == 0) {
		static_if_key_disable(tlbi_twice);
	}
#endif
#if ARM_SPECTRE_BHB_LOOP
	if (static_if_boot_arg_uint64(args, "bhb", 1) == 0) {
		static_if_key_disable(clear_branch_history);
	}
#endif
}
STATIC_IF_INIT(cortex_a76_static_if_init);

#if DEVELOPMENT || DEBUG
/* For the log of a test: what is really on */
__startup_func
static void
cortex_a76_print(void)
{
#if HAS_ERRATA_4193800
	printf("Cortex-A76: tlbi_twice=%d\n", probable_static_if(tlbi_twice) ? 1 : 0);
#endif
#if ARM_SPECTRE_BHB_LOOP
	printf("Cortex-A76: bhb=%d\n", probable_static_if(clear_branch_history) ? 1 : 0);
#endif
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, cortex_a76_print);
#endif /* DEVELOPMENT || DEBUG */

#endif /* HAS_ERRATA_4193800 || ARM_SPECTRE_BHB_LOOP */
