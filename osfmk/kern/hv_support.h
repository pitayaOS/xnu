/*
 * Copyright (c) 2018 Apple Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/* Changed by Alex Garcia, December 2026 (Hypervisor.framework on ARM); see CREDITS.md. */

#ifndef _KERN_HV_SUPPORT_H_
#define _KERN_HV_SUPPORT_H_

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#if defined(__x86_64__)
#include <kern/hv_support_kext.h>
#elif defined(__arm64__)
#include <kern/hv_support_kern.h>
#else
#error unsupported arch
#endif

extern int hv_disable;
#if defined(__arm64__)
extern unsigned int hv_max_address_spaces;           /* 0 if there is no support */
extern unsigned long long hv_ipa_size_16k;
extern unsigned long long hv_ipa_size_4k;
extern uint64_t hv_space_held_pages(void);
extern uint64_t hv_space_entries(void);
extern bool hv_check_is_on;                          /* from the first machine on */
extern void hv_check_free_page(uint32_t page);       /* panics if a guest still has it */
#if DEVELOPMENT || DEBUG
extern int hv_clean, hv_trail;                       /* tests; hv_space.c, hv_vcpu.c */
#endif
#endif

#if defined(__cplusplus)
}
#endif

#endif /* _KERN_HV_SUPPORT_H_ */
