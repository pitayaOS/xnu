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
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_BCM2712)
#include "BCM2712InterruptController.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>
#include <IOKit/IOHibernatePrivate.h>

#define super IOInterruptController
OSDefineMetaClassAndStructors(BCM2712InterruptController, IOInterruptController)

bool
BCM2712InterruptController::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	sourceCount = bcm2712_gic_intid_count() + 16 * BCM2712_GIC_MAX_CPUS;
	sources = IONewZero(Source, sourceCount);
	controllerLock = IOSimpleLockAlloc();
	reportCall = thread_call_allocate(reportUnowned, this);
	const OSSymbol *name = IODTInterruptControllerName(provider);
	if (!sources || !controllerLock || !reportCall || !name) {
		OSSafeReleaseNULL(name);
		return false;
	}
#if HIBERNATION
	setProperty(gIOPlatformActiveActionKey->getCStringNoCopy(), 0ULL, 32);
#endif /* HIBERNATION */
	/* Boot timers and CPU startup already use the GIC. Do not reset it here. */
	bcm2712_gic_set_dispatch(dispatch, this);
	getPlatform()->registerInterruptController(const_cast<OSSymbol *>(name), this);
	name->release();
	retain(); /* The IRQ callback has kernel lifetime. */
	registerService();
	IOLog("BCM2712GIC: registered %u INTIDs, per-CPU PPI banks\n",
	    bcm2712_gic_intid_count());
	return true;
}

/*
 * After a loss of power the GIC knows nothing any more. BCM2712CPU::initCPU() has started it; this gives it the lines
 * back. On the first core, before the others start and before any driver.
 */
void
BCM2712InterruptController::restart(void)
{
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(controllerLock);
	for (unsigned int i = 32; i < bcm2712_gic_intid_count(); i++) {
		if (sources[i].vector.interruptRegistered && bcm2712_gic_configure(&sources[i].spec) &&
		    !sources[i].vector.interruptDisabledSoft) {
			sources[i].vector.interruptDisabledHard = 0;
			bcm2712_gic_unmask(i);
		}
	}
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
}

IOReturn
BCM2712InterruptController::callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d)
{
	if (name == gIOPlatformActiveActionKey) {
#if HIBERNATION
		if (gIOHibernateState == kIOHibernateStateWakingFromHibernate) {
			restart();
		}
#endif /* HIBERNATION */
		return kIOReturnSuccess;
	}
	return super::callPlatformFunction(name, wait, a, b, c, d);
}

void
BCM2712InterruptController::free(void)
{
	if (reportCall) {
		thread_call_free(reportCall);
	}
	if (sources) {
		IODelete(sources, Source, sourceCount);
	}
	if (controllerLock) {
		IOSimpleLockFree(controllerLock);
	}
	super::free();
}

bool
BCM2712InterruptController::decode(IOService *nub, int source, bcm2712_irq_spec *spec)
{
	if (!nub || source < 0 || source >= nub->_numInterruptSources || !nub->_interruptSources) {
		return false;
	}
	const IOInterruptSource &entry = nub->_interruptSources[source];
	OSData *data = entry.vectorData;
	if (entry.interruptController != this || !data || data->getLength() != sizeof(*spec)) {
		return false;
	}
	bcopy(data->getBytesNoCopy(), spec, sizeof(*spec));
	return spec->intid >= 16 && spec->intid < bcm2712_gic_intid_count() &&
	       spec->intid != BCM2712_GIC_TIMER &&
	       (spec->type == kIOInterruptTypeEdge || spec->type == kIOInterruptTypeLevel) &&
	       spec->priority <= 0xe0 && (spec->priority & 0xf) == 0 &&
	       spec->cpu < ml_get_cpu_count() && spec->cpu < BCM2712_GIC_MAX_CPUS;
}

BCM2712InterruptController::Source *
BCM2712InterruptController::lookup(const bcm2712_irq_spec &spec)
{
	if (spec.intid < 32) {
		/* Controller lock held, IRQs masked. Remote PPI operations must be cross-called. */
		if (spec.cpu != bcm2712_gic_current_cpu()) {
			return nullptr;
		}
		return &sources[bcm2712_gic_intid_count() + spec.cpu * 16 + spec.intid - 16];
	}
	return &sources[spec.intid];
}

IOReturn
BCM2712InterruptController::registerInterrupt(IOService *nub, int source,
    void *target, IOInterruptHandler handler, void *refCon)
{
	bcm2712_irq_spec spec;
	if (!handler || !decode(nub, source, &spec)) {
		return kIOReturnBadArgument;
	}
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(controllerLock);
	Source *slot = lookup(spec);
	IOReturn result = kIOReturnSuccess;
	if (!slot) {
		result = kIOReturnNotPermitted;
	} else if (slot->vector.interruptRegistered || slot->removing) {
		result = kIOReturnNoResources;
	} else if (!bcm2712_gic_configure(&spec)) {
		result = kIOReturnUnsupported;
	} else {
		slot->spec = spec;
		IOInterruptVector &v = slot->vector;
		v.nub = nub;
		v.source = source;
		v.target = target;
		v.handler = handler;
		v.refCon = refCon;
		v.interruptDisabledSoft = v.interruptDisabledHard = 1;
		v.interruptRegistered = 1;
	}
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
	return result;
}

IOReturn
BCM2712InterruptController::unregisterInterrupt(IOService *nub, int source)
{
	bcm2712_irq_spec spec;
	if (!decode(nub, source, &spec)) {
		return kIOReturnBadArgument;
	}
	/* Waiting on our own interrupt stack would deadlock. */
	if (getPlatform()->atInterruptLevel() || !ml_get_interrupts_enabled()) {
		return kIOReturnNotPermitted;
	}
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(controllerLock);
	Source *slot = lookup(spec);
	if (!slot || slot->vector.nub != nub || slot->vector.source != source || slot->removing) {
		IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
		return kIOReturnNoInterrupt;
	}
	slot->removing = true;
	slot->vector.interruptDisabledSoft = slot->vector.interruptDisabledHard = 1;
	bcm2712_gic_mask(spec.intid);
	bcm2712_gic_set_pending(spec.intid, false);
	/* The handler still uses target and refCon while interruptActive is set. */
	while (slot->vector.interruptActive) {
		IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
		IOSleep(1);
		state = IOSimpleLockLockDisableInterrupt(controllerLock);
	}
	bzero(slot, sizeof(*slot));
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
	return kIOReturnSuccess;
}

IOReturn
BCM2712InterruptController::change(IOService *nub, int source, bool enabled)
{
	bcm2712_irq_spec spec;
	if (!decode(nub, source, &spec)) {
		return kIOReturnBadArgument;
	}
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(controllerLock);
	Source *slot = lookup(spec);
	if (!slot || slot->vector.nub != nub || slot->vector.source != source || slot->removing) {
		IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
		return kIOReturnNoInterrupt;
	}
	slot->vector.interruptDisabledSoft = !enabled;
	if (!enabled) {
		bcm2712_gic_mask(spec.intid);
		slot->vector.interruptDisabledHard = 1;
	} else if (!slot->vector.interruptActive) {
		bcm2712_gic_unmask(spec.intid);
		slot->vector.interruptDisabledHard = 0;
	}
	/* Thread context waits for a running handler. A handler may disable its own source. */
	if (!enabled && state && !getPlatform()->atInterruptLevel()) {
		while (slot->vector.interruptActive && slot->vector.nub == nub &&
		    slot->vector.source == source) {
			IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
			IOSleep(1);
			state = IOSimpleLockLockDisableInterrupt(controllerLock);
		}
	}
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
	return kIOReturnSuccess;
}

IOReturn BCM2712InterruptController::enableInterrupt(IOService *nub, int source)
{
	return change(nub, source, true);
}
IOReturn BCM2712InterruptController::disableInterrupt(IOService *nub, int source)
{
	return change(nub, source, false);
}

IOReturn
BCM2712InterruptController::getInterruptType(IOService *nub, int source, int *type)
{
	bcm2712_irq_spec spec;
	if (!type || !decode(nub, source, &spec)) {
		return kIOReturnBadArgument;
	}
	*type = spec.type;
	return kIOReturnSuccess;
}

IOReturn
BCM2712InterruptController::setPending(IOService *nub, int source, bool pending)
{
	bcm2712_irq_spec spec;
	if (!decode(nub, source, &spec)) {
		return kIOReturnBadArgument;
	}
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(controllerLock);
	Source *slot = lookup(spec);
	IOReturn result = kIOReturnNoInterrupt;
	if (slot && slot->vector.nub == nub && slot->vector.source == source && !slot->removing) {
		bcm2712_gic_set_pending(spec.intid, pending);
		result = kIOReturnSuccess;
	}
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
	return result;
}

IOReturn BCM2712InterruptController::causeInterrupt(IOService *nub, int source)
{
	return setPending(nub, source, true);
}

bool BCM2712InterruptController::dispatch(void *target, uint32_t intid)
{
	return static_cast<BCM2712InterruptController *>(target)->dispatchInterrupt(intid);
}

bool
BCM2712InterruptController::dispatchInterrupt(uint32_t intid)
{
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(controllerLock);
	bcm2712_irq_spec spec = { intid, 0, 0, bcm2712_gic_current_cpu() };
	Source *slot = lookup(spec);
	IOInterruptVector &v = slot->vector;
	bcm2712_gic_mask(intid);
	v.interruptDisabledHard = 1;
	if (!v.interruptRegistered) {
		/* Outside the lock, masking and clearing could hit a newly registered source. */
		bcm2712_gic_set_pending(intid, false);
		uint32_t cpu = bcm2712_gic_current_cpu();
		uint32_t word = intid / 32, bit = 1U << (intid % 32);
		if (!(reported[cpu][word] & bit)) {
			reported[cpu][word] |= bit;
			reportsPending[cpu][word] |= bit;
			thread_call_enter(reportCall);
		}
		IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
		return false;
	}
	if (v.interruptDisabledSoft || slot->removing) {
		/*
		 * An IAR in flight can arrive after disable. Reading IAR cleared a pending edge; a
		 * level comes again by itself.
		 */
		if (!slot->removing && slot->spec.type == kIOInterruptTypeEdge) {
			bcm2712_gic_set_pending(intid, true);
		}
		IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
		return true;
	}
	v.interruptActive = 1;
	IOInterruptHandler handler = v.handler;
	void *target = v.target;
	void *refCon = v.refCon;
	IOService *nub = v.nub;
	int source = v.source;
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);

	handler(target, refCon, nub, source);

	state = IOSimpleLockLockDisableInterrupt(controllerLock);
	v.interruptActive = 0;
	if (!v.interruptDisabledSoft && !slot->removing) {
		v.interruptDisabledHard = 0;
		bcm2712_gic_unmask(intid);
	}
	IOSimpleLockUnlockEnableInterrupt(controllerLock, state);
	return true;
}
void
BCM2712InterruptController::reportUnowned(thread_call_param_t target,
    __unused thread_call_param_t unused)
{
	auto controller = static_cast<BCM2712InterruptController *>(target);
	for (uint32_t cpu = 0; cpu < BCM2712_GIC_MAX_CPUS; cpu++) {
		for (uint32_t word = 0; word < 32; word++) {
			IOInterruptState state = IOSimpleLockLockDisableInterrupt(controller->controllerLock);
			uint32_t bits = controller->reportsPending[cpu][word];
			controller->reportsPending[cpu][word] = 0;
			IOSimpleLockUnlockEnableInterrupt(controller->controllerLock, state);
			while (bits) {
				uint32_t bit = (uint32_t)__builtin_ctz(bits);
				bits &= bits - 1;
				printf("BCM2712GIC: masked unowned INTID %u on CPU %u\n", word * 32 + bit, cpu);
			}
		}
	}
}
#endif /* ARM64_BOARD_CONFIG_BCM2712 */
