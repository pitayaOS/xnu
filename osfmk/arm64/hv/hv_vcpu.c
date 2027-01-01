/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Running a virtual processor.
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md.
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

#include <kern/thread.h>
#include <kern/ast.h>
#include <kern/hv_support.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <arm64/hv/hv_vm.h>
#include <arm64/hv/hv_space.h>
#include <arm64/hv/hv_vcpu.h>

/* HCR_EL2: what every guest gets, and what the program may ask for. */
#define HCR_ALWAYS ( \
	(1ULL << 0) |                                /* VM: second-stage tables */ \
	(1ULL << 1) |                                /* SWIO */ \
	(1ULL << 3) | (1ULL << 4) | (1ULL << 5) |    /* FMO, IMO, AMO: interrupts end the guest's run */ \
	(1ULL << 9) | (1ULL << 10) |                 /* FB, BSU: its TLB instructions and barriers reach all cores */ \
	(1ULL << 13) |                               /* TWI: wfi */ \
	(1ULL << 19) | (1ULL << 20) | (1ULL << 21) | /* TSC, TIDCP, TACR: smc, registers of this processor */ \
	(1ULL << 31) |                               /* RW: 64 bits at EL1 */ \
	(1ULL << 34) |                               /* E2H: the kernel stays as it is */ \
	(1ULL << 35) | (1ULL << 36) | (1ULL << 37))  /* TLOR, TERR, TEA */
#define HCR_REQUESTS 0x77c5d1c0ULL                   /* VF, VI, VSE, DC, TWE, TID0, TID1, TID3, TSW, TPC, TPU, TTLB, TVM, TDZ, HCD, TRVM */

#define CPTR_ALWAYS   (1ULL << 28)                   /* TTA: trace registers */
#define CPTR_REQUESTS 0x80300000ULL                  /* TCPAC, FPEN */

/* MDCR_EL2. HPMN, how many counters the kernel shares, stays as it is. */
#define MDCR_HPMN     0x1fULL
#define MDCR_ALWAYS   ((1ULL << 5) | (1ULL << 6) | (1ULL << 9) | (1ULL << 10) | (1ULL << 11)) /* TPMCR, TPM, TDA, TDOSA, TDRA */
#define MDCR_REQUESTS (1ULL << 8)                    /* TDE */
#define MDCR_KEEP_TRAPPING (1ULL << 9)               /* asked for: the program wants to see the debug registers itself */

/* The guest's processor state: N Z C V, SS, PAN, UAO, SSBS, D A I F, and the mode, which is checked. */
#define CPSR_ALLOWED  0xf0e013cfULL

#define ESR_CLASS(esr)         (((esr) >> 26) & 0x3f)
#define CLASS_REGISTER         0x18
#define CLASS_INSTRUCTION_FAULT 0x20
#define CLASS_DATA_FAULT       0x24
#define ESR_S1PTW              (1ULL << 7)
#define ESR_FAULT_KIND(esr)    ((esr) & 0x3c)        /* without the level */
#define FAULT_TRANSLATION      0x04
#define FAULT_PERMISSION       0x0c
#define FAULT_TLB_CONFLICT     0x30

#define ISS_REGISTER_MASK      0x3ffc1eULL           /* op0 op2 op1 CRn CRm */
#define ISS_ACTLR_EL1          0x320400ULL           /* 3 0 c1 c0 1 */
#define ISS_MDSCR_EL1          0x240004ULL           /* 2 0 c0 c2 2 */
/* DBGBVRn, DBGBCRn, DBGWVRn, DBGWCRn: 2 0 c0 cn 4 to 7 */
#define ISS_IS_BREAKPOINT(iss) (((iss) & 0x39fc00ULL) == 0x280000ULL)
#define ISS_OP2(iss)           (((iss) >> 17) & 7)
#define ISS_CRM(iss)           (((iss) >> 1) & 0xf)
#define ISS_RT(iss)            (((iss) >> 5) & 0x1f)

/* DBGBCR and DBGWCR without HMC and SSC, by which one could mean EL2. */
#define DEBUG_CONTROL_ALLOWED  0x1fff1fffULL

#define TIMER_ENABLE           1ULL
#define TIMER_MASKED           2ULL
#define TIMER_DUE              4ULL

static bool
state_is_legal(uint64_t cpsr)
{
	uint64_t mode = cpsr & 0x1f;                 /* EL0, EL1 with SP_EL0, EL1 with SP_EL1; 64 bits */
	return mode == 0 || mode == 4 || mode == 5;
}

/* Works out what the guest really gets. The program can change its page at any time: each value is read once. */
static void
set_controls(hv_vcpu_t *vcpu)
{
	arm_guest_context_t *context = vcpu->kif;
	arm_guest_controls_t *asked = vcpu->asked, *used = &context->ro.controls;
	arm_host_context_t *to = &vcpu->host_context;

	to->guest.hcr_el2 = HCR_ALWAYS | (os_atomic_load(&asked->hcr_el2, relaxed) & HCR_REQUESTS);
	to->guest.cptr_el2 = CPTR_ALWAYS | (os_atomic_load(&asked->cptr_el2, relaxed) & CPTR_REQUESTS);
	to->guest.mdcr_el2 = MDCR_ALWAYS | (os_atomic_load(&asked->mdcr_el2, relaxed) & MDCR_REQUESTS) |
	    (__builtin_arm_rsr64("MDCR_EL2") & MDCR_HPMN);
	to->guest.cnthctl_el2 = 0;                   /* the physical counter and timer belong to the kernel */
	to->guest.vmpidr_el2 = os_atomic_load(&asked->vmpidr_el2, relaxed) | (1ULL << 31);
	to->guest.vpidr_el2 = os_atomic_load(&asked->vpidr_el2, relaxed);
	/* The guest's time is mach_absolute_time() minus the program's offset. */
	uint64_t offset = os_atomic_load(&asked->virtual_timer_offset, relaxed);
	to->guest.cntvoff_el2 = offset - ml_get_abstime_offset();

	used->hcr_el2 = to->guest.hcr_el2;
	used->cptr_el2 = to->guest.cptr_el2;
	used->mdcr_el2 = to->guest.mdcr_el2;
	used->vmpidr_el2 = to->guest.vmpidr_el2;
	used->vpidr_el2 = to->guest.vpidr_el2;
	used->virtual_timer_offset = offset;
}

#pragma mark debug registers

/*
 * The guest's debug registers live in the block. Each access to them ends the guest's run (MDCR_EL2.TDA) and is done here.
 * Breakpoints and watchpoints are in the processor only while a guest runs that has switched one on, and the Mac's come
 * back afterwards.
 */
#define FOR_16(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)

static uint32_t
breakpoints(void)
{
	return (uint32_t)((__builtin_arm_rsr64("ID_AA64DFR0_EL1") >> 12) & 0xf) + 1;
}

static uint32_t
watchpoints(void)
{
	return (uint32_t)((__builtin_arm_rsr64("ID_AA64DFR0_EL1") >> 20) & 0xf) + 1;
}

/* Swaps the processor's registers with the values in the two arrays. */
static void
swap_debug(hv_debug_pair_t *b, hv_debug_pair_t *w)
{
	uint32_t bs = breakpoints(), ws = watchpoints();
	uint64_t value, control;

#define SWAP(kind, pairs, count, n) \
	if ((n) < (count)) { \
	        value = __builtin_arm_rsr64("DBG" kind "VR" #n "_EL1"); \
	        control = __builtin_arm_rsr64("DBG" kind "CR" #n "_EL1"); \
	        __builtin_arm_wsr64("DBG" kind "CR" #n "_EL1", 0); \
	        __builtin_arm_wsr64("DBG" kind "VR" #n "_EL1", (pairs)[n].value); \
	        __builtin_arm_wsr64("DBG" kind "CR" #n "_EL1", (pairs)[n].control); \
	        (pairs)[n].value = value; \
	        (pairs)[n].control = control; \
	}
#define SWAP_B(n) SWAP("B", b, bs, n)
#define SWAP_W(n) SWAP("W", w, ws, n)
	FOR_16(SWAP_B)
	FOR_16(SWAP_W)
	__builtin_arm_isb(ISB_SY);
}

/* Copies the guest's into the kernel's memory, checked. Says whether one of them is on. */
static bool
take_debug(hv_vcpu_t *vcpu)
{
	hv_debug_pair_t *b = vcpu->debug_registers, *w = b + 16;
	uint32_t bs = breakpoints(), ws = watchpoints();
	uint64_t on = 0;

	for (uint32_t i = 0; i < 16; i++) {
		vcpu->breakpoint[i].value = i < bs ? os_atomic_load(&b[i].value, relaxed) : 0;
		vcpu->breakpoint[i].control = i < bs ?
		    os_atomic_load(&b[i].control, relaxed) & DEBUG_CONTROL_ALLOWED : 0;
		vcpu->watchpoint[i].value = i < ws ? os_atomic_load(&w[i].value, relaxed) : 0;
		vcpu->watchpoint[i].control = i < ws ?
		    os_atomic_load(&w[i].control, relaxed) & DEBUG_CONTROL_ALLOWED : 0;
		on |= vcpu->breakpoint[i].control | vcpu->watchpoint[i].control;
	}
	return (on & 1) != 0;
}

/* The place in the block for a register that is kept there, or NULL. */
static uint64_t *
kept_register(hv_vcpu_t *vcpu, uint64_t iss, uint64_t *allowed)
{
	arm_guest_context_t *context = vcpu->kif;

	*allowed = ~0ULL;
	if ((iss & ISS_REGISTER_MASK) == ISS_ACTLR_EL1) {
		/* This processor's own controls: the guest reads what it has written, and nothing happens. */
		return &context->rw.banked_sysregs.actlr_el1;
	}
	if (os_atomic_load(&vcpu->asked->mdcr_el2, relaxed) & MDCR_KEEP_TRAPPING) {
		return NULL;
	}
	if ((iss & ISS_REGISTER_MASK) == ISS_MDSCR_EL1) {
		*allowed = HV_MDSCR_ALLOWED;
		return &context->rw.shared_sysregs.mdscr_el1;
	}
	if (ISS_IS_BREAKPOINT(iss)) {
		uint64_t n = ISS_CRM(iss);
		switch (ISS_OP2(iss)) {
		case 4:
			return &vcpu->debug_registers[n].value;
		case 5:
			return &vcpu->debug_registers[n].control;
		case 6:
			return &vcpu->debug_registers[16 + n].value;
		default:
			return &vcpu->debug_registers[16 + n].control;
		}
	}
	return NULL;
}

#if DEVELOPMENT || DEBUG
int hv_trail = 0;                                    /* kern.hv.trail: tell about so many more entries into guests */
extern vm_offset_t pl011_uart_address(void);
#define TRAIL(...) do { if (hv_trail > 0) { printf(__VA_ARGS__); } } while (0)
#else
#define TRAIL(...) do { } while (0)
#endif

#pragma mark exits

enum hv_next { GO_ON, TELL_THE_PROGRAM, NO_MEMORY };

/* The guest's own exceptions. If the program gets to see this one, all that belongs to it is in the block. */
static enum hv_next
handle_exception(hv_vcpu_t *vcpu)
{
	arm_guest_context_t *context = vcpu->kif;
	uint64_t esr = vcpu->host_context.exit.esr_el2, far = 0, ipa = 0, allowed;

	switch (ESR_CLASS(esr)) {
	case CLASS_INSTRUCTION_FAULT:
	case CLASS_DATA_FAULT:
		if (ESR_FAULT_KIND(esr) == FAULT_TLB_CONFLICT) {
			vcpu->host_context.flush_local_tlb = true;
			return GO_ON;
		}
		far = vcpu->host_context.exit.far_el2;
		if (ESR_FAULT_KIND(esr) == FAULT_PERMISSION && !(esr & ESR_S1PTW)) {
			/* HPFAR_EL2 is not valid here; hv_switch.s has asked the guest's own tables. */
			uint64_t par = vcpu->host_context.exit.par_el1;
			if (par & 1) {
				return GO_ON;        /* they have changed in the meantime */
			}
			ipa = (par & 0x0000fffffffff000ULL) | (far & 0xfff);
		} else {
			ipa = ((vcpu->host_context.exit.hpfar_el2 & 0x0000000ffffffff0ULL) << 8) | (far & 0xfff);
		}
		if (ESR_FAULT_KIND(esr) == FAULT_TRANSLATION) {
			switch (hv_space_fault(vcpu->vm, ipa)) {
			case HV_SUCCESS:
				return GO_ON;
			case HV_NO_RESOURCES:
				return NO_MEMORY;
			default:
				break;               /* a device, or a mistake of the guest */
			}
		}
		break;
	case CLASS_REGISTER: {
		uint64_t *kept = kept_register(vcpu, esr, &allowed);
		if (kept != NULL) {
			uint64_t n = ISS_RT(esr);
			if (!(esr & 1)) {
				*kept = (n < 31 ? context->rw.regs.x[n] : 0) & allowed;
				vcpu->debug = take_debug(vcpu);
			} else if (n < 31) {
				context->rw.regs.x[n] = *kept;
			}
			context->rw.regs.pc += 4;
			return GO_ON;
		}
		break;
	}
	default:
		break;
	}
	context->ro.exit.vmexit_esr = (uint32_t)esr;
	context->ro.exit.vmexit_iss = esr & 0x1ffffff;
	context->ro.exit.vmexit_far = far;
	context->ro.exit.vmexit_ipa = ipa;
	return TELL_THE_PROGRAM;
}

/* The guest's timer, as it was when the guest stopped, and the program's mask, which it can set at any time. */
static bool
timer_is_due(hv_vcpu_t *vcpu)
{
	return (vcpu->kif->rw.banked_sysregs.cntv_ctl_el0 & (TIMER_ENABLE | TIMER_MASKED | TIMER_DUE)) ==
	       (TIMER_ENABLE | TIMER_DUE) && !(os_atomic_load(&vcpu->asked->timer, relaxed) & HV_TIMER_MASK);
}

hv_return_t
hv_trap_vcpu_run(__unused uint64_t arg)
{
	hv_vcpu_t *vcpu = hv_get_vcpu();

	if (vcpu == NULL) {
		return HV_NO_DEVICE;
	}
	hv_vm_t *vm = vcpu->vm;
	arm_guest_context_t *context = vcpu->kif;
	arm_host_context_t *host = &vcpu->host_context;
	__auto_type slot = &vm->vcpu_byid[vcpu->id];
	uint32_t reason;

	uint64_t changed = os_atomic_xchg(vcpu->changed, 0, relaxed);
	if (changed & (HV_GROUPS_PRIVATE | HV_GROUP_GIC)) {
		return HV_UNSUPPORTED;
	}
	set_controls(vcpu);
	if (!(os_atomic_load(&context->rw.banked_sysregs.sctlr_el1, relaxed) & 1) &&
	    (!vcpu->has_run || (vcpu->had_mmu && (changed & HV_GROUP_SYSREGS)))) {
		hv_space_clean(vm);                  /* the program starts it, or starts it anew, without its MMU */
	}
	vcpu->has_run = true;
	vcpu->had_mmu = false;
	if (changed & HV_GROUP_DEBUG) {
		vcpu->debug = take_debug(vcpu);
	}
	host->guest_context = context;
	host->guest.vtcr_el2 = hv_space_vtcr();
	host->guest.vttbr_el2 = vm->vttbr;
	TRAIL("hv: run: hcr 0x%llx cptr 0x%llx mdcr 0x%llx vtcr 0x%llx vttbr 0x%llx pc 0x%llx cpsr 0x%llx sctlr 0x%llx\n", host->guest.hcr_el2,
	    host->guest.cptr_el2, host->guest.mdcr_el2, host->guest.vtcr_el2, host->guest.vttbr_el2, context->rw.regs.pc,
	    (uint64_t)context->rw.regs.cpsr, context->rw.banked_sysregs.sctlr_el1);

	for (;;) {
		uint64_t cpsr = os_atomic_load(&context->rw.regs.cpsr, relaxed);
		if (!state_is_legal(cpsr)) {
			return HV_ILLEGAL_GUEST_STATE;
		}
		host->guest.spsr_el2 = cpsr & CPSR_ALLOWED;

		/*
		 * Not ml_set_interrupts_enabled(): interrupts are not kept waiting here, they end the guest's run. The
		 * kernel must not count the guest's time as time without interrupts.
		 */
		uint64_t daif = __builtin_arm_rsr64("DAIF");
		__builtin_arm_wsr64("DAIFSet", DAIFSC_ALL);
		int cpu = cpu_number();
		os_atomic_store(&slot->cpu, cpu, seq_cst);
		if (os_atomic_xchg(&slot->notified, false, seq_cst)) {
			reason = ARM_VMEXIT_REASON_NONE;
		} else if (current_cpu_datap()->cpu_pending_ast != AST_NONE) {
			reason = ARM_VMEXIT_REASON_HOST_AST; /* on the way back to the program it is dealt with */
		} else {
			/* Another processor of this machine ran here last: the TLB may hold entries that are only its own. */
			uint8_t last = vm->last_on_cpu[cpu], self = (uint8_t)(vcpu->id + 1);
			if (last != self) {
				host->flush_local_tlb |= last != 0;
				vm->last_on_cpu[cpu] = self;
			}
			/* While the program has masked it, a timer that is due must not end each run at once. */
			ml_guest_timer_interrupt(!(os_atomic_load(&vcpu->asked->timer, relaxed) & HV_TIMER_MASK));
			if (vcpu->debug) {
				swap_debug(vcpu->breakpoint, vcpu->watchpoint);
			}
#if DEVELOPMENT || DEBUG
			host->trail = hv_trail > 0 ? pl011_uart_address() : 0;
#endif
			uint64_t begin = mach_absolute_time();
			hv_enter_guest(context, host);
			*vcpu->time_in_guest += mach_absolute_time() - begin;
			if (vcpu->debug) {
				swap_debug(vcpu->breakpoint, vcpu->watchpoint);
			}
			host->flush_local_tlb = false;
			vcpu->had_mmu |= context->rw.banked_sysregs.sctlr_el1 & 1;
			reason = UINT32_MAX;
		}
		os_atomic_store(&slot->cpu, -1, release);
		__builtin_arm_wsr64("DAIF", daif);           /* a waiting interrupt is taken here */
#if DEVELOPMENT || DEBUG
		if (host->trail != 0) {
			printf(" exit %llu esr 0x%llx far 0x%llx hpfar 0x%llx pc 0x%llx cpu %d\n", host->exit.type, host->exit.esr_el2,
			    host->exit.far_el2, host->exit.hpfar_el2, context->rw.regs.pc, cpu);
			host->trail = 0;
			hv_trail--;
		}
#endif

		if (reason == UINT32_MAX) {
			if (host->exit.type == HV_EXIT_SERROR) {
				/*
				 * Memory or a device has reported an error, and with this exit the report is used up. Whose access it was
				 * is not known; the guest does not go on as if nothing had happened, but it cannot stop the Mac either.
				 */
				printf("hypervisor: SError while a guest ran, esr 0x%llx, pc 0x%llx, cpu %d\n", host->exit.esr_el2,
				    context->rw.regs.pc, cpu);
				return HV_ERROR;
			}
			if (host->exit.type != HV_EXIT_SYNC) {
				/* The Mac's interrupt, dealt with by now, or the guest's timer. Stopping comes first. */
				if (!timer_is_due(vcpu) || os_atomic_load(&slot->notified, relaxed)) {
					continue;
				}
				reason = ARM_VMEXIT_REASON_FIQ;
			} else {
				switch (handle_exception(vcpu)) {
				case GO_ON:
					continue;
				case NO_MEMORY:
					return HV_NO_RESOURCES;
				case TELL_THE_PROGRAM:
					reason = ARM_VMEXIT_REASON_SYNC;
					break;
				}
			}
		}
		context->ro.exit.vmexit_reason = reason;
		return HV_SUCCESS;
	}
}
