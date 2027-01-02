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
#ifndef _ARM64_BCM2712_INTERRUPT_H_
#define _ARM64_BCM2712_INTERRUPT_H_

#include <mach/boolean.h>
#include <mach/vm_types.h>
#include <stdint.h>
#include <stdbool.h>

#define BCM2712_GIC_MAX_CPUS 8U
#define BCM2712_GIC_MAX_INTIDS 1020U
#define BCM2712_GIC_IPI 0U
/* The kernel's timer: EL1's virtual one, or at EL2 its physical one. No interrupt comes from EL2's virtual timer (28). */
#define BCM2712_GIC_TIMER_EL1 27U
#define BCM2712_GIC_TIMER_EL2 26U
#define BCM2712_GIC_TIMER bcm2712_gic_timer
/* With a kernel at EL2, EL1's virtual timer belongs to the guests of Hypervisor.framework. */
#define BCM2712_GIC_GUEST_TIMER BCM2712_GIC_TIMER_EL1

/*
 * Native-endian Apple DT cells, not a Linux GIC interrupt specifier. Operations on a PPI must
 * execute on its CPU with migration disabled. SGIs and the timer are reserved.
 */
struct bcm2712_irq_spec {
	uint32_t intid;
	uint32_t type;       /* kIOInterruptTypeEdge or kIOInterruptTypeLevel */
	uint32_t priority;   /* 0x00..0xe0, multiples of 16; lower wins */
	uint32_t cpu;        /* logical CPU; SPI target or PPI bank */
};

#ifdef __cplusplus
extern "C" {
#endif

extern uint32_t bcm2712_gic_timer;

void bcm2712_gic_init(vm_offset_t, vm_offset_t);
void bcm2712_gic_init_cpu(void);
void bcm2712_gic_send_ipi(uint32_t physical_cpu);
int64_t bcm2712_psci_cpu_on(uint64_t physical_cpu, uint64_t entry,
    uint64_t context);
int64_t bcm2712_psci_system_reset(void);
int64_t bcm2712_psci_system_off(void);

/* For BCM2712PlatformExpert: when the next sleep ends at the latest, in mach_continuous_time() (0: never), and what ended the last one. */
#define BCM2712_WOKEN_BY_PERSON         1U      /* a key, a button */
#define BCM2712_WOKEN_BY_NETWORK        2U
#define BCM2712_WOKEN_BY_ALARM          3U      /* else the INTID, 16 or more */
void bcm2712_sleep_set_alarm(uint64_t when);
uint32_t bcm2712_sleep_ended_by(const char **name);
/*
 * A driver's check is called every 30 ms in sleep, on the first core with interrupts off, while all else stands still. It may
 * read and write registers and its driver's own memory, nothing else: no lock, no log, no waiting, and no interrupt switched
 * on or off. It returns 0, or one of the numbers above to end the sleep.
 */
bool bcm2712_sleep_check(uint32_t (*check)(void *), void *target, bool add, const char *name);
/* On the way back: the core goes on. startCPU() in the place of PSCI's CPU_ON */
void bcm2712_sleep_call_core(int cpu);
uint32_t bcm2712_gic_intid_count(void);
uint32_t bcm2712_gic_current_cpu(void);
void bcm2712_gic_validate_cpu(void);
bool bcm2712_gic_pending(uint32_t intid);
/* After a loss of power, on the first core: as bcm2712_gic_init(). The lines have to be configured again. */
void bcm2712_gic_restart(void);

/* Installed once, never removed. */
typedef bool (*bcm2712_irq_dispatch_t)(void *, uint32_t);
void bcm2712_gic_set_dispatch(bcm2712_irq_dispatch_t, void *);

/* Callers hold the controller lock with local IRQs masked. */
bool bcm2712_gic_configure(const struct bcm2712_irq_spec *);
void bcm2712_gic_mask(uint32_t);
void bcm2712_gic_unmask(uint32_t);
void bcm2712_gic_set_pending(uint32_t, bool);

#ifdef __cplusplus
}
#endif
#endif
