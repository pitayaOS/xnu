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
#define BCM2712_GIC_TIMER 27U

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

struct bcm2712_gic_stats {
	uint64_t timer[BCM2712_GIC_MAX_CPUS];
	uint64_t ipi[BCM2712_GIC_MAX_CPUS];
	uint64_t spurious;
	uint64_t unowned;
	uint32_t validated_cpus;
};

#ifdef __cplusplus
extern "C" {
#endif

void bcm2712_gic_init(vm_offset_t, vm_offset_t);
void bcm2712_gic_init_cpu(void);
void bcm2712_gic_send_ipi(uint32_t physical_cpu);
int64_t bcm2712_psci_cpu_on(uint64_t physical_cpu, uint64_t entry,
    uint64_t context);
int64_t bcm2712_psci_system_reset(void);
int64_t bcm2712_psci_system_off(void);
uint32_t bcm2712_gic_ipi_seen_mask(void);
uint32_t bcm2712_gic_intid_count(void);
uint32_t bcm2712_gic_current_cpu(void);
void bcm2712_gic_get_stats(struct bcm2712_gic_stats *);
void bcm2712_gic_validate_cpu(void);
#if DEVELOPMENT || DEBUG
void bcm2712_irq_test_bind_cpu(int cpu);
void bcm2712_irq_test_local_timer(void);
#endif

/* Installed once, never removed. */
typedef bool (*bcm2712_irq_dispatch_t)(void *, uint32_t);
void bcm2712_gic_set_dispatch(bcm2712_irq_dispatch_t, void *);

/* Callers hold the controller lock with local IRQs masked. */
bool bcm2712_gic_configure(const struct bcm2712_irq_spec *);
void bcm2712_gic_mask(uint32_t);
void bcm2712_gic_unmask(uint32_t);
void bcm2712_gic_set_pending(uint32_t, bool);
bool bcm2712_gic_is_pending(uint32_t);
bool bcm2712_gic_is_enabled(uint32_t);

#ifdef __cplusplus
}
#endif
#endif
