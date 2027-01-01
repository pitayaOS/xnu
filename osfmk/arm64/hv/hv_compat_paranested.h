/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Versions of the shared block, between a Mac and a macOS guest that runs guests itself.
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md. Apple's file of this name is not published. Names and types come
 * from Apple's published unit tests (tests/unit/hypervisor, tests/unit/mocks/osfmk/mock_hv*) and how they use them.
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

#include <stdint.h>

/* Not needed on the Raspberry Pi. Here so that the tests compile. */
typedef uint16_t hv_context_version_major_t;         /* the tests pass versions as 16-bit numbers [I] */

/* Probably sizes and offsets of the shared block, to compare two kernels [I]. The fields are not known. */
typedef struct {
	uint64_t unknown;
} hv_paranested_measurement_t;
#define HV_PARANESTED_MEASUREMENT_T_CONSTRUCTOR { .unknown = 0 }
