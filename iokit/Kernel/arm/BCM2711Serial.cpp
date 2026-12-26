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
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_BCM2711)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <pexpert/arm/protos.h>

class BCM2711Serial : public IOService
{
	OSDeclareDefaultStructors(BCM2711Serial);
	bool installed;
	static void interrupt(OSObject *, void *, IOService *, int);
public:
	bool start(IOService *) APPLE_KEXT_OVERRIDE;
	void stop(IOService *) APPLE_KEXT_OVERRIDE;
};

#define super IOService
OSDefineMetaClassAndStructors(BCM2711Serial, IOService)

bool
BCM2711Serial::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	if (provider->registerInterrupt(0, this, interrupt) != kIOReturnSuccess) {
		return false;
	}
	installed = true;
	if (provider->enableInterrupt(0) != kIOReturnSuccess ||
	    serial_irq_enable(SERIAL_PL011_UART) != KERN_SUCCESS) {
		provider->unregisterInterrupt(0);
		installed = false;
		IOLog("BCM2711Serial: RX IRQ unavailable, using console polling\n");
	} else {
		IOLog("BCM2711Serial: PL011 RX/timeout IRQ ready\n");
	}
	registerService();
	return true;
}

void
BCM2711Serial::interrupt(__unused OSObject *target, __unused void *refCon,
    __unused IOService *provider, __unused int source)
{
	/* Mask and acknowledge in primary context. The serial keyboard thread
	 * drains RX and takes the tty lock; no tty work on the IRQ stack.
	 */
	if (serial_irq_filter(SERIAL_PL011_UART)) {
		serial_irq_action(SERIAL_PL011_UART);
	}
}

void
BCM2711Serial::stop(IOService *provider)
{
	if (installed) {
		serial_rx_irq_disable();
		provider->unregisterInterrupt(0);
		installed = false;
	}
	super::stop(provider);
}
#endif
