/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, December 2026, after Apple's cpc_arm64.c; see CREDITS.md.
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

#if CONFIG_CPU_COUNTERS && HAS_ARM_PMUV3

#include <kern/assert.h>
#include <kern/cpc.h>
#include <kern/cpc_private.h>
#include <kern/debug.h>
#include <kern/kalloc.h>
#include <kern/percpu.h>
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <machine/machine_cpc.h>
#include <pexpert/pexpert.h>

/*
 * CPU counters on processors with Arm's own performance monitors (PMUv3, Arm ARM chapter D13), in place of the ones of
 * Apple's processors in cpc_arm64.c. The board says HAS_ARM_PMUV3 and CPMU_PMC_COUNT, and hands the interrupt over to
 * cpc_cpmu_aic_pmi().
 *
 * slot         counter                                         width
 * 0            PMCCNTR_EL0, cycles                             64
 * 1            event counters 0 and 1, chained, instructions   64
 * 2 and up     the event counter of the same number            32
 *
 * CPC wants counters of 47 bits that raise an interrupt when they pass 2^47 - 1. The wide ones run 2^47 below their real
 * end, so that they wrap just there. The narrow ones are carried on in memory (ccp_high): each wrap raises an interrupt,
 * and CPC hears only of the one with which 2^47 is reached.
 */

#if DEVELOPMENT || DEBUG
extern char *proc_name_address(void *p);
#endif /* DEVELOPMENT || DEBUG */

#define PMCR_E          (1ULL << 0)     /* the event counters count */
#define PMCR_LC         (1ULL << 6)     /* the cycle counter overflows after 64 bits, not 32 */
#define PMCR_N(PMCR)    (((PMCR) >> 11) & 0x1f)

#define PMEVTYPER_P     (1U << 31)      /* not at EL1 */
#define PMEVTYPER_U     (1U << 30)      /* not at EL0 */
#define PMEVTYPER_NSH   (1U << 27)      /* at EL2, too */

#define EVENT_INST_RETIRED 0x08
#define EVENT_CHAIN        0x1e

#define ID_AA64DFR0_PMUVER(REG) (((REG) >> 8) & 0xf)

#define SLOT_CYCLES     0
#define SLOT_INSTRS     1
#define SLOT_FIRST      2               /* the first one that can be configured */

#define COUNT_END       (CPC_CPMU_MAX_COUNT + 1)

static_assert(CPMU_PMC_COUNT > SLOT_FIRST && CPMU_PMC_COUNT <= 8);

/* Not in every processor, and virtual machines often go without */
SECURITY_READ_ONLY_LATE(bool) cpc_cpmu_supported = false;
static SECURITY_READ_ONLY_LATE(bool) switched_off = false;     /* boot argument cpu_counters=0 */

/*
 * The counters run all the time. What costs is to read them, which recount.c does at each way into the kernel and out and at
 * each change of threads, to account cycles and instructions to threads and programs. So that begins only when somebody counts
 * for the first time, through kpc; until then all have 0. Whoever reads a counter, or waits for one as macOS's sampling does,
 * needs none of this.
 *
 * A core that starts looks at this in CPC_CPU_ONLINE, all others get a signal. One that has looked already but takes no signals
 * yet is passed over, and accounts 0 until its next start. For that somebody has to count for the first time in the very moment
 * in which a core starts: before the first program runs, or when the machine wakes up.
 */
static _Atomic bool counting = false;

/* The board clears it if the interrupt of the counters does not arrive. Then they count, but nothing can wait for them. */
bool cpc_pmi_supported = true;

#pragma mark - Registers

/* The bits of a slot in PMCNTENSET_EL0 and its like */
static inline uint64_t
slot_enable_bits(cpc_slot_t slot)
{
	return slot == SLOT_CYCLES ? 1ULL << 31 : slot == SLOT_INSTRS ? 0x3 : 1ULL << slot;
}

/* The bit that says that a slot has wrapped. Of the chained pair the upper one counts */
static inline uint64_t
slot_overflow_bit(cpc_slot_t slot)
{
	return slot == SLOT_CYCLES ? 1ULL << 31 : 1ULL << slot;
}

static inline uint32_t
event_counter_read(unsigned int n)
{
	switch (n) {
	case 0: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR0_EL0");
	case 1: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR1_EL0");
	case 2: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR2_EL0");
	case 3: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR3_EL0");
	case 4: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR4_EL0");
	case 5: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR5_EL0");
	case 6: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR6_EL0");
	case 7: return (uint32_t)__builtin_arm_rsr64("PMEVCNTR7_EL0");
	default: panic("%s: %u", __func__, n);
	}
}

static inline void
event_counter_write(unsigned int n, uint32_t value)
{
	switch (n) {
	case 0: __builtin_arm_wsr64("PMEVCNTR0_EL0", value); break;
	case 1: __builtin_arm_wsr64("PMEVCNTR1_EL0", value); break;
	case 2: __builtin_arm_wsr64("PMEVCNTR2_EL0", value); break;
	case 3: __builtin_arm_wsr64("PMEVCNTR3_EL0", value); break;
	case 4: __builtin_arm_wsr64("PMEVCNTR4_EL0", value); break;
	case 5: __builtin_arm_wsr64("PMEVCNTR5_EL0", value); break;
	case 6: __builtin_arm_wsr64("PMEVCNTR6_EL0", value); break;
	case 7: __builtin_arm_wsr64("PMEVCNTR7_EL0", value); break;
	default: panic("%s: %u", __func__, n);
	}
}

static void
event_type_write(unsigned int n, uint32_t value)
{
	switch (n) {
	case 0: __builtin_arm_wsr64("PMEVTYPER0_EL0", value); break;
	case 1: __builtin_arm_wsr64("PMEVTYPER1_EL0", value); break;
	case 2: __builtin_arm_wsr64("PMEVTYPER2_EL0", value); break;
	case 3: __builtin_arm_wsr64("PMEVTYPER3_EL0", value); break;
	case 4: __builtin_arm_wsr64("PMEVTYPER4_EL0", value); break;
	case 5: __builtin_arm_wsr64("PMEVTYPER5_EL0", value); break;
	case 6: __builtin_arm_wsr64("PMEVTYPER6_EL0", value); break;
	case 7: __builtin_arm_wsr64("PMEVTYPER7_EL0", value); break;
	default: panic("%s: %u", __func__, n);
	}
}

uint32_t
cpc_pmuv3_event_type(unsigned int slot)
{
	if (!cpc_cpmu_supported) {
		return 0;
	}
	switch (slot) {
	case 2: return (uint32_t)__builtin_arm_rsr64("PMEVTYPER2_EL0");
	case 3: return (uint32_t)__builtin_arm_rsr64("PMEVTYPER3_EL0");
	case 4: return (uint32_t)__builtin_arm_rsr64("PMEVTYPER4_EL0");
	case 5: return (uint32_t)__builtin_arm_rsr64("PMEVTYPER5_EL0");
	case 6: return (uint32_t)__builtin_arm_rsr64("PMEVTYPER6_EL0");
	case 7: return (uint32_t)__builtin_arm_rsr64("PMEVTYPER7_EL0");
	default: return 0;
	}
}

/*
 * Instructions: two halves that are not read at once, and only barriers keep the reads in order. They are slow, and
 * needed only where the lower half has just wrapped or is about to.
 */
static inline uint64_t
chained_read(void)
{
	uint32_t high = event_counter_read(1), low = event_counter_read(0);
	uint32_t again = event_counter_read(1);
	if (__improbable(high != again || low + 0x10000u < 0x20000u)) {
		__builtin_arm_isb(ISB_SY);
		high = event_counter_read(1);
		__builtin_arm_isb(ISB_SY);
		low = event_counter_read(0);
		__builtin_arm_isb(ISB_SY);
		again = event_counter_read(1);
		if (high != again) {
			__builtin_arm_isb(ISB_SY);
			high = again;
			low = event_counter_read(0);
		}
	}
	return (uint64_t)high << 32 | low;
}

/*
 * What a counter stands at, as CPC sees it. For the narrow ones interrupts have to be off, or one that carries over to
 * ccp_high could come in between.
 */
static inline uint64_t
slot_read(struct cpc_cpu *cpu, cpc_slot_t slot)
{
	if (slot == SLOT_CYCLES) {
		return __builtin_arm_rsr64("PMCCNTR_EL0") + COUNT_END;
	}
	if (slot == SLOT_INSTRS) {
		return chained_read() + COUNT_END;
	}
	uint64_t high = cpu->ccp_high[slot];
	uint32_t low = event_counter_read((unsigned int)slot);
	__builtin_arm_isb(ISB_SY);
	if (__builtin_arm_rsr64("PMOVSSET_EL0") & slot_overflow_bit(slot)) {
		/* It has wrapped, and its interrupt has not been here yet */
		low = event_counter_read((unsigned int)slot);
		high++;
	}
	return high << 32 | low;
}

static void
slot_write(struct cpc_cpu *cpu, cpc_slot_t slot, uint64_t value)
{
	const uint64_t bits = slot_enable_bits(slot);
	const uint64_t counting = __builtin_arm_rsr64("PMCNTENSET_EL0") & bits;

	__builtin_arm_wsr64("PMCNTENCLR_EL0", bits);
	__builtin_arm_isb(ISB_SY);
	if (slot == SLOT_CYCLES) {
		__builtin_arm_wsr64("PMCCNTR_EL0", value - COUNT_END);
	} else if (slot == SLOT_INSTRS) {
		event_counter_write(0, (uint32_t)(value - COUNT_END));
		event_counter_write(1, (uint32_t)((value - COUNT_END) >> 32));
	} else {
		cpu->ccp_high[slot] = value >> 32;
		event_counter_write((unsigned int)slot, (uint32_t)value);
	}
	__builtin_arm_wsr64("PMOVSCLR_EL0", bits);
	if (value >= COUNT_END) {
		/* It had wrapped before the core went to sleep, and its interrupt has not been here yet: raise it again */
		if (slot >= SLOT_FIRST) {
			cpu->ccp_high[slot]--;
		}
		__builtin_arm_wsr64("PMOVSSET_EL0", slot_overflow_bit(slot));
	}
	__builtin_arm_isb(ISB_SY);
	__builtin_arm_wsr64("PMCNTENSET_EL0", counting);
}

static inline void
control_disable(void)
{
	__builtin_arm_wsr64("PMCR_EL0", PMCR_LC);
	__builtin_arm_isb(ISB_SY);
}

static inline void
control_enable(void)
{
	__builtin_arm_isb(ISB_SY);
	__builtin_arm_wsr64("PMCR_EL0", PMCR_LC | PMCR_E);
}

#pragma mark - Counters

void
cpc_counter_set_value(cpc_counter_t counter, cpc_slot_t slot, uint64_t value)
{
	assert3u(slot, <, CPMU_PMC_COUNT);
	counter->cctr_prev_value = value;
	if (cpc_cpmu_supported) {
		slot_write(&getCpuDatap()->cpu_cpc, slot, value);
	}
}

uint64_t
cpc_cpmu_counter_update(cpc_counter_t counter, cpc_slot_t slot)
{
	assert3u(slot, <, CPMU_PMC_COUNT);
	if (cpc_cpmu_supported) {
		cpc_counter_update(counter, slot_read(&getCpuDatap()->cpu_cpc, slot));
	}
	return counter->cctr_sum;
}

void
cpc_hw_update(cpc_hw_t __assert_only hw)
{
	assert3u(hw, ==, CPC_HW_CPMU);
	if (!cpc_cpmu_supported) {
		return;
	}
	__builtin_arm_isb(ISB_SY);
	struct cpc_cpu *cpu = &getCpuDatap()->cpu_cpc;
	for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
		cpc_counter_update(&cpu->ccp_cpmu_counters[i], slot_read(cpu, i));
	}
}

uint64_t
cpc_cycles(void)
{
	return cpc_cpmu_counter_update(&cpc_cpmu_counters()[SLOT_CYCLES], SLOT_CYCLES);
}

uint64_t
cpc_instrs(void)
{
	return cpc_cpmu_counter_update(&cpc_cpmu_counters()[SLOT_INSTRS], SLOT_INSTRS);
}

struct cpc_cycles_instrs
cpc_cycles_instrs_spec(void)
{
	const struct cpc_cpu *cpu = &getCpuDatap()->cpu_cpc;

	if (!cpu->ccp_counting) {
		return (struct cpc_cycles_instrs){ };
	}
	return (struct cpc_cycles_instrs){
		       .cycles = cpc_cycles() - cpu->ccp_begin.cycles,
		       .instrs = cpc_instrs() - cpu->ccp_begin.instrs,
	};
}

/* On each core, interrupts off. What it has counted so far belongs to nobody. */
static void
core_count(struct cpc_cpu *cpu)
{
	if (cpc_cpmu_supported && !cpu->ccp_counting) {
		__builtin_arm_isb(ISB_SY);
		cpu->ccp_begin.cycles = cpc_cycles();
		cpu->ccp_begin.instrs = cpc_instrs();
		cpu->ccp_counting = true;
	}
}

static void
core_count_xcall(__unused void *arg)
{
	const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);

	core_count(&getCpuDatap()->cpu_cpc);
	ml_set_interrupts_enabled(interrupts);
}

void
cpc_pmuv3_count(void)
{
	/* A core that is off does it when it starts */
	if (cpc_cpmu_supported && !os_atomic_xchg(&counting, true, acq_rel)) {
#if DEVELOPMENT || DEBUG
		clock_sec_t seconds;
		clock_usec_t microseconds;

		clock_get_system_microtime(&seconds, &microseconds);
		printf("CPC: counters: accounted to threads from now on, %lu s after the start, for %s\n", seconds,
		    proc_name_address(get_bsdtask_info(current_task())));
#endif /* DEVELOPMENT || DEBUG */
		cpu_broadcast_xcall_simple(TRUE, core_count_xcall, NULL);
	}
}

#pragma mark - Interrupt

extern void cpc_cpmu_aic_pmi(cpu_id_t source);

/* A counter of this core has wrapped. Interrupts are off. */
void
cpc_cpmu_aic_pmi(cpu_id_t source)
{
	cpu_data_t *cpu_data = getCpuDatap();
	struct cpc_cpu *cpu = &cpu_data->cpu_cpc;
	uint32_t ended = 0;

	/* Not every board registers its processors' nubs with the kernel */
	if (cpu_data->interrupt_nub != NULL && source != cpu_data->interrupt_nub) {
		panic("CPC: PMI from IOCPU %p delivered to wrong IOCPU %p", source, cpu_data->interrupt_nub);
	}
	assert(ml_get_interrupts_enabled() == FALSE);

	control_disable();
	const uint64_t wrapped = __builtin_arm_rsr64("PMOVSSET_EL0");
	cpu_data->cpu_stat.pmi_cnt_wake += 1;
	cpu->ccp_cpmu_pmi_count += 1;

	for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
		if ((wrapped & slot_overflow_bit(i)) == 0) {
			continue;
		}
		if (i >= SLOT_FIRST) {
			cpu->ccp_high[i]++;
		}
		__builtin_arm_wsr64("PMOVSCLR_EL0", slot_enable_bits(i));
		__builtin_arm_isb(ISB_SY);
		if (slot_read(cpu, i) >= COUNT_END) {
			ended |= 1U << i;
		}
	}

	for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
		if ((ended & (1U << i)) == 0) {
			continue;
		}
		cpc_call_source_t source_of_pc = CPC_CS_KERNEL;
		uintptr_t pc = 0;
		struct arm_saved_state *state = cpu_data->cpu_int_state;
		if (state) {
			pc = get_saved_state_pc(state);
			if (PSR64_IS_USER(get_saved_state_cpsr(state))) {
				source_of_pc = CPC_CS_USER;
			} else {
				pc = VM_KERNEL_UNSLIDE(pc);
			}
		}       /* else it could be an address of the kernel's, which would tell the slide */
		cpc_counter_call(&cpu->ccp_cpmu_counters[i], &cpu->ccp_cpmu_deadlines[i], i, pc, source_of_pc, CPC_CF_NONE);
	}
	for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
		if (ended & (1U << i)) {
			cpc_deadlines_sync(&cpu->ccp_cpmu_deadlines[i], &cpu->ccp_cpmu_counters[i], i);
		}
	}

	control_enable();
}

#pragma mark - Settings

#define FIXED_SLOTS ((1U << SLOT_CYCLES) | (1U << SLOT_INSTRS))

const union cpc_machine_regs cpc_machine_regs_init = {
	.cmr_pmuv3 = { .cpr_slots = FIXED_SLOTS, },
};
const union cpc_machine_regs cpc_machine_regs_base = {
	.cmr_pmuv3 = { .cpr_slots = FIXED_SLOTS, },
};

static void
slots_bits(uint32_t slots, uint64_t *enable, uint64_t *interrupt)
{
	*enable = 0;
	*interrupt = 0;
	for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
		if (slots & (1U << i)) {
			*enable |= slot_enable_bits(i);
			*interrupt |= slot_overflow_bit(i);
		}
	}
}

void
cpc_machine_regs_apply(const union cpc_machine_regs *regs, cpc_hw_t __assert_only hw)
{
	uint64_t enable, interrupt;

	assert3u(hw, ==, CPC_HW_CPMU);
	assert(ml_get_interrupts_enabled() == FALSE);
	if (!cpc_cpmu_supported) {
		return;
	}

	control_disable();
	slots_bits(regs->cmr_pmuv3.cpr_slots, &enable, &interrupt);
	__builtin_arm_wsr64("PMCNTENCLR_EL0", ~enable & UINT32_MAX);
	__builtin_arm_wsr64("PMINTENCLR_EL1", ~interrupt & UINT32_MAX);
	__builtin_arm_wsr64("PMCCFILTR_EL0", PMEVTYPER_NSH);
	event_type_write(0, EVENT_INST_RETIRED | PMEVTYPER_NSH);
	event_type_write(1, EVENT_CHAIN | PMEVTYPER_NSH);
	for (unsigned int i = SLOT_FIRST; i < CPMU_PMC_COUNT; i++) {
		event_type_write(i, regs->cmr_pmuv3.cpr_types[i - SLOT_FIRST]);
	}
	__builtin_arm_wsr64("PMCNTENSET_EL0", enable);
	__builtin_arm_wsr64("PMINTENSET_EL1", interrupt);
	control_enable();
}

void
cpc_machine_regs_reset(const union cpc_machine_regs * __unused regs, cpc_hw_t hw)
{
	cpc_machine_regs_apply(&cpc_machine_regs_base, hw);
	cpc_counter_t counters = cpc_cpmu_counters();
	for (unsigned int i = SLOT_FIRST; i < CPMU_PMC_COUNT; i++) {
		cpc_counter_set_value(&counters[i], i, 0);
		counters[i].cctr_sum = 0;
	}
}

void
cpc_hw_disable_pmis(cpc_hw_t __assert_only hw, const union cpc_machine_regs * __unused regs)
{
	assert3u(hw, ==, CPC_HW_CPMU);
	if (cpc_cpmu_supported) {
		__builtin_arm_wsr64("PMINTENCLR_EL1", UINT32_MAX);
		__builtin_arm_isb(ISB_SY);
	}
}

void
cpc_hw_reenable_pmis(cpc_hw_t __assert_only hw, const union cpc_machine_regs *regs)
{
	uint64_t enable, interrupt;

	assert3u(hw, ==, CPC_HW_CPMU);
	if (cpc_cpmu_supported) {
		slots_bits(regs->cmr_pmuv3.cpr_slots, &enable, &interrupt);
		__builtin_arm_wsr64("PMINTENSET_EL1", interrupt);
	}
}

void
cpc_hw_slot_disable(cpc_hw_t __assert_only hw, const union cpc_machine_regs * __unused regs, cpc_slot_t slot)
{
	assert3u(hw, ==, CPC_HW_CPMU);
	if (cpc_cpmu_supported) {
		__builtin_arm_wsr64("PMCNTENCLR_EL0", slot_enable_bits(slot));
		__builtin_arm_isb(ISB_SY);
	}
}

void
cpc_hw_slot_reenable(cpc_hw_t __assert_only hw, const union cpc_machine_regs *regs, cpc_slot_t slot)
{
	assert3u(hw, ==, CPC_HW_CPMU);
	if (cpc_cpmu_supported && (regs->cmr_pmuv3.cpr_slots & (1U << slot)) != 0) {
		__builtin_arm_isb(ISB_SY);
		__builtin_arm_wsr64("PMCNTENSET_EL0", slot_enable_bits(slot));
	}
}

__result_use_check bool
cpc_machine_regs_event_select(union cpc_machine_regs *regs, cpc_hw_t __assert_only hw,
    cpc_set_options_t __unused options, const struct cpc_event_select *select)
{
	const cpc_slot_t slot = select->ces_slot;
	const uint64_t selector = select->ces_selector;
	const cpc_event_flags_t flags = select->ces_flags;
	uint32_t type;

	assert3u(hw, ==, CPC_HW_CPMU);
	if (slot < SLOT_FIRST || slot >= CPMU_PMC_COUNT) {
		/* Below 0 are registers that only Apple's processors have */
		printf("CPC: no event can be chosen for counter %d\n", (int)slot);
		return false;
	}
	if (!cpc_pmi_supported) {
		/* 32 bits, and nobody would carry them on: better no count than a wrong one */
		printf("CPC: no event for counter %d without the counters' interrupt\n", (int)slot);
		return false;
	}
	if ((flags & (CPC_EF_NO_KERNEL | CPC_EF_NO_USER)) == (CPC_EF_NO_KERNEL | CPC_EF_NO_USER)) {
		printf("CPC: event on %d cannot disable both kernel and user\n", (int)slot);
		return false;
	}
	if (regs->cmr_pmuv3.cpr_slots & (1U << slot)) {
		printf("CPC: event would conflict on %d\n", (int)slot);
		return false;
	}
	if (selector > UINT16_MAX) {
		return false;
	}
	const cpc_event_t event = cpc_find_event(CPC_HW_CPMU, (uint16_t)selector);
	if (event == CPC_EVENT_INVALID) {
		return false;
	}

	/* The kernel is at EL1, or at EL2 with user space at EL0 below it. One setting for both */
	type = (uint32_t)selector;
	if (flags & CPC_EF_NO_KERNEL) {
		type |= PMEVTYPER_P;
	} else {
		type |= PMEVTYPER_NSH;
	}
	if (flags & CPC_EF_NO_USER) {
		type |= PMEVTYPER_U;
	}
	regs->cmr_pmuv3.cpr_slots |= 1U << slot;
	regs->cmr_pmuv3.cpr_types[slot - SLOT_FIRST] = type;
	return true;
}

#pragma mark - External Calls

/* On each core, before anything else touches the counters */
static void
pmuv3_cpu_init(void)
{
	const bool first = cpu_number() == ml_get_boot_cpu_number() && startup_phase < STARTUP_SUB_LOCKDOWN;
	const uint64_t version = ID_AA64DFR0_PMUVER(__builtin_arm_rsr64("ID_AA64DFR0_EL1"));
	unsigned int wanted;

	if (first && PE_parse_boot_argn("cpu_counters", &wanted, sizeof(wanted))) {
		switched_off = wanted == 0;
		os_atomic_store(&counting, wanted != 0, relaxed);
	}
	if (switched_off) {
		return;                                         /* cpc_cpmu_supported stays false, and nothing here touches a counter */
	}
	const bool there = version != 0 && version != 0xf && PMCR_N(__builtin_arm_rsr64("PMCR_EL0")) >= CPMU_PMC_COUNT;
	if (first) {
		cpc_cpmu_supported = there;
		if (!there) {
			printf("CPC: no counters: PMU version %llu, %llu event counters, %u needed\n", version,
			    PMCR_N(__builtin_arm_rsr64("PMCR_EL0")), CPMU_PMC_COUNT);
		}
	} else if (there != cpc_cpmu_supported) {
		panic("CPC: core %d has other counters than the first", cpu_number());
	}
	if (!there) {
		return;
	}
	if (__builtin_arm_rsr64("CurrentEL") == PSR64_MODE_EL2) {
		/* All counters are the kernel's, they count at EL2, too, and guests' accesses to them do not matter here */
		uint64_t mdcr = __builtin_arm_rsr64("MDCR_EL2");
		mdcr &= ~(0x1fULL | 1ULL << 17);                /* HPMN, HPMD */
		mdcr |= PMCR_N(__builtin_arm_rsr64("PMCR_EL0"));
		__builtin_arm_wsr64("MDCR_EL2", mdcr);
	}
	control_disable();
	__builtin_arm_wsr64("PMUSERENR_EL0", 0);
	__builtin_arm_wsr64("PMCNTENCLR_EL0", UINT32_MAX);
	__builtin_arm_wsr64("PMINTENCLR_EL1", UINT32_MAX);
	__builtin_arm_wsr64("PMOVSCLR_EL0", UINT32_MAX);
	__builtin_arm_isb(ISB_SY);
}

void
cpc_cpu_transition(cpc_cpu_event_t event, void *vcpu_data)
{
	struct cpu_data *cpu_data = vcpu_data;
	struct cpc_cpu *cpu = &cpu_data->cpu_cpc;

	switch (event) {
	case CPC_CPU_EARLY_INIT:
		for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
			lck_spin_init(&cpu->ccp_cpmu_deadlines[i].cd_lock, &cpc_lock_grp, LCK_ATTR_NULL);
		}
		break;

	case CPC_CPU_INIT:
		/* For kpc's counters of threads */
		for (unsigned int i = 0; i < 2; i++) {
			assert(cpu_data->cpu_kpc_buf[i] == NULL);
			cpu_data->cpu_kpc_buf[i] = kalloc_data(sizeof(uint64_t) * CPMU_PMC_COUNT, Z_ZERO | Z_WAITOK);
		}
		break;

	case CPC_CPU_ONLINE:
		pmuv3_cpu_init();
		cpc_hw_configure(CPC_HW_CPMU, cpu_data->cpu_number, cpu->ccp_cpmu_counters, cpu->ccp_cpmu_deadlines, true);
		if (os_atomic_load(&counting, acquire)) {
			core_count(cpu);
		}
		break;

	case CPC_CPU_OFFLINE:
		if (cpc_cpmu_supported) {
			control_disable();
		}
		cpc_hw_update(CPC_HW_CPMU);
		break;

	case CPC_CPU_IDLE:              /* WFI keeps the counters: nothing to save before it */
	case CPC_CPU_ACTIVE_WARM:
		break;

	case CPC_CPU_ACTIVE_COLD:
		pmuv3_cpu_init();
		cpc_hw_configure(CPC_HW_CPMU, cpu_data->cpu_number, cpu->ccp_cpmu_counters, cpu->ccp_cpmu_deadlines, false);
		break;

	default:
		break;
	}
}

#pragma mark - Diagnostics

#if DEVELOPMENT || DEBUG

/* For the log of a test */
__startup_func
static void
pmuv3_print(void)
{
	printf("CPC: counters: %s\n", switched_off ? "none, cpu_counters=0" : !cpc_cpmu_supported ? "none" :
	    os_atomic_load(&counting, relaxed) ? "accounted to threads from the start" : "accounted to threads when somebody counts");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, pmuv3_print);

size_t
cpc_hw_print_regs(cpc_hw_t __assert_only hw, const char *indent, const union cpc_machine_regs *regs, char *output,
    size_t available)
{
	size_t written = 0;

	assert3u(hw, ==, CPC_HW_CPMU);
	written += scnprintf(output + written, available - written, "%scounters in use: 0x%02x\n", indent,
	    regs->cmr_pmuv3.cpr_slots);
	for (unsigned int i = SLOT_FIRST; i < CPMU_PMC_COUNT; i++) {
		const uint32_t type = regs->cmr_pmuv3.cpr_types[i - SLOT_FIRST];
		const char *name = "";
		for (unsigned int e = 0; e < cpc_known_cpmu_events.cel_event_count; e++) {
			if (cpc_known_cpmu_events.cel_events[e].cev_selector == (type & UINT16_MAX)) {
				name = cpc_known_cpmu_events.cel_events[e].cev_name ?: "";
				break;
			}
		}
		if (regs->cmr_pmuv3.cpr_slots & (1U << i)) {
			written += scnprintf(output + written, available - written, "%s  counter %u: PMEVTYPER 0x%08x %s\n",
			    indent, i, type, name);
		}
	}
	return written;
}

void
cpc_hw_read_regs(cpc_hw_t __assert_only hw, union cpc_machine_regs *regs, uint64_t *counter_values)
{
	assert3u(hw, ==, CPC_HW_CPMU);
	*regs = (union cpc_machine_regs){ };
	if (!cpc_cpmu_supported) {
		return;
	}
	const uint64_t enabled = __builtin_arm_rsr64("PMCNTENSET_EL0");
	for (unsigned int i = 0; i < CPMU_PMC_COUNT; i++) {
		if (enabled & slot_enable_bits(i)) {
			regs->cmr_pmuv3.cpr_slots |= 1U << i;
		}
		if (i >= SLOT_FIRST) {
			regs->cmr_pmuv3.cpr_types[i - SLOT_FIRST] = cpc_pmuv3_event_type(i);
		}
		counter_values[i] = slot_read(&getCpuDatap()->cpu_cpc, i);
	}
}

#endif /* DEVELOPMENT || DEBUG */

#endif /* CONFIG_CPU_COUNTERS && HAS_ARM_PMUV3 */
