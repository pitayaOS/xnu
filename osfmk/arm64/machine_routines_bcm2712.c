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
#include <arm/cpu_data_internal.h>
#include <arm/rtclock.h>
#include <arm64/bcm2712_interrupt.h>
#if HYPERVISOR
#include <arm64/hv/hv_vcpu.h>
#endif
#include <machine/machine_cpu.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <kern/clock.h>
#include <IOKit/IOInterrupts.h>
#if DEVELOPMENT || DEBUG
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <kern/timer_call.h>
#endif

#define GICD_CTLR       0x000
#define GICD_TYPER      0x004
#define GICD_ISENABLER  0x100
#define GICD_ICENABLER  0x180
#define GICD_ISPENDR    0x200
#define GICD_ICPENDR    0x280
#define GICD_ICACTIVER  0x380
#define GICD_IPRIORITYR 0x400
#define GICD_ITARGETSR  0x800
#define GICD_ICFGR      0xc00
#define GICD_SGIR       0xf00
#define GICD_CPENDSGIR  0xf10
#define GICC_CTLR       0x000
#define GICC_PMR        0x004
#define GICC_BPR        0x008
#define GICC_IAR        0x00c
#define GICC_EOIR       0x010
#define GICC_APR        0x0d0
#define GICC_NSAPR      0x0e0
#define GICC_HPPIR      0x018

void bcm2712_gic_set_ipi_handler(ipi_handler_t handler);

#define PSCI_CPU_ON_64     0xc4000003U
#define PSCI_SYSTEM_OFF    0x84000008U
#define PSCI_SYSTEM_RESET  0x84000009U

static vm_offset_t gic_distributor_base;
static vm_offset_t gic_cpu_interface_base;
static _Atomic(ipi_handler_t) gic_ipi_handler;
static _Atomic(bcm2712_irq_dispatch_t) gic_dispatch;
static void *gic_dispatch_target;
static uint32_t gic_intids;
static uint64_t gic_exception_level;
SECURITY_READ_ONLY_LATE(uint32_t) bcm2712_gic_timer = BCM2712_GIC_TIMER_EL1;
static _Atomic uint32_t gic_validated;
static _Atomic uint32_t gic_targets[BCM2712_GIC_MAX_CPUS];

static inline uint32_t
gic_read32(vm_offset_t base, vm_offset_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
gic_write32(vm_offset_t base, vm_offset_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static inline void
gic_sync(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
gic_bit_write(uint32_t reg, uint32_t intid)
{
	gic_write32(gic_distributor_base, reg + (intid / 32) * 4,
	    1U << (intid % 32));
	gic_sync();
}

uint32_t bcm2712_gic_intid_count(void) { return gic_intids; }
uint32_t bcm2712_gic_current_cpu(void) { return getCpuDatap()->cpu_number; }
void bcm2712_gic_mask(uint32_t intid) { gic_bit_write(GICD_ICENABLER, intid); }
void bcm2712_gic_unmask(uint32_t intid) { gic_bit_write(GICD_ISENABLER, intid); }
bool
bcm2712_gic_pending(uint32_t intid)
{
	return (gic_read32(gic_distributor_base, GICD_ISPENDR + (intid / 32) * 4) >> (intid % 32)) & 1;
}

void
bcm2712_gic_set_pending(uint32_t intid, bool pending)
{
	gic_bit_write(pending ? GICD_ISPENDR : GICD_ICPENDR, intid);
}

bool
bcm2712_gic_configure(const struct bcm2712_irq_spec *spec)
{
	uint32_t target = os_atomic_load(&gic_targets[spec->cpu], acquire);
	if (target == 0) {
		return false;
	}
	uint32_t intid = spec->intid;
	bcm2712_gic_mask(intid);
	bcm2712_gic_set_pending(intid, false);
	/* BL31 puts normal-world sources in Group 1; GICD_IGROUPR is secure-only. */
	*(volatile uint8_t *)(gic_distributor_base + GICD_IPRIORITYR + intid) = (uint8_t)spec->priority;
	if (intid >= 32) {
		*(volatile uint8_t *)(gic_distributor_base + GICD_ITARGETSR + intid) = (uint8_t)target;
	}
	uint32_t reg = GICD_ICFGR + (intid / 16) * 4;
	uint32_t bit = 2U << (2 * (intid % 16));
	uint32_t config = gic_read32(gic_distributor_base, reg) & ~bit;
	if (spec->type == kIOInterruptTypeEdge) {
		config |= bit;
	}
	gic_write32(gic_distributor_base, reg, config);
	gic_sync();
	/* Some PPIs have a fixed trigger mode. */
	return (gic_read32(gic_distributor_base, reg) & bit) == (config & bit) &&
	       *(volatile uint8_t *)(gic_distributor_base + GICD_IPRIORITYR + intid) == (uint8_t)spec->priority;
}

void
bcm2712_gic_set_dispatch(bcm2712_irq_dispatch_t dispatch, void *target)
{
	if (os_atomic_load(&gic_dispatch, acquire) != NULL) {
		panic("BCM2712: duplicate GIC controller");
	}
	gic_dispatch_target = target;
	os_atomic_store(&gic_dispatch, dispatch, release);
}

static void
bcm2712_gic_handle_irq(__unused void *target, __unused void *refCon,
    __unused void *nub, __unused int source)
{
	uint32_t iar = gic_read32(gic_cpu_interface_base, GICC_IAR);
	uint32_t intid = iar & 0x3ffU;
	uint32_t cpu = bcm2712_gic_current_cpu();

	if (intid == 1023) {
		return; /* 1023 takes no EOI. */
	}
	if (intid >= BCM2712_GIC_MAX_INTIDS || intid >= gic_intids) {
		/* 1022 is a wrong-group response. */
		panic("BCM2712: invalid/special GIC IAR 0x%x on CPU %u", iar, cpu);
	}
	if (intid == BCM2712_GIC_TIMER) {
		getCpuDatap()->cpu_decrementer = (uint32_t)-1;
		rtclock_intr(TRUE);
	} else if (intid == BCM2712_GIC_IPI) {
		ipi_handler_t handler = os_atomic_load(&gic_ipi_handler, acquire);
		if (handler == NULL) {
			panic("BCM2712: IPI arrived before handler registration");
		}
		handler();
#if HYPERVISOR
	} else if (intid == BCM2712_GIC_GUEST_TIMER && gic_exception_level == PSR64_MODE_EL2) {
		/* It has ended the guest's run, and hv_switch.s has switched the timer off since: nothing is left to do. */
#endif
	} else {
		bcm2712_irq_dispatch_t dispatch = os_atomic_load(&gic_dispatch, acquire);
		if (intid < 16) {
			panic("BCM2712: unowned SGI %u on CPU %u", intid, cpu);
		}
		if (dispatch == NULL || !dispatch(gic_dispatch_target, intid)) {
			/* Clearing pending does not stop a level source that stays asserted. */
			if (dispatch == NULL) {
				bcm2712_gic_mask(intid);
				bcm2712_gic_set_pending(intid, false);
				panic("BCM2712: unowned INTID %u before IOKit dispatch", intid);
			} /* The IOKit dispatch has masked it already. */
		}
	}

	/* Complete peripheral stores before EOI; preserve SGI source-CPU bits. */
	gic_sync();
	gic_write32(gic_cpu_interface_base, GICC_EOIR, iar);
}

#if HYPERVISOR
static bool guest_timer_is_on[BCM2712_GIC_MAX_CPUS];

void
ml_guest_timer_interrupt(bool on)
{
	uint32_t cpu = bcm2712_gic_current_cpu();

	if (guest_timer_is_on[cpu] != on) {                      /* the register is slow, and each core has its own */
		gic_write32(gic_distributor_base, on ? GICD_ISENABLER : GICD_ICENABLER, 1U << BCM2712_GIC_GUEST_TIMER);
		gic_sync();
		guest_timer_is_on[cpu] = on;
	}
}
#endif

void
bcm2712_gic_set_ipi_handler(ipi_handler_t handler)
{
	if (!os_atomic_cmpxchg(&gic_ipi_handler, NULL, handler, release) &&
	    os_atomic_load(&gic_ipi_handler, acquire) != handler) {
		panic("BCM2712: inconsistent IPI handlers");
	}
}

void
bcm2712_gic_validate_cpu(void)
{
	uint32_t cpu = bcm2712_gic_current_cpu();
	uint32_t target = *(volatile uint8_t *)(gic_distributor_base + GICD_ITARGETSR);
	uint32_t required = (1U << BCM2712_GIC_IPI) | (1U << BCM2712_GIC_TIMER);
	uint32_t stored_target = cpu < BCM2712_GIC_MAX_CPUS ?
	    os_atomic_load(&gic_targets[cpu], acquire) : 0;
	uint32_t enabled = gic_read32(gic_distributor_base, GICD_ISENABLER);
	uint32_t ipi_priority = *(volatile uint8_t *)(gic_distributor_base + GICD_IPRIORITYR);
	uint32_t timer_priority = *(volatile uint8_t *)(gic_distributor_base +
	    GICD_IPRIORITYR + BCM2712_GIC_TIMER);
	uint32_t config = gic_read32(gic_distributor_base, GICD_ICFGR + 4);
	uint32_t pmr = gic_read32(gic_cpu_interface_base, GICC_PMR);
	uint32_t ctlr = gic_read32(gic_cpu_interface_base, GICC_CTLR);
	uint32_t bpr = gic_read32(gic_cpu_interface_base, GICC_BPR);
	if (cpu >= BCM2712_GIC_MAX_CPUS || target == 0 || (target & (target - 1)) ||
	    target != stored_target || (enabled & required) != required ||
	    ipi_priority != 0x40 || timer_priority != 0x60 ||
	    (config & (2U << (2 * (BCM2712_GIC_TIMER % 16)))) != 0 || (pmr & 0xf0) != 0xf0 ||
	    (ctlr & 1U) != 1U || bpr > 3) {
		printf("BCM2712: GIC validation CPU %u target=0x%x stored=0x%x "
		    "enabled=0x%x pri=0x%x/0x%x cfg=0x%x pmr=0x%x ctlr=0x%x bpr=0x%x\n",
		    cpu, target, stored_target, enabled, ipi_priority, timer_priority,
		    config, pmr, ctlr, bpr);
		panic("BCM2712: invalid banked GIC state on CPU %u", cpu);
	}
	for (unsigned int other = 0; other < BCM2712_GIC_MAX_CPUS; other++) {
		if (other != cpu && os_atomic_load(&gic_targets[other], acquire) == target) {
			panic("BCM2712: duplicate GIC CPU target 0x%x", target);
		}
	}
	os_atomic_or(&gic_validated, 1U << cpu, release);
}

void
bcm2712_gic_init_cpu(void)
{
	uint32_t cpu = bcm2712_gic_current_cpu();
	if (cpu >= BCM2712_GIC_MAX_CPUS) {
		panic("BCM2712: GIC CPU %u out of range", cpu);
	}
	if (__builtin_arm_rsr64("CurrentEL") != gic_exception_level) {
		panic("BCM2712: the boot loader started CPU %u at another exception level than the first", cpu);
	}
	/*
	 * The boot CPU comes here twice, the second time with live PPIs and maybe a pending timer.
	 */
	if (os_atomic_load(&gic_validated, acquire) & (1U << cpu)) {
		bcm2712_gic_validate_cpu();
		return;
	}
	gic_write32(gic_cpu_interface_base, GICC_CTLR, 0);
	gic_write32(gic_distributor_base, GICD_ICENABLER, 0xffff0000U);
#if HYPERVISOR
	guest_timer_is_on[cpu] = false;              /* also when a core comes back after it was off */
#endif
	gic_write32(gic_distributor_base, GICD_ICPENDR, 0xffff0000U);
	gic_write32(gic_distributor_base, GICD_ICACTIVER, 0xffffffffU);
	/* Priorities of interrupts that whoever ran before never ended: one of them would keep all others of this core out for ever */
	for (unsigned int reg = 0; reg < 4; reg++) {
		gic_write32(gic_cpu_interface_base, GICC_APR + reg * 4, 0);
		gic_write32(gic_cpu_interface_base, GICC_NSAPR + reg * 4, 0);
	}
	for (unsigned int reg = 0; reg < 4; reg++) {
		gic_write32(gic_distributor_base, GICD_CPENDSGIR + reg * 4, 0xffffffffU);
	}
	for (unsigned int intid = 0; intid < 32; intid += 4) {
		gic_write32(gic_distributor_base, GICD_IPRIORITYR + intid, 0xa0a0a0a0U);
	}
	*(volatile uint8_t *)(gic_distributor_base + GICD_IPRIORITYR) = 0x40;
	*(volatile uint8_t *)(gic_distributor_base + GICD_IPRIORITYR + BCM2712_GIC_TIMER) = 0x60;
	gic_write32(gic_distributor_base, GICD_ICFGR + 4, 0); /* PPIs level */
	gic_write32(gic_distributor_base, GICD_ISENABLER,
	    (1U << BCM2712_GIC_IPI) | (1U << BCM2712_GIC_TIMER));
	os_atomic_store(&gic_targets[cpu],
	    *(volatile uint8_t *)(gic_distributor_base + GICD_ITARGETSR), release);
	gic_write32(gic_cpu_interface_base, GICC_PMR, 0xffU);
	gic_write32(gic_cpu_interface_base, GICC_BPR, 0);
	/* EnableGrp1. With EOImodeNS = 0, EOIR drops the priority and deactivates the source. */
	gic_write32(gic_cpu_interface_base, GICC_CTLR, 1U);
	__asm__ volatile ("dsb sy\n\tisb" ::: "memory");
	bcm2712_gic_validate_cpu();
	ml_install_interrupt_handler(NULL, 0, NULL, bcm2712_gic_handle_irq, NULL);
}

void
bcm2712_gic_send_ipi(uint32_t physical_cpu)
{
	int logical_cpu = ml_get_cpu_number(physical_cpu);
	if (logical_cpu < 0 || logical_cpu >= BCM2712_GIC_MAX_CPUS) {
		panic("BCM2712: invalid IPI target %u", physical_cpu);
	}
	uint32_t target = os_atomic_load(&gic_targets[logical_cpu], acquire);
	if (!target) {
		panic("BCM2712: IPI to uninitialized CPU %u", physical_cpu);
	}
	gic_sync();
	gic_write32(gic_distributor_base, GICD_SGIR,
	    (target << 16) | (1U << 15) | BCM2712_GIC_IPI);
	__asm__ volatile ("isb" ::: "memory");
}

void
bcm2712_gic_restart(void)
{
	os_atomic_store(&gic_validated, 0, release);
	gic_write32(gic_distributor_base, GICD_CTLR, 0);
	for (uint32_t intid = 32; intid < gic_intids; intid += 32) {
		uint32_t offset = (intid / 32) * 4;
		gic_write32(gic_distributor_base, GICD_ICENABLER + offset, 0xffffffffU);
		gic_write32(gic_distributor_base, GICD_ICPENDR + offset, 0xffffffffU);
		gic_write32(gic_distributor_base, GICD_ICACTIVER + offset, 0xffffffffU);
	}
	bcm2712_gic_init_cpu();
	/* Bit 0 is EnableGrp1 in the non-secure view. */
	gic_write32(gic_distributor_base, GICD_CTLR, 1U);
	gic_sync();
}

void
bcm2712_gic_init(vm_offset_t distributor_base, vm_offset_t cpu_interface_base)
{
	gic_distributor_base = distributor_base;
	gic_cpu_interface_base = cpu_interface_base;
	gic_exception_level = __builtin_arm_rsr64("CurrentEL");
	if (gic_exception_level == PSR64_MODE_EL2) {
		bcm2712_gic_timer = BCM2712_GIC_TIMER_EL2;
	}
	printf("BCM2712: kernel at EL%llu, timer interrupt %u\n", gic_exception_level >> 2, BCM2712_GIC_TIMER);
	uint32_t typer = gic_read32(gic_distributor_base, GICD_TYPER);
	gic_intids = ((typer & 31U) + 1U) * 32U;
	if (gic_intids > BCM2712_GIC_MAX_INTIDS) {
		gic_intids = BCM2712_GIC_MAX_INTIDS;
	}
	bcm2712_gic_restart();
}

static int64_t
bcm2712_psci_call(uint64_t function, uint64_t arg0, uint64_t arg1,
    uint64_t arg2)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arg0;
	register uint64_t x2 __asm__("x2") = arg1;
	register uint64_t x3 __asm__("x3") = arg2;
	__asm__ volatile ("smc #0"
	    : "+r"(x0)
	    : "r"(x1), "r"(x2), "r"(x3)
	    : "x4", "x5", "x6", "x7", "memory");
	return (int64_t)x0;
}

int64_t
bcm2712_psci_cpu_on(uint64_t physical_cpu, uint64_t entry, uint64_t context)
{
	return bcm2712_psci_call(PSCI_CPU_ON_64, physical_cpu, entry, context);
}

int64_t
bcm2712_psci_system_reset(void)
{
	return bcm2712_psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);
}

int64_t
bcm2712_psci_system_off(void)
{
	return bcm2712_psci_call(PSCI_SYSTEM_OFF, 0, 0, 0);
}

/*
 * Sleep. All of this is written before it and read after it, or used by the first core alone.
 */
static uint64_t sleep_alarm;                    /* in mach_continuous_time(), 0: none */
static uint32_t sleep_ended_by;                 /* BCM2712_WOKEN_BY_..., or the interrupt */
static const char *sleep_ended_by_name;
static struct {
	uint32_t (*check)(void *);
	void *target;
	const char *name;
} sleep_checks[16];                             /* drivers that have to look by themselves whether the machine shall wake */
static _Atomic uint32_t sleep_cores_called;     /* cores that shall come back, one bit for each */
static SIMPLE_LOCK_DECLARE(sleep_checks_lock, 0);
#define SLEEP_CHECK_NS  (30 * NSEC_PER_MSEC)    /* a quick press of a button lasts longer */

void
bcm2712_sleep_set_alarm(uint64_t when)
{
	sleep_alarm = when;
}

uint32_t
bcm2712_sleep_ended_by(const char **name)
{
	*name = sleep_ended_by_name;
	return sleep_ended_by;
}

bool
bcm2712_sleep_check(uint32_t (*check)(void *), void *target, bool add, const char *name)
{
	const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
	bool done = false;

	/* For drivers on different cores. The first core reads them asleep and alone, without the lock. */
	simple_lock(&sleep_checks_lock, LCK_GRP_NULL);
	for (unsigned int i = 0; !done && i < ARRAY_COUNT(sleep_checks); i++) {
		if (add && sleep_checks[i].check == NULL) {
			sleep_checks[i].target = target;
			sleep_checks[i].name = name;
			sleep_checks[i].check = check;
			done = true;
		} else if (!add && sleep_checks[i].check == check && sleep_checks[i].target == target) {
			sleep_checks[i].check = NULL;
			done = true;
		}
	}
	simple_unlock(&sleep_checks_lock);
	ml_set_interrupts_enabled(interrupts);
	return done;
}

void
bcm2712_sleep_call_core(int cpu)
{
	os_atomic_or(&sleep_cores_called, 1U << cpu, release);
	__asm__ volatile ("dsb ish\n\tsev" ::: "memory");
}

/*
 * The last step of a sleep, on each core: ml_arm_sleep(). Nothing loses its power, and each core comes back as Apple's
 * kernel does in a virtual machine (test_sleep_in_vm): straight to arm_init_cpu().
 *
 * The other cores wait and are not switched off: with some versions of the Pi's firmware a core that was off never comes back.
 *
 * Only the alarm and the drivers' checks wake the machine. A device's interrupt does not: many drivers leave theirs enabled, and
 * the first packet on the wire would end every sleep. It stays pending, and the driver's own handler gets it after the sleep.
 */
void
arm64_prepare_for_sleep(__unused boolean_t deep_sleep)
{
	cpu_data_t *cpu_data_ptr = getCpuDatap();
	uint64_t check_every;

	if (cpu_data_ptr != &BootCpuData) {
		const uint32_t bit = 1U << cpu_data_ptr->cpu_number;

		os_atomic_andnot(&gic_validated, 1U << bcm2712_gic_current_cpu(), release);
		gic_write32(gic_cpu_interface_base, GICC_CTLR, 0);
		gic_sync();
		while ((os_atomic_load(&sleep_cores_called, acquire) & bit) == 0) {
			__builtin_arm_wfe();
		}
		os_atomic_andnot(&sleep_cores_called, bit, relaxed);
		arm_init_cpu(cpu_data_ptr, 0);
	}

	/* All but the timer. initCPU() gives this core its own ones back, below 32. */
	static uint32_t enabled[(BCM2712_GIC_MAX_INTIDS + 31) / 32];
	gic_write32(gic_distributor_base, GICD_ICENABLER, 0xffff0000U & ~(1U << BCM2712_GIC_TIMER));
	for (uint32_t intid = 32; intid < gic_intids; intid += 32) {
		const uint32_t offset = (intid / 32) * 4;
		enabled[intid / 32] = gic_read32(gic_distributor_base, GICD_ISENABLER + offset);
		gic_write32(gic_distributor_base, GICD_ICENABLER + offset, 0xffffffffU);
	}
	gic_sync();

	nanoseconds_to_absolutetime(SLEEP_CHECK_NS, &check_every);
	sleep_ended_by_name = NULL;
	for (;;) {
		const uint64_t now = mach_continuous_time();
		uint64_t wait = INT32_MAX;              /* the timer's most; then once more */

		if (sleep_alarm != 0) {
			if (now >= sleep_alarm) {
				sleep_ended_by = BCM2712_WOKEN_BY_ALARM;
				break;
			}
			wait = MIN(wait, sleep_alarm - now);
		}
		uint32_t woken = 0;
		for (unsigned int i = 0; woken == 0 && i < ARRAY_COUNT(sleep_checks); i++) {
			if (sleep_checks[i].check != NULL) {
				wait = MIN(wait, check_every);
				woken = sleep_checks[i].check(sleep_checks[i].target);
				sleep_ended_by_name = woken != 0 ? sleep_checks[i].name : NULL;
			}
		}
		if (woken != 0) {
			sleep_ended_by = woken;
			break;
		}
		ml_set_decrementer((uint32_t)wait);
		__asm__ volatile ("isb\n\tdsb sy\n\twfi\n\tisb" ::: "memory");
		ml_set_decrementer(INT32_MAX);
		gic_sync();

		const uint32_t intid = gic_read32(gic_cpu_interface_base, GICC_HPPIR) & 0x3ffU;
		if (intid < 16) {
			/* Left over from another core before it stopped. This core gets a new one from initCPU(). */
			gic_write32(gic_cpu_interface_base, GICC_EOIR, gic_read32(gic_cpu_interface_base, GICC_IAR));
		} else if (intid < gic_intids && intid != BCM2712_GIC_TIMER) {
			sleep_ended_by = intid;         /* cannot be; but it would keep this core from waiting */
			break;
		}
	}
	for (uint32_t intid = 32; intid < gic_intids; intid += 32) {
		gic_write32(gic_distributor_base, GICD_ISENABLER + (intid / 32) * 4, enabled[intid / 32]);
	}
	gic_sync();
	arm_init_cpu(cpu_data_ptr, 0);
}

void ml_enable_monitor(void) {}
boolean_t ml_device_is_prod_fused(void) { return FALSE; }

/*
 * PSTATE.SSBS is 1 in user space and in the kernel. Speculative store bypass is permitted and
 * Spectre variant 4 unmitigated. With ssbs=0 the kernel never sets the bit.
 *
 * The Cortex-A76 has PSTATE.SSBS but no MRS/MSR access to it (ID_AA64PFR1_EL1.SSBS is 1), and
 * HAS_ARM_FEAT_SSBS2 makes cswitch.s use MRS/MSR. Here the bit changes only through exceptions:
 * - exception entry sets it from SCTLR_EL1.DSSBS, the return restores it from SPSR_EL1
 * - bcm2712_ssbs_cpu_init() sets it on each core with an ERET, and it stays set in the kernel
 * - user threads start with it set (PSR64_USER64_INITIAL, status.c) and cannot change it through
 *   thread state (thread_state64_to_saved_state)
 */
#if HAS_ARM_FEAT_SSBS2
#error the Cortex-A76 must not write PSTATE.SSBS by MSR
#endif
static TUNABLE(bool, ssbs, "ssbs", true);
SECURITY_READ_ONLY_LATE(uint32_t) bcm2712_ssbs = 0;

__startup_func
static void
bcm2712_ssbs_init(void)
{
	/* SPSR_EL1 bit 12 is RES0 without PSTATE.SSBS */
	if (ssbs && (__builtin_arm_rsr64("ID_AA64PFR1_EL1") & ID_AA64PFR1_EL1_SSBS_MASK) != 0) {
		bcm2712_ssbs = PSR64_SSBS_64;
	}
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, bcm2712_ssbs_init);

/* Runs on each core before its first thread switch. */
__attribute__((noinline)) void
bcm2712_ssbs_cpu_init(void)
{
	uint64_t daif = __builtin_arm_rsr64("DAIF");
	uint64_t psr;

	if (bcm2712_ssbs == 0) {
		return;
	}
	__builtin_arm_wsr64("SCTLR_EL1", __builtin_arm_rsr64("SCTLR_EL1") | SCTLR_DSSBS);
	__builtin_arm_isb(ISB_SY);

	/* UAO is always 0 in this kernel; the flags may be lost here */
	psr = daif | __builtin_arm_rsr64("CurrentEL") | __builtin_arm_rsr64("SPSel") | __builtin_arm_rsr64("PAN") | PSR64_SSBS_64;
	__asm__ volatile (
                "msr	DAIFSet, #0xf"		"\n"   /* an exception now would overwrite ELR and SPSR */
                "adr	x16, 1f"		"\n"
                "msr	ELR_EL1, x16"		"\n"
                "msr	SPSR_EL1, %[psr]"	"\n"
                "eret"				"\n"
                "dsb	nsh"			"\n"
                "isb"				"\n"
                "1:"				"\n"
                : : [psr] "r"(psr) : "x16", "cc", "memory");
}
