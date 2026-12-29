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
#ifndef _PEXPERT_ARM64_BCM2711_H
#define _PEXPERT_ARM64_BCM2711_H

#define NO_MONITOR 1
#define NO_ECORE 1
#define BCM2711 1

#define __ARM_ARCH__ 8
#define __ARM_VMSA__ 8
#define __ARM_VFP__ 4
#define __ARM_COHERENT_CACHE__ 1
/* Not __ARM_COHERENT_IO__: a core whose MMU is off does not see dirty cache lines. */
#define __ARM_IC_NOALIAS_ICACHE__ 1
#define __ARM_DEBUG__ 7
#define __ARM_ENABLE_SWAP__ 1

#define ARM_ARCH_TIMER 1

#ifndef ASSEMBLER
#define PL011_UART 1
#define PLATFORM_PANIC_LOG_DISABLED 1
#endif

#endif /* _PEXPERT_ARM64_BCM2711_H */
