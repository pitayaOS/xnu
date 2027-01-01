/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Offsets for hv_switch.s; hv_vcpu.h checks them.
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md.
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

/* struct arm_host_context */
#define HV_SWITCH_CONTEXT 0x000
#define HV_SWITCH_TRAIL   0x008
#define HV_SWITCH_SCRATCH 0x010
#define HV_SWITCH_GUEST   0x020
#define HV_SWITCH_HOST    0x070
#define HV_SWITCH_EXIT    0x0e0
#define HV_SWITCH_FLUSH   0x108

/* arm_guest_context_t */
#define HV_CTX_X          0x008
#define HV_CTX_PC         0x108
#define HV_CTX_CPSR       0x110
#define HV_CTX_Q          0x140
#define HV_CTX_FPSR       0x340
#define HV_CTX_SHARED     0x350                      /* MDSCR_EL1 ... CSSELR_EL1 */
#define HV_CTX_BANKED     0x3b8                      /* TTBR0_EL1 ... CNTKCTL_EL1 */

/* What a guest may have in MDSCR_EL1: SS, TDCC, KDE, MDE. The rest is for an external debugger. */
#define HV_MDSCR_ALLOWED  0xb001

/* exit.type */
#define HV_EXIT_SYNC      0
#define HV_EXIT_IRQ       1
#define HV_EXIT_FIQ       2
#define HV_EXIT_SERROR    3
