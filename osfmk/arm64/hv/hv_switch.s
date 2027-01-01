/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * The switch into a guest and back, for a kernel that runs at EL2 with VHE.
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

#include <machine/asm.h>
#include <arm64/proc_reg.h>
#include <arm64/cortex_a76_asm.h>
#include <arm64/hv/hv_switch.h>

/*
 * Between the two there is no kernel: TPIDR_EL1 is the guest's, so no code of the kernel, no stack and no lock may be
 * used, and an exception must not reach the kernel's vectors. SP_EL2 points to struct arm_host_context instead of a stack.
 * With HCR_EL2.E2H set and TGE clear, the names with _EL12 and _EL02 are the registers of the guest.
 */

/*
 * For the first steps on a new processor: a letter on the serial line for each part of the switch, written straight into the
 * PL011 (kern.hv.trail). Changes x9 and x10; x1 is the structure.
 */
.macro TRAIL letter
#if DEVELOPMENT || DEBUG
	ldr		x9, [x1, #HV_SWITCH_TRAIL]
	cbz		x9, Ltrail_end_\@
Ltrail_wait_\@:
	ldr		w10, [x9, #0x18]					// UARTFR
	tbnz	w10, #5, Ltrail_wait_\@			// full
	mov		w10, #\letter
	str		w10, [x9]
Ltrail_end_\@:
#endif
.endm

	.text
	.align 2
/*
 * void hv_enter_guest(arm_guest_context_t *guest_context, arm_host_context_t *host_context)
 *
 * Called on the thread's kernel stack (SP_EL0) with D, A, I and F masked. Returns when the guest stops.
 */
	.globl EXT(hv_enter_guest)
LEXT(hv_enter_guest)
	ARM64_PROLOG
	sub		sp, sp, #0xc0
	stp		x19, x20, [sp, #0x00]
	stp		x21, x22, [sp, #0x10]
	stp		x23, x24, [sp, #0x20]
	stp		x25, x26, [sp, #0x30]
	stp		x27, x28, [sp, #0x40]
	stp		x29, x30, [sp, #0x50]
	stp		d8, d9, [sp, #0x60]
	stp		d10, d11, [sp, #0x70]
	stp		d12, d13, [sp, #0x80]
	stp		d14, d15, [sp, #0x90]
	mrs		x9, FPCR
	mrs		x10, FPSR
	stp		x9, x10, [sp, #0xa0]
	str		x18, [sp, #0xb0]

	TRAIL	'a'
	/*
	 * The Mac's state. The registers are read while the kernel's own vectors and stack are still there: an exception here
	 * is a panic with a text. (SSBS is not among them: the Cortex-A76 has the bit, but not the instructions. Each
	 * exception sets it anew, so nothing is lost.)
	 */
	mrs		x9, TPIDR_EL1
	mrs		x10, TPIDR_EL0
	stp		x9, x10, [x1, #(HV_SWITCH_HOST + 16)]
	mrs		x9, TPIDRRO_EL0
	mrs		x10, HCR_EL2
	stp		x9, x10, [x1, #(HV_SWITCH_HOST + 32)]
	mrs		x9, CPTR_EL2
	mrs		x10, MDCR_EL2
	stp		x9, x10, [x1, #(HV_SWITCH_HOST + 48)]
	mrs		x9, CNTHCTL_EL2
	mrs		x10, MDSCR_EL1
	stp		x9, x10, [x1, #(HV_SWITCH_HOST + 64)]
	mrs		x9, VBAR_EL2
	mrs		x10, VMPIDR_EL2
	stp		x9, x10, [x1, #(HV_SWITCH_HOST + 80)]
	mrs		x9, VPIDR_EL2
	str		x9, [x1, #(HV_SWITCH_HOST + 96)]

	/* The stack and the vectors change together. From here on SP_EL2 is the address of the structure. */
	adrp	x11, Lhv_vectors@page
	add		x11, x11, Lhv_vectors@pageoff
	mov		x9, sp
	msr		SPSel, #1
	mov		x10, sp
	stp		x9, x10, [x1, #(HV_SWITCH_HOST + 0)]
	mov		sp, x1
	msr		VBAR_EL2, x11
	isb		sy
	TRAIL	'b'

	/* Floating point first, as long as the Mac's CPTR_EL2 allows it. */
	add		x9, x0, #HV_CTX_Q
	ldp		q0, q1, [x9, #0x0]
	ldp		q2, q3, [x9, #0x20]
	ldp		q4, q5, [x9, #0x40]
	ldp		q6, q7, [x9, #0x60]
	ldp		q8, q9, [x9, #0x80]
	ldp		q10, q11, [x9, #0xa0]
	ldp		q12, q13, [x9, #0xc0]
	ldp		q14, q15, [x9, #0xe0]
	ldp		q16, q17, [x9, #0x100]
	ldp		q18, q19, [x9, #0x120]
	ldp		q20, q21, [x9, #0x140]
	ldp		q22, q23, [x9, #0x160]
	ldp		q24, q25, [x9, #0x180]
	ldp		q26, q27, [x9, #0x1a0]
	ldp		q28, q29, [x9, #0x1c0]
	ldp		q30, q31, [x9, #0x1e0]
	ldr		w9, [x0, #HV_CTX_FPSR]
	ldr		w10, [x0, #(HV_CTX_FPSR + 4)]
	msr		FPSR, x9
	msr		FPCR, x10

	TRAIL	'c'
	/* The guest's memory, then its rules: TGE goes off here. */
	ldp		x9, x10, [x1, #(HV_SWITCH_GUEST + 56)]
	msr		VTCR_EL2, x9
	msr		VTTBR_EL2, x10
	isb		sy
	TRAIL	'd'
	ldp		x9, x10, [x1, #(HV_SWITCH_GUEST + 0)]
	msr		HCR_EL2, x9
	msr		CPTR_EL2, x10
	ldp		x9, x10, [x1, #(HV_SWITCH_GUEST + 16)]
	msr		MDCR_EL2, x9
	msr		CNTHCTL_EL2, x10
	ldp		x9, x10, [x1, #(HV_SWITCH_GUEST + 32)]
	msr		VMPIDR_EL2, x9
	msr		VPIDR_EL2, x10
	ldr		x9, [x1, #(HV_SWITCH_GUEST + 48)]
	msr		CNTVOFF_EL2, x9
	isb		sy
	TRAIL	'e'
	ldr		x9, [x1, #HV_SWITCH_FLUSH]
	cbz		x9, 1f
	tlbi	vmalle1							// this core, this machine
	dsb		nsh
	isb		sy
1:
	TRAIL	'f'
	add		x9, x0, #HV_CTX_SHARED
	ldp		x10, x11, [x9, #0x0]
	mov		w12, #HV_MDSCR_ALLOWED
	and		x10, x10, x12						// the program can write anything there
	msr		MDSCR_EL1, x10
	msr		TPIDR_EL1, x11
	ldp		x10, x11, [x9, #0x10]
	msr		TPIDR_EL0, x10
	msr		TPIDRRO_EL0, x11
	ldp		x10, x11, [x9, #0x20]
	msr		SP_EL0, x10
	msr		SP_EL1, x11
	ldp		x10, x11, [x9, #0x30]
	msr		PAR_EL1, x10
	msr		CSSELR_EL1, x11
	add		x9, x0, #HV_CTX_BANKED
	ldr		x10, [x9, #0x0]
	msr		TTBR0_EL12, x10
	ldr		x10, [x9, #0x8]
	msr		TTBR1_EL12, x10
	ldr		x10, [x9, #0x10]
	msr		TCR_EL12, x10
	ldr		x10, [x9, #0x18]
	msr		ELR_EL12, x10
	ldr		x10, [x9, #0x20]
	msr		FAR_EL12, x10
	ldr		x10, [x9, #0x28]
	msr		ESR_EL12, x10
	ldr		x10, [x9, #0x30]
	msr		MAIR_EL12, x10
	ldr		x10, [x9, #0x38]
	msr		AMAIR_EL12, x10
	ldr		x10, [x9, #0x40]
	msr		VBAR_EL12, x10
	ldr		x10, [x9, #0x48]
	msr		CNTV_CVAL_EL02, x10
	ldr		x10, [x9, #0x60]
	msr		SCTLR_EL12, x10
	ldr		x10, [x9, #0x68]
	msr		CPACR_EL12, x10
	ldr		x10, [x9, #0x70]
	msr		SPSR_EL12, x10
	ldr		x10, [x9, #0x78]
	msr		AFSR0_EL12, x10
	ldr		x10, [x9, #0x80]
	msr		AFSR1_EL12, x10
	ldr		x10, [x9, #0x88]
	msr		CONTEXTIDR_EL12, x10
	ldr		x10, [x9, #0x90]
	msr		CNTV_CTL_EL02, x10
	ldr		x10, [x9, #0xa0]
	msr		CNTKCTL_EL12, x10
	ldr		x9, [x1, #(HV_SWITCH_GUEST + 72)]						// checked by the kernel
	msr		SPSR_EL2, x9
	ldr		x9, [x0, #HV_CTX_PC]
	msr		ELR_EL2, x9
	TRAIL	'g'
	ldp		x2, x3, [x0, #(HV_CTX_X + 0x10)]
	ldp		x4, x5, [x0, #(HV_CTX_X + 0x20)]
	ldp		x6, x7, [x0, #(HV_CTX_X + 0x30)]
	ldp		x8, x9, [x0, #(HV_CTX_X + 0x40)]
	ldp		x10, x11, [x0, #(HV_CTX_X + 0x50)]
	ldp		x12, x13, [x0, #(HV_CTX_X + 0x60)]
	ldp		x14, x15, [x0, #(HV_CTX_X + 0x70)]
	ldp		x16, x17, [x0, #(HV_CTX_X + 0x80)]
	ldp		x18, x19, [x0, #(HV_CTX_X + 0x90)]
	ldp		x20, x21, [x0, #(HV_CTX_X + 0xa0)]
	ldp		x22, x23, [x0, #(HV_CTX_X + 0xb0)]
	ldp		x24, x25, [x0, #(HV_CTX_X + 0xc0)]
	ldp		x26, x27, [x0, #(HV_CTX_X + 0xd0)]
	ldp		x28, x29, [x0, #(HV_CTX_X + 0xe0)]
	ldr		x30, [x0, #(HV_CTX_X + 0xf0)]
	ldp		x0, x1, [x0, #HV_CTX_X]
	eret
	dsb		nsh									// nothing behind this is run ahead of time
	isb		sy

/* From the guest. x0 and x1 are in "scratch", and x1 is the kind of exception. */
Lhv_exit:
	ldr		x0, [sp, #HV_SWITCH_CONTEXT]
	stp		x2, x3, [x0, #(HV_CTX_X + 0x10)]
	stp		x4, x5, [x0, #(HV_CTX_X + 0x20)]
	stp		x6, x7, [x0, #(HV_CTX_X + 0x30)]
	stp		x8, x9, [x0, #(HV_CTX_X + 0x40)]
	stp		x10, x11, [x0, #(HV_CTX_X + 0x50)]
	stp		x12, x13, [x0, #(HV_CTX_X + 0x60)]
	stp		x14, x15, [x0, #(HV_CTX_X + 0x70)]
	stp		x16, x17, [x0, #(HV_CTX_X + 0x80)]
	stp		x18, x19, [x0, #(HV_CTX_X + 0x90)]
	stp		x20, x21, [x0, #(HV_CTX_X + 0xa0)]
	stp		x22, x23, [x0, #(HV_CTX_X + 0xb0)]
	stp		x24, x25, [x0, #(HV_CTX_X + 0xc0)]
	stp		x26, x27, [x0, #(HV_CTX_X + 0xd0)]
	stp		x28, x29, [x0, #(HV_CTX_X + 0xe0)]
	str		x30, [x0, #(HV_CTX_X + 0xf0)]
	mov		x2, x1
	ldp		x3, x4, [sp, #HV_SWITCH_SCRATCH]
	stp		x3, x4, [x0, #HV_CTX_X]
	mov		x1, sp
	CLEAR_BRANCH_HISTORY	x9
	TRAIL	'h'
	mrs		x3, ESR_EL2
	stp		x2, x3, [x1, #HV_SWITCH_EXIT]
	mrs		x4, FAR_EL2
	mrs		x5, HPFAR_EL2
	stp		x4, x5, [x1, #(HV_SWITCH_EXIT + 0x10)]
	mrs		x9, ELR_EL2
	str		x9, [x0, #HV_CTX_PC]
	mrs		x9, SPSR_EL2
	str		w9, [x0, #HV_CTX_CPSR]

	add		x9, x0, #HV_CTX_SHARED
	mrs		x10, MDSCR_EL1
	mrs		x11, TPIDR_EL1
	stp		x10, x11, [x9, #0x0]
	mrs		x10, TPIDR_EL0
	mrs		x11, TPIDRRO_EL0
	stp		x10, x11, [x9, #0x10]
	mrs		x10, SP_EL0
	mrs		x11, SP_EL1
	stp		x10, x11, [x9, #0x20]
	mrs		x10, PAR_EL1
	mrs		x11, CSSELR_EL1
	stp		x10, x11, [x9, #0x30]
	add		x9, x0, #HV_CTX_BANKED
	mrs		x10, TTBR0_EL12
	str		x10, [x9, #0x0]
	mrs		x10, TTBR1_EL12
	str		x10, [x9, #0x8]
	mrs		x10, TCR_EL12
	str		x10, [x9, #0x10]
	mrs		x10, ELR_EL12
	str		x10, [x9, #0x18]
	mrs		x10, FAR_EL12
	str		x10, [x9, #0x20]
	mrs		x10, ESR_EL12
	str		x10, [x9, #0x28]
	mrs		x10, MAIR_EL12
	str		x10, [x9, #0x30]
	mrs		x10, AMAIR_EL12
	str		x10, [x9, #0x38]
	mrs		x10, VBAR_EL12
	str		x10, [x9, #0x40]
	mrs		x10, CNTV_CVAL_EL02
	str		x10, [x9, #0x48]
	mrs		x10, SCTLR_EL12
	str		x10, [x9, #0x60]
	mrs		x10, CPACR_EL12
	str		x10, [x9, #0x68]
	mrs		x10, SPSR_EL12
	str		x10, [x9, #0x70]
	mrs		x10, AFSR0_EL12
	str		x10, [x9, #0x78]
	mrs		x10, AFSR1_EL12
	str		x10, [x9, #0x80]
	mrs		x10, CONTEXTIDR_EL12
	str		x10, [x9, #0x88]
	mrs		x10, CNTV_CTL_EL02
	str		x10, [x9, #0x90]
	mrs		x10, CNTKCTL_EL12
	str		x10, [x9, #0xa0]
	msr		CNTV_CTL_EL02, xzr				// or its interrupt would come to the kernel
	TRAIL	'i'

	/*
	 * A permission fault does not say which guest-physical address it was. The guest's own tables know it. PAR_EL1 is
	 * saved already.
	 */
	cbnz	x2, 2f							// HV_EXIT_SYNC is 0
	ubfx	x9, x3, #26, #6
	and		x9, x9, #~4						// 0x20 and 0x24: faults of instructions and data
	cmp		x9, #0x20
	b.ne	2f
	and		x9, x3, #0x3c
	cmp		x9, #0x0c						// permission
	b.ne	2f
	tbnz	x3, #7, 2f						// while the guest's tables were read: HPFAR_EL2 is right
	at		s1e1r, x4
	isb		sy
	mrs		x9, PAR_EL1
	str		x9, [x1, #(HV_SWITCH_EXIT + 0x20)]
2:
	/* The Mac's rules: TGE is on again. */
	ldp		x9, x10, [x1, #(HV_SWITCH_HOST + 40)]
	msr		HCR_EL2, x9
	msr		CPTR_EL2, x10
	isb		sy
	msr		VTTBR_EL2, xzr
	ldp		x9, x10, [x1, #(HV_SWITCH_HOST + 56)]
	msr		MDCR_EL2, x9
	msr		CNTHCTL_EL2, x10
	ldr		x9, [x1, #(HV_SWITCH_HOST + 72)]
	msr		MDSCR_EL1, x9
	ldp		x9, x10, [x1, #(HV_SWITCH_HOST + 88)]
	msr		VMPIDR_EL2, x9
	msr		VPIDR_EL2, x10
	ldp		x9, x10, [x1, #(HV_SWITCH_HOST + 16)]
	msr		TPIDR_EL1, x9
	msr		TPIDR_EL0, x10
	ldr		x9, [x1, #(HV_SWITCH_HOST + 32)]
	msr		TPIDRRO_EL0, x9
	msr		PAN, #1
	isb		sy
	TRAIL	'j'

	add		x9, x0, #HV_CTX_Q
	stp		q0, q1, [x9, #0x0]
	stp		q2, q3, [x9, #0x20]
	stp		q4, q5, [x9, #0x40]
	stp		q6, q7, [x9, #0x60]
	stp		q8, q9, [x9, #0x80]
	stp		q10, q11, [x9, #0xa0]
	stp		q12, q13, [x9, #0xc0]
	stp		q14, q15, [x9, #0xe0]
	stp		q16, q17, [x9, #0x100]
	stp		q18, q19, [x9, #0x120]
	stp		q20, q21, [x9, #0x140]
	stp		q22, q23, [x9, #0x160]
	stp		q24, q25, [x9, #0x180]
	stp		q26, q27, [x9, #0x1a0]
	stp		q28, q29, [x9, #0x1c0]
	stp		q30, q31, [x9, #0x1e0]
	mrs		x9, FPSR
	mrs		x10, FPCR
	str		w9, [x0, #HV_CTX_FPSR]
	str		w10, [x0, #(HV_CTX_FPSR + 4)]

	TRAIL	'k'
	/* The kernel's stack and its vectors, together again. */
	ldr		x11, [x1, #(HV_SWITCH_HOST + 80)]
	ldp		x9, x10, [x1, #(HV_SWITCH_HOST + 0)]
	mov		sp, x10
	msr		SPSel, #0
	mov		sp, x9
	msr		VBAR_EL2, x11
	isb		sy
	ldr		x18, [sp, #0xb0]
	ldp		x9, x10, [sp, #0xa0]
	msr		FPCR, x9
	msr		FPSR, x10
	ldp		d14, d15, [sp, #0x90]
	ldp		d12, d13, [sp, #0x80]
	ldp		d10, d11, [sp, #0x70]
	ldp		d8, d9, [sp, #0x60]
	ldp		x29, x30, [sp, #0x50]
	ldp		x27, x28, [sp, #0x40]
	ldp		x25, x26, [sp, #0x30]
	ldp		x23, x24, [sp, #0x20]
	ldp		x21, x22, [sp, #0x10]
	ldp		x19, x20, [sp, #0x00]
	add		sp, sp, #0xc0
	ARM64_STACK_EPILOG

/*
 * An exception of the switch itself, which must never happen. The kernel's state comes back, and its own vector reports
 * it with the registers as they were.
 */
Lhv_unexpected:
	stp		x0, x1, [sp, #HV_SWITCH_SCRATCH]
	mov		x1, sp
	ldr		x0, [x1, #(HV_SWITCH_HOST + 40)]
	msr		HCR_EL2, x0
	ldr		x0, [x1, #(HV_SWITCH_HOST + 48)]
	msr		CPTR_EL2, x0
	ldr		x0, [x1, #(HV_SWITCH_HOST + 16)]
	msr		TPIDR_EL1, x0
	ldr		x0, [x1, #(HV_SWITCH_HOST + 80)]
	msr		VBAR_EL2, x0
	ldr		x0, [x1, #(HV_SWITCH_HOST + 88)]
	msr		VMPIDR_EL2, x0
	ldr		x0, [x1, #(HV_SWITCH_HOST + 0)]
	msr		SP_EL0, x0
	isb		sy
	ldr		x0, [x1, #(HV_SWITCH_HOST + 8)]
	mov		sp, x0
	ldp		x0, x1, [x1, #HV_SWITCH_SCRATCH]
	b		EXT(ExceptionVectorsBase) + 0x200			// synchronous, from this level with its own stack

.macro FROM_GUEST kind
	.align 7
	stp		x0, x1, [sp, #HV_SWITCH_SCRATCH]
	mov		x1, #\kind
	b		Lhv_exit
.endmacro

.macro UNEXPECTED
	.align 7
	b		Lhv_unexpected
.endmacro

	.align 11
Lhv_vectors:
	UNEXPECTED
	UNEXPECTED
	UNEXPECTED
	UNEXPECTED
	UNEXPECTED
	UNEXPECTED
	UNEXPECTED
	UNEXPECTED
	FROM_GUEST HV_EXIT_SYNC
	FROM_GUEST HV_EXIT_IRQ
	FROM_GUEST HV_EXIT_FIQ
	FROM_GUEST HV_EXIT_SERROR
	FROM_GUEST HV_EXIT_SYNC						// from 32-bit programs in the guest
	FROM_GUEST HV_EXIT_IRQ
	FROM_GUEST HV_EXIT_FIQ
	FROM_GUEST HV_EXIT_SERROR
	.align 7

/*
 * void hv_flush_tlb(uint64_t vttbr, uint64_t vtcr, uint64_t hcr)
 *
 * On all cores, all that belongs to this machine, both stages.
 */
	.align 2
	.globl EXT(hv_flush_tlb)
LEXT(hv_flush_tlb)
	ARM64_PROLOG
	mrs		x9, DAIF
	msr		DAIFSet, #15
	mrs		x10, HCR_EL2
	mrs		x11, VTTBR_EL2
	mrs		x12, VTCR_EL2
	dsb		ish									// the change in the tables
	msr		VTCR_EL2, x1
	msr		VTTBR_EL2, x0
	isb		sy
	msr		HCR_EL2, x2							// without TGE: the instruction means the guest's TLB entries
	isb		sy
	tlbi	vmalls12e1is
	dsb		ish
	tlbi	vmalls12e1is						// Arm's erratum 4193800: a write could still slip through after one
	dsb		ish
	isb		sy
	msr		HCR_EL2, x10
	isb		sy
	msr		VTTBR_EL2, x11
	msr		VTCR_EL2, x12
	isb		sy
	msr		DAIF, x9
	ret

/* vim: set ts=4: */
