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
#ifndef _BCM2712_INTERRUPT_CONTROLLER_H_
#define _BCM2712_INTERRUPT_CONTROLLER_H_

#include <IOKit/IOInterruptController.h>
#include <kern/thread_call.h>
#include <arm64/bcm2712_interrupt.h>

class BCM2712InterruptController : public IOInterruptController
{
	OSDeclareDefaultStructors(BCM2712InterruptController);

	struct Source {
		IOInterruptVector vector;
		bcm2712_irq_spec spec;
		bool removing;
	};
	Source *sources;
	unsigned int sourceCount;
	thread_call_t reportCall;
	uint32_t reported[BCM2712_GIC_MAX_CPUS][32];
	uint32_t reportsPending[BCM2712_GIC_MAX_CPUS][32];
	static void reportUnowned(thread_call_param_t, thread_call_param_t);

	bool decode(IOService *, int, bcm2712_irq_spec *);
	Source *lookup(const bcm2712_irq_spec &);
	IOReturn change(IOService *, int, bool);
	static bool dispatch(void *, uint32_t);
	bool dispatchInterrupt(uint32_t);
	void restart(void);

public:
	bool start(IOService *) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerInterrupt(IOService *, int, void *, IOInterruptHandler, void *) APPLE_KEXT_OVERRIDE;
	IOReturn unregisterInterrupt(IOService *, int) APPLE_KEXT_OVERRIDE;
	IOReturn getInterruptType(IOService *, int, int *) APPLE_KEXT_OVERRIDE;
	IOReturn enableInterrupt(IOService *, int) APPLE_KEXT_OVERRIDE;
	IOReturn disableInterrupt(IOService *, int) APPLE_KEXT_OVERRIDE;
	IOReturn causeInterrupt(IOService *, int) APPLE_KEXT_OVERRIDE;
	IOReturn setPending(IOService *, int, bool);
	IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) APPLE_KEXT_OVERRIDE;
};

#endif
