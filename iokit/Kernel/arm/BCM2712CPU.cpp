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
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/cpc.h>
#include <machine/machine_cpc.h>
#include <kern/sched_prim.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSAtomic.h>
#include <machine/machine_routines.h>

#if defined(ARM64_BOARD_CONFIG_BCM2712)

#include <arm64/bcm2712_interrupt.h>
#include <IOKit/IOHibernatePrivate.h>

extern "C" void bcm2712_gic_set_ipi_handler(ipi_handler_t handler);
extern "C" vm_offset_t reset_vector_vaddr;
extern "C" void bcm_wait_for_all_cpus(void);
extern "C" kern_return_t IOCPURunPlatformQuiesceActions(void);
extern "C" kern_return_t IOCPURunPlatformActiveActions(void);
extern "C" processor_t thread_bind(processor_t processor);

static volatile SInt32 registeredCPUs;
static const char *bootCPURegistered = "BCM2712BootCPURegistered";

extern "C" void
bcm_wait_for_all_cpus(void)
{
	if (IOService::waitForService(
	    IOService::resourceMatching(gIOAllCPUInitializedKey)) == nullptr) {
		panic("BCM2712CPU: CPU initialization resource wait failed");
	}
}

#define super IOCPU

class BCM2712CPU : public IOCPU
{
	OSDeclareDefaultStructors(BCM2712CPU);

private:
	UInt32 physicalID;
	UInt64 psciEntryAddress;
	UInt32 psciID;                  /* PSCI CPU_ON target: "psci-mpidr" (QEMU) or "reg" */
	const OSSymbol *cpuName;
	bool countersInterrupt;         /* registered, and proven to be the right line */

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	kern_return_t startCPU(vm_offset_t start_paddr,
	    vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	void haltCPU(void) APPLE_KEXT_OVERRIDE;
	void signalCPU(IOCPU *target) APPLE_KEXT_OVERRIDE;
	const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(BCM2712CPU, IOCPU)

static bool
readDataProperty(IOService *provider, const char *name, void *value,
    unsigned int size)
{
	OSData *data = OSDynamicCast(OSData, provider->getProperty(name));
	if (data == nullptr || data->getLength() != size) {
		return false;
	}

	bcopy(data->getBytesNoCopy(), value, size);
	return true;
}

bool
BCM2712CPU::start(IOService *provider)
{
	/* cpus= and cpumask= can leave out cores that the device tree has. */
	if (readDataProperty(provider, "reg", &physicalID, sizeof(physicalID)) &&
	    ml_get_cpu_number(physicalID) < 0) {
		IOLog("BCM2712CPU: MPIDR 0x%x is not used\n", physicalID);
		return false;
	}
	if (!super::start(provider)) {
		return false;
	}

	if (!readDataProperty(provider, "reg", &physicalID,
	    sizeof(physicalID)) ||
	    !readDataProperty(provider, "psci-entry-addr", &psciEntryAddress,
	    sizeof(psciEntryAddress))) {
		panic("BCM2712CPU: CPU node has invalid register properties");
	}

	if (!readDataProperty(provider, "psci-mpidr", &psciID, sizeof(psciID))) {
		psciID = physicalID;
	}

	int logicalID = ml_get_cpu_number(physicalID);
	if (logicalID < 0) {
		panic("BCM2712CPU: unknown physical CPU %u", physicalID);
	}

	setCPUNumber((UInt32)logicalID);
	cpuName = OSSymbol::withCStringNoCopy("BCM2712CPU");

	const ml_topology_cpu_t *topology =
	    &ml_get_topology_info()->cpus[logicalID];
	ml_processor_info_t processorInfo = {};
	/*
	 * Nanoseconds; shorter delays spin. With 0 even IODelay(1) blocks and costs a timer
	 * interrupt and two context switches.
	 */
	processorInfo.powergate_latency = 20000;
	processorInfo.cpu_id = static_cast<cpu_id_t>(this);
	processorInfo.phys_id = topology->phys_id;
	processorInfo.log_id = topology->cpu_id;
	processorInfo.cluster_id = topology->cluster_id;
	processorInfo.cluster_type = topology->cluster_type;
	processorInfo.l2_cache_id = topology->l2_cache_id;
	processorInfo.l2_cache_size = topology->l2_cache_size;
	processorInfo.l3_cache_id = topology->l3_cache_id;
	processorInfo.l3_cache_size = topology->l3_cache_size;

	perfmon_interrupt_handler_func pmiHandler;
	/* AP startup can immediately cause an IPI from the boot CPU. */
	if (logicalID != ml_get_boot_cpu_number() &&
	    IOService::waitForService(IOService::resourceMatching(bootCPURegistered)) == nullptr) {
		panic("BCM2712CPU: boot CPU registration wait failed");
	}
	kern_return_t result = ml_processor_register(&processorInfo,
	    &machProcessor, &ipi_handler, &pmiHandler);
	if (result != KERN_SUCCESS) {
		panic("BCM2712CPU: ml_processor_register(%d) failed: %d",
		    logicalID, result);
	}

	IOLog("BCM2712CPU: registered CPU %d (MPIDR 0x%x)\n",
	    logicalID, physicalID);
	if (logicalID == ml_get_boot_cpu_number()) {
		IOService::publishResource(bootCPURegistered, kOSBooleanTrue);
	}
	if ((UInt32)OSIncrementAtomic(&registeredCPUs) + 1 ==
	    ml_get_cpu_count()) {
		ml_cpu_init_completed();
		IOService::cpusRunning();
		IOService::publishResource(gIOAllCPUInitializedKey,
		    kOSBooleanTrue);
	}
#if CONFIG_CPU_COUNTERS
	if (cpc_cpmu_supported) {
		/* On the core itself: a thread there finds its part of the GIC ready, and no other core can reach its PPIs. */
		thread_bind(machProcessor);
		thread_block(THREAD_CONTINUE_NULL);
		PE_cpu_perfmon_interrupt_install_handler(pmiHandler);

		/*
		 * The right line? A wrong one that is already up would never end, so it is not even switched on. The handler of
		 * the right one clears this made-up overflow of the cycle counter, and counts nothing.
		 */
		OSData *lines = OSDynamicCast(OSData, provider->getProperty("interrupts"));
		if (lines != nullptr && lines->getLength() >= 2 * sizeof(bcm2712_irq_spec) &&
		    !bcm2712_gic_pending(static_cast<const bcm2712_irq_spec *>(lines->getBytesNoCopy())[1].intid)) {
			PE_cpu_perfmon_interrupt_enable(this, true);
			__builtin_arm_wsr64("PMOVSSET_EL0", 1ULL << 31);
			IODelay(10);
			countersInterrupt = !(__builtin_arm_rsr64("PMOVSCLR_EL0") & (1ULL << 31));
		}
		if (!countersInterrupt) {
			cpc_pmi_supported = false;
			provider->unregisterInterrupt(1);
			__builtin_arm_wsr64("PMOVSCLR_EL0", 1ULL << 31);
			IOLog("BCM2712CPU: no interrupt from the counters of CPU %d: no sampling with them, and only "
			    "cycles and instructions are counted\n", logicalID);
		}
		thread_bind(PROCESSOR_NULL);
	}
#endif /* CONFIG_CPU_COUNTERS */
	registerService();
	return true;
}

void
BCM2712CPU::initCPU(bool boot)
{
	bcm2712_gic_set_ipi_handler(ipi_handler);
#if HIBERNATION
	if (!boot && getCPUNumber() == (UInt32)ml_get_boot_cpu_number() &&
	    gIOHibernateState == kIOHibernateStateWakingFromHibernate) {
		bcm2712_gic_restart();
	}
#endif /* HIBERNATION */
	bcm2712_gic_init_cpu();
	if (!boot && countersInterrupt) {
		/* See start(): bcm2712_gic_init_cpu() has switched it off if it is a PPI. */
		getProvider()->enableInterrupt(1);
	}
	setCPUState(kIOCPUStateRunning);

	/* The first IPI enables XNU's software signal path on this CPU. */
	signalCPU(this);

	if (!boot && getCPUNumber() == (UInt32)ml_get_boot_cpu_number()) {
		IOCPURunPlatformActiveActions();
	}
}

kern_return_t
BCM2712CPU::startCPU(__unused vm_offset_t start_paddr,
    __unused vm_offset_t arg_paddr)
{
	UInt64 resetAddress = ml_vtophys(reset_vector_vaddr);
	bool waits = getCPUState() == kIOCPUStateStopped;       /* in arm64_prepare_for_sleep(), or on its last steps there */
#if HIBERNATION
	waits = waits && gIOHibernateState != kIOHibernateStateWakingFromHibernate;
#endif /* HIBERNATION */
	if (waits) {
		bcm2712_sleep_call_core((int)getCPUNumber());
		return KERN_SUCCESS;
	}
	int64_t result = bcm2712_psci_cpu_on(psciID, psciEntryAddress,
	    resetAddress);
	if (result != 0) {
		printf("BCM2712CPU: PSCI CPU_ON MPIDR 0x%x entry 0x%llx "
		    "context 0x%llx failed: %lld\n", physicalID, psciEntryAddress,
		    resetAddress, result);
		return KERN_FAILURE;
	}
	return KERN_SUCCESS;
}

void
BCM2712CPU::signalCPU(IOCPU *target)
{
	BCM2712CPU *bcmTarget = OSDynamicCast(BCM2712CPU, target);
	if (bcmTarget == nullptr) {
		panic("BCM2712CPU: cannot signal a non-BCM2712 CPU");
	}
	bcm2712_gic_send_ipi(bcmTarget->physicalID);
}

void
BCM2712CPU::quiesceCPU(void)
{
	/* On this core itself, the last thing it does. It comes back through arm_init_cpu() and initCPU(). */
	if (getCPUNumber() == (UInt32)ml_get_boot_cpu_number()) {
		IOCPURunPlatformQuiesceActions();
	}
	ml_arm_sleep();
}

void
BCM2712CPU::haltCPU(void)
{
	/* Before a sleep, on the first core. processor_sleep() follows, and quiesceCPU() on the core itself. */
	setCPUState(kIOCPUStateStopped);
}

const OSSymbol *
BCM2712CPU::getCPUName(void)
{
	return cpuName;
}

#endif /* ARM64_BOARD_CONFIG_BCM2712 */
