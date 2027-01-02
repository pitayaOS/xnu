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
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <machine/machine_routines.h>
#include <pexpert/device_tree.h>

#if defined(ARM64_BOARD_CONFIG_BCM2712)

#include <arm64/bcm2712_interrupt.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <IOKit/IOHibernatePrivate.h>
#include <arm64/bcm2712_entropy.h>
#include "BCM2712FirmwareCalls.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#if HIBERNATION
extern bool gIOHibernateAllowed;                        /* IOHibernateIO.cpp */
#endif /* HIBERNATION */
extern clock_sec_t IOPMConvertCalendarToSeconds(const IOPMCalendarStruct *dt);  /* IOPMrootDomain.cpp */

#define super IODTPlatformExpert

class BCM2712PlatformExpert : public IODTPlatformExpert
{
	OSDeclareDefaultStructors(BCM2712PlatformExpert);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	int haltRestart(unsigned int type) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *rootEntry) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
	void PMRegisterDevice(IOService *nub, IOService *device) APPLE_KEXT_OVERRIDE;
	long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	void sleepKernel(void) APPLE_KEXT_OVERRIDE;

private:
	IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) APPLE_KEXT_OVERRIDE;
	IOReturn firmwareProperty(uint32_t tag, uint32_t *words, uint32_t count);
	bool clockRegister(bool set, uint32_t number, uint32_t *value);
	void takeAlarms(void);
	static IOReturn alarmChanged(OSObject *target, const OSSymbol *setting, OSObject *value, uintptr_t refcon);

	IOLock *_mailLock;
	vm_offset_t _mail, _message;
	bool _mailOwed;                                         /* the firmware still holds a timed-out message */
	volatile UInt32 _mailRefused[8];
	bool _clock;                                            /* the RTC answers and has a time */
	long _bootTime;                                         /* seconds since 1970, at mach_absolute_time() 0 */
	OSObject *_alarmHandle;
	uint32_t _wakeAfter;                                    /* seconds from the next sleep, 0: no */
	UInt32 _newAlarms;                                      /* a bit for each of kAlarms: set since the last wake */
};

OSDefineMetaClassAndStructors(BCM2712PlatformExpert, IODTPlatformExpert)

/* VideoCore property mailbox; message buffer below 4 GiB, outside kernel-managed memory */
static constexpr vm_offset_t kMailbox = 0x107c013880, kMessage = 0x06001000;
/*
 * With lowmem=1 (arm_vm_init.c) the VM may own kMessage. The end of the first 2 MB is above
 * TF-A and never part of the low region. It is not known whether the firmware can reach memory
 * beyond the first gigabyte.
 */
static constexpr vm_offset_t kMessageBelowPiece = 0x001bc000;
static constexpr vm_size_t kMessageSize = 4 * (PiFirmware::kPacketWords + 6);
static_assert(kMessageBelowPiece + kMessageSize <= 0x00200000);
extern "C" unsigned long gLowPhysSize, gDramBase;
static vm_offset_t
message_place(void)
{
	/* gDramBase is 0x80000 on the Pi, after TF-A, and 1 GB in QEMU. */
	return (gDramBase & ~0x3ffffffful) + (gLowPhysSize != 0 ? kMessageBelowPiece : kMessage);
}

extern "C" unsigned long gPhysBase, gPhysSize, gLowPhysBase, gDramSize;
static bool
overlaps(uint64_t base, uint64_t size, uint64_t other, uint64_t other_size)
{
	return base < other + other_size && other < base + size;
}

/*
 * IOSurface maps the memory of the node /vram and lets programs draw there, whatever its address is.
 * It waits forever for the node's nub, so a wrong node has to leave the tree.
 */
/* True: there is such memory, and programs will draw there */
static bool
check_picture_memory(void)
{
	IORegistryEntry *node = IORegistryEntry::fromPath("/vram", gIODTPlane);
	if (node == nullptr) {
		return false;
	}
	OSData *reg = OSDynamicCast(OSData, node->getProperty("reg"));
	uint64_t base = 0;
	uint32_t size = 0;
	const char *wrong = nullptr;
	if (reg == nullptr || reg->getLength() != sizeof(base) + sizeof(size)) {
		wrong = "its reg is not 12 bytes";
	} else {
		const uint8_t *bytes = (const uint8_t *)reg->getBytesNoCopy();
		memcpy(&base, bytes, sizeof(base));
		memcpy(&size, bytes + sizeof(base), sizeof(size));
		if (base == 0) {
			wrong = "the loader has not filled in the address";
		} else if (size == 0 || ((base | size) & PAGE_MASK) != 0) {
			wrong = "it is not whole pages";
		} else if (base < gDramBase || base - gDramBase >= gDramSize || size > gDramSize - (base - gDramBase)) {
			wrong = "it is not in the board's memory";
		} else if (overlaps(base, size, gPhysBase, gPhysSize) || overlaps(base, size, gLowPhysBase, gLowPhysSize) ||
		    overlaps(base, size, message_place(), kMessageSize)) {
			wrong = "the kernel uses that memory";
		}
	}
	if (wrong != nullptr) {
		printf("BCM2712: /vram is ignored: %s (0x%llx, 0x%x bytes)\n", wrong, base, size);
		node->detachAll(gIODTPlane);
	}
	node->release();
	return wrong == nullptr;
}

static long
uptime_seconds(void)
{
	/* Goes on while the machine sleeps, as macOS asks for the time after waking */
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return (long)(ns / NSEC_PER_SEC);
}


/*
 * Fast replies arrive within 1 ms, slow ones take 10 ms or more. IOSleep() can overrun. Callers
 * poll once more after false.
 */
static bool
firmwareWait(uint64_t since, uint64_t most)
{
	uint64_t passed;
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &passed);
	if (passed < NSEC_PER_MSEC) {
		IODelay(10);
	} else {
		IOSleep(1);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &passed);
	return passed < most;
}

/*
 * The reply overwrites `words`. Kexts, limited to the messages in BCM2712FirmwareCalls.h, use
 * callPlatformFunction("bcm2712-firmware", false, (void *)tag, words, (void *)count, NULL).
 * Messages that change the bootloader's EEPROM need the tag again in place of NULL.
 */
IOReturn
BCM2712PlatformExpert::firmwareProperty(uint32_t tag, uint32_t *words, uint32_t count)
{
	volatile uint32_t *mail = (volatile uint32_t *)_mail, *message = (volatile uint32_t *)_message;
	const uint32_t kEmpty = 1u << 30, kFull = 1u << 31, mine = (uint32_t)message_place() | 8;
	const uint64_t most = (PiFirmware::isBootloaderTag(tag) ? 3000 : 500) * NSEC_PER_MSEC;
	IOReturn result = kIOReturnTimeout;

	if (_mail == 0 || _message == 0 || _mailLock == nullptr) {
		return kIOReturnUnsupported;
	}
	if (count == 0 || count > PiFirmware::firmwareWordsMax(tag)) {
		return kIOReturnBadArgument;
	}
	IOLockLock(_mailLock);
	/*
	 * After a timeout the firmware may still read the shared buffer and reply late. The buffer
	 * must not be rewritten before that reply.
	 */
	bool more = true;
	uint64_t since = mach_absolute_time();
	for (int taken = 0; taken < 50000;) {
		if (!(mail[6] & kEmpty)) {
			taken++;
			if (mail[0] == mine) {
				_mailOwed = false;
			}
		} else if (_mailOwed && more) {
			more = firmwareWait(since, most);
		} else {
			break;
		}
	}
	if (_mailOwed) {
		IOLockUnlock(_mailLock);
		return kIOReturnBusy;
	}
	message[0] = 4 * (count + 6);
	message[1] = 0;
	message[2] = tag;
	message[3] = 4 * count;
	message[4] = 0;
	for (uint32_t i = 0; i < count; i++) {
		message[5 + i] = words[i];
	}
	message[5 + count] = 0;
	__asm__ volatile ("dsb sy");
	if (!(mail[6] & kFull) && !(mail[14] & kFull)) {
		mail[8] = mine;
		_mailOwed = true;
		since = mach_absolute_time();
		for (more = true;; more = firmwareWait(since, most)) {
			if (!(mail[6] & kEmpty) && mail[0] == mine) {
				_mailOwed = false;
				__asm__ volatile ("dsb sy");
				result = message[1] == 1u << 31 && message[2] == tag && message[4] >> 31 ? kIOReturnSuccess : kIOReturnUnsupported;
				break;
			}
			if (!more) {
				break;
			}
		}
	}
	for (uint32_t i = 0; result == kIOReturnSuccess && i < count; i++) {
		words[i] = message[5 + i];
	}
	IOLockUnlock(_mailLock);
	return result;
}

IOReturn
BCM2712PlatformExpert::callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d)
{
	if (name != nullptr && name->isEqualTo("bcm2712-firmware")) {
		const uint32_t tag = (uint32_t)(uintptr_t)a, count = (uint32_t)(uintptr_t)c;
		uint32_t *words = (uint32_t *)b;
		if (words == nullptr || count == 0 || count > PiFirmware::firmwareWordsMax(tag)) {
			return kIOReturnBadArgument;
		}
		if (!PiFirmware::firmwareCallAllowed(tag, words, count, (uint32_t)(uintptr_t)d == tag)) {
			/* Logged once per tag, at most eight. */
			for (auto &refused : _mailRefused) {
				if (OSCompareAndSwap(0, tag == 0 ? ~0u : tag, &refused)) {
					if (tag == PiFirmware::kMonitorTag) {
						printf("BCM2712: a driver's message to the firmware was refused, tag 0x%08x, %u words\n", tag, count);
					} else {
						printf("BCM2712: a driver's message to the firmware was refused, tag 0x%08x, %u words, the first 0x%x\n", tag, count, words[0]);
					}
					break;
				} else if (refused == (tag == 0 ? ~0u : tag)) {
					break;
				}
			}
			return kIOReturnNotPermitted;
		}
		return firmwareProperty(tag, words, count);
	}
	/* IOPMrootDomain asks before the first sleep */
	if (name != nullptr && name->isEqualTo("IOPMSetSleepSupported")) {
		return kIOReturnSuccess;
	}
	/* a: UInt32 (*)(void *target), called while the machine sleeps, see bcm2712_sleep_check(). b: target, c: 1 add, 0 remove, d: a name for the log */
	if (name != nullptr && name->isEqualTo("bcm2712-wake-check")) {
		return bcm2712_sleep_check((uint32_t (*)(void *))a, b, c != nullptr, (const char *)d) ? kIOReturnSuccess : kIOReturnNoResources;
	}
	return super::callPlatformFunction(name, wait, a, b, c, d);
}

/* The PMIC's RTC. Register 0: seconds since 1970. */
bool
BCM2712PlatformExpert::clockRegister(bool set, uint32_t number, uint32_t *value)
{
	uint32_t words[2] = { number, set ? *value : 0 };
	if (firmwareProperty(set ? 0x00038087 : 0x00030087, words, 2) != kIOReturnSuccess) {
		return false;
	}
	*value = words[1];
	return true;
}

#if HIBERNATION
/* ml_arm_sleep(), once the image is written: the first core alone, nothing else runs */
static int
haltAfterImage(unsigned int type)
{
	return type == kPEHaltCPU ? (int)bcm2712_psci_system_off() : -1;
}
#endif /* HIBERNATION */

bool
BCM2712PlatformExpert::start(IOService *provider)
{
	/* Kexts may use the mailbox before super::start() returns. */
	IORegistryEntry *firmware = IORegistryEntry::fromPath("/arm-io/firmware", gIODTPlane);
	if (firmware != nullptr) {
		_mailLock = IOLockAlloc();
		_mail = ml_io_map(kMailbox, 0x40);
		_message = ml_io_map(message_place(), kMessageSize);
		OSSafeReleaseNULL(firmware);
	}

	const bool __unused pictures = check_picture_memory();
	bool result = super::start(provider);
	if (result) {
		bcm2712_entropy_start();
		const unsigned int max_cpus = ml_get_max_cpu_number() + 1;
		ml_set_max_cpus(max_cpus);

		/*
		 * Fallback for an RTC without an answer or power: /chosen/utc-time from the loader.
		 */
		const long floor = 1797552000;                  /* 2026-12-18: before that the RTC has lost power */
		uint32_t now = 0;
		bool answers = _mail != 0 && clockRegister(false, 0, &now);
		_clock = answers && now >= floor;
		uint32_t battery = 0;                           /* microvolts */
		if (answers && clockRegister(false, 7, &battery)) {
			setProperty("ClockBatteryMicrovolts", battery, 32);
			IOLog("BCM2712: the clock's battery has %u mV\n", battery / 1000);
		}
		long given = 0;
		IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData *time = chosen != nullptr ? OSDynamicCast(OSData, chosen->getProperty("utc-time")) : nullptr;
		if (time != nullptr && time->getLength() >= 8) {
			given = (long)*(const uint64_t *)time->getBytesNoCopy();
		}
		OSSafeReleaseNULL(chosen);
		IOLog("BCM2712: the board's clock %s %u, the loader says %ld\n", answers ? "says" : "does not answer", now, given);
		if (_clock) {
			_bootTime = (long)now - uptime_seconds();
		} else if (given != 0) {
			_clock = answers;
			setGMTTimeOfDay(given);
		}
		/* IOKitInitializeTime() waits up to 30 s for the IORTC resource. */
		publishResource("IORTC", this);
		takeAlarms();
#if HIBERNATION
		PE_halt_restart = haltAfterImage;
		/* powerd then takes and gives the settings of "pmset hibernatemode" */
		/* Neither memory below the kernel nor that of the pictures is in an image */
		if (gIOHibernateAllowed && gLowPhysSize == 0 && !pictures) {
			getPMRootDomain()->publishFeature(kIOHibernateFeatureKey);
		}
#endif /* HIBERNATION */
	}
	return result;
}

long
BCM2712PlatformExpert::getGMTTimeOfDay(void)
{
	return _bootTime != 0 ? _bootTime + uptime_seconds() : 0;
}

void
BCM2712PlatformExpert::setGMTTimeOfDay(long secs)
{
	_bootTime = secs - uptime_seconds();
	if (_clock) {
		uint32_t now = (uint32_t)secs;
		clockRegister(true, 0, &now);
	}
}

/*
 * The alarms of macOS. IOPMrootDomain keeps them, but passes them on only if a driver has asked for them.
 */
static const char * const kAlarms[3] = {
	kIOPMSettingAutoWakeCalendarKey, kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey,
};

IOReturn
BCM2712PlatformExpert::alarmChanged(OSObject *target, const OSSymbol *setting, OSObject *value, __unused uintptr_t refcon)
{
	BCM2712PlatformExpert *self = OSDynamicCast(BCM2712PlatformExpert, target);
	OSNumber *seconds = OSDynamicCast(OSNumber, value);

	if (self != nullptr && seconds != nullptr && setting->isEqualTo(kIOPMSettingDebugWakeRelativeKey)) {
		self->_wakeAfter = seconds->unsigned32BitValue();
	}
	for (unsigned int i = 0; self != nullptr && i < 3; i++) {
		if (setting->isEqualTo(kAlarms[i])) {
			OSBitOrAtomic(1U << i, &self->_newAlarms);
		}
	}
	return kIOReturnSuccess;                /* the others are read in sleepKernel() */
}

void
BCM2712PlatformExpert::takeAlarms(void)
{
	const OSSymbol *settings[5] = { };

	for (unsigned int i = 0; i < 3; i++) {
		settings[i] = OSSymbol::withCString(kAlarms[i]);
	}
	settings[3] = OSSymbol::withCString(kIOPMSettingDebugWakeRelativeKey);
	IOReturn result = getPMRootDomain()->registerPMSettingController(settings, alarmChanged, this, 0, &_alarmHandle);
	if (result != kIOReturnSuccess) {
		IOLog("BCM2712: no alarm wakes the machine from sleep (0x%x)\n", result);
	}
	for (unsigned int i = 0; i < 4; i++) {
		OSSafeReleaseNULL(settings[i]);
	}
}

void
BCM2712PlatformExpert::sleepKernel(void)
{
	clock_sec_t now;
	clock_usec_t microseconds;
	int64_t first = _wakeAfter != 0 ? _wakeAfter : INT64_MAX;
	uint64_t ticks = 0;

	clock_get_calendar_microtime(&now, &microseconds);
	for (unsigned int i = 0; i < 3; i++) {
		const OSSymbol *name = OSSymbol::withCString(kAlarms[i]);
		OSObject *value = getPMRootDomain()->copyPMSetting(const_cast<OSSymbol *>(name));
		OSData *data = OSDynamicCast(OSData, value);
		if (data != nullptr && data->getLength() >= sizeof(IOPMCalendarStruct)) {
			const IOPMCalendarStruct *date = (const IOPMCalendarStruct *)data->getBytesNoCopy();
			/*
			 * A date of zeros is none. One that has passed on the way down wakes at once, but only if it was set
			 * for this sleep: nobody takes an old one back, and it may have passed while the machine was awake.
			 */
			const int64_t in = date->month != 0 ? (int64_t)IOPMConvertCalendarToSeconds(date) - (int64_t)now : INT64_MIN;
			if (in > 0 || (in > -60 && (_newAlarms & 1U << i) != 0)) {
				first = MIN(first, MAX(in, 1));
			}
		}
		OSSafeReleaseNULL(value);
		name->release();
	}
	_wakeAfter = 0;
	if (first != INT64_MAX) {
		clock_interval_to_absolutetime_interval((uint32_t)MIN(first, UINT32_MAX), NSEC_PER_SEC, &ticks);
		ticks += mach_continuous_time();
	}
	bcm2712_sleep_set_alarm(ticks);

	super::sleepKernel();
	_newAlarms = 0;

#if HIBERNATION
	if (gIOHibernateState == kIOHibernateStateWakingFromHibernate) {
		/* The firmware has started anew, and owes no answer to a question from before */
		if (_mailLock != nullptr) {
			IOLockLock(_mailLock);
			_mailOwed = false;
			IOLockUnlock(_mailLock);
		}
		/* The counter stood still, the board's clock did not. IOPMrootDomain sets the calendar right after this. */
		uint32_t seconds = 0;
		if (_clock && clockRegister(false, 0, &seconds) && (long)seconds > _bootTime + uptime_seconds()) {
			clock_interval_to_absolutetime_interval((uint32_t)((long)seconds - _bootTime - uptime_seconds()), NSEC_PER_SEC, &ticks);
			hwclock_conttime_offset += ticks;
		}
		IOLog("BCM2712: back from hibernation\n");
		return;
	}
#endif /* HIBERNATION */
	const char *who;
	const uint32_t by = bcm2712_sleep_ended_by(&who);
	if (by == BCM2712_WOKEN_BY_ALARM && who == nullptr) {
		IOLog("BCM2712: woken by the alarm\n");
		getPMRootDomain()->claimSystemWakeEvent(this, kIOPMWakeEventSource, "rtc", nullptr);
	} else if (who != nullptr) {
		IOLog("BCM2712: woken by %s\n", who);
		getPMRootDomain()->claimSystemWakeEvent(this, kIOPMWakeEventSource, who, nullptr);
		if (by == BCM2712_WOKEN_BY_PERSON) {
			getPMRootDomain()->requestUserActive(this, who);        /* else only a dark wake, and soon asleep again */
		}
	} else {
		IOLog("BCM2712: woken by interrupt %u\n", by);
	}
}

int
BCM2712PlatformExpert::haltRestart(unsigned int type)
{
	/* Halting through the superclass ends in the "Halt/Restart Timed Out" panic after 30 s. */
	if (type == kPEHaltCPU || type == kPEUPSDelayHaltCPU) {
		int64_t error = bcm2712_psci_system_off();
		printf("BCM2712PlatformExpert: PSCI system off failed: %lld\n",
		    error);
		return -1;
	}
	if (type != kPERestartCPU && type != kPEPanicRestartCPU &&
	    type != kPEPanicRestartCPUNoCallouts) {
		return super::haltRestart(type);
	}

	int64_t result = bcm2712_psci_system_reset();
	printf("BCM2712PlatformExpert: PSCI system reset failed: %lld\n",
	    result);
	return -1;
}

void
BCM2712PlatformExpert::processTopLevel(IORegistryEntry *rootEntry)
{
	super::processTopLevel(rootEntry);

	IORegistryEntry *soc = rootEntry->childFromPath("arm-io", gIODTPlane);
	if (soc != nullptr) {
		createNubs(this, IODTFindMatchingEntries(soc, kIODTExclusive, nullptr));
		soc->release();
	}
}

/*
 * Apple's USB family needs the nub as power parent, not the root domain. A controller stays powered
 * only while its ports are its power children and request power, a port only while its device does.
 */
void
BCM2712PlatformExpert::PMRegisterDevice(IOService *nub, IOService *device)
{
	if (nub == nullptr || nub->addPowerChild(device) != IOPMNoErr) {
		super::PMRegisterDevice(nub, device);   /* a nub without power management */
	}
}

const char *
BCM2712PlatformExpert::deleteList(void)
{
	return "()";
}

const char *
BCM2712PlatformExpert::excludeList(void)
{
	/* Not 'cpus': Apple's tracing tools look for a service of that name, with the processors below it. */
	/*
	 * 'defaults' only in Recovery and for a macOS that starts from the BaseSystem image, as Apple's installer sets it up.
	 * The installer needs the AP nonce driver that matches it, and ignition needs AppleImage4, which matches it too.
	 * AppleImage4 then waits for an IOAESAccelerator: without a driver of that class the registry stays busy.
	 */
	DTEntry chosen;
	const char *text;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    ((SecureDTGetProperty(chosen, "osenvironment", (const void **)&text, &size) == kSuccess &&
	    size >= sizeof("recoveryos") && strncmp(text, "recoveryos", sizeof("recoveryos")) == 0) ||
	    (SecureDTGetProperty(chosen, "boot-objects-path", (const void **)&text, &size) == kSuccess && size > 1))) {
		return "('chosen', 'options')";
	}
	return "('chosen', 'defaults', 'options')";
}

#endif /* ARM64_BOARD_CONFIG_BCM2712 */
