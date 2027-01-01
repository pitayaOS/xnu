/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * First version: Tanuj Ravi Rao, September 2026, https://github.com/tansanrao/xnu.
 * Changed by Alex Garcia, December 2026; see CREDITS.md.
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
#ifndef _PEXPERT_ARM64_BCM2712_H
#define _PEXPERT_ARM64_BCM2712_H

#define NO_MONITOR 1
#define NO_ECORE 1
#define BCM2712 1

/*
 * KERNEL_EL2_SUPPORT (any board whose processor has VHE): the kernel runs at the exception level at which the boot loader
 * enters it, EL2 or EL1. All cores have to be entered at the same one. See BECOME_HOST_AT_EL2 in osfmk/arm64/start.s.
 * KERNEL_EL2_PHYSICAL_TIMER: at EL2 the kernel uses the timer CNTHP and not CNTHV, whose interrupt this chip does not
 * deliver.
 */
#define KERNEL_EL2_SUPPORT 1
#define KERNEL_EL2_PHYSICAL_TIMER 1
/*
 * Faults of the Cortex-A76 r4p1 that the kernel has to work round, see osfmk/arm64/cortex_a76.c.
 * HAS_ERRATA_4193800: a TLB invalidation for all cores has to be done twice.
 * ARM_SPECTRE_BHB_LOOP: this many branches on the way in from user space (CVE-2022-23960).
 */
#define HAS_ERRATA_4193800 1
#define ARM_SPECTRE_BHB_LOOP 24


#define __ARM_ARCH__ 8
#define __ARM_VMSA__ 8
#define __ARM_VFP__ 4
/* Cortex-A76 sets PAN on EL1 exception entry with XNU's SCTLR.SPAN=0. */
#define __ARM_PAN_AVAILABLE__ 1
#define __ARM_COHERENT_CACHE__ 1
/*
 * Do not define __ARM_COHERENT_IO__. A Cortex-A76 secondary with the MMU off does not see dirty
 * cache lines; CPU reset data needs real cache maintenance to the PoC.
 */
#define __ARM_IC_NOALIAS_ICACHE__ 1
#define __ARM_DEBUG__ 7
#define __ARM_ENABLE_SWAP__ 1
#define __ARM_V8_CRYPTO_EXTENSIONS__ 1

#define ARM_ARCH_TIMER 1

/*
 * macOS user space expects 47-bit addresses (full-page L1 table). physBase and virtBase must agree
 * modulo 32 MiB, one L2 block.
 */
#define __ARM_16K_PG__ 1
#ifndef ASSEMBLER
#define PL011_UART 1
#define PLATFORM_PANIC_LOG_DISABLED 1
#endif

#endif /* _PEXPERT_ARM64_BCM2712_H */
