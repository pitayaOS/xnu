/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md. Apple names this file in osfmk/conf/files.arm64 and has not
 * published it; the interface is that of its callers and of genassym.c.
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
#include <arm64/asm.h>
#include <arm64/proc_reg.h>
#include <arm64/exception_asm.h>
#include <machine/asm.h>
#include <arm/pmap.h>
#include <pexpert/arm64/board_config.h>
#include "assym.s"

/*
 * void hibernate_machine_entrypoint(uint32_t headerPpnum)
 *
 * The boot loader comes here with the MMU off, once the first part of the image is in memory and the segments of
 * hibSegInfo are where they were. Only those segments can be used; this file is one of them (Makefile.arm64).
 *
 *	x19	page number of the image's header
 *	x20	from a physical address to the kernel's
 *	x21	from a physical address to the one of the temporary map
 */
	.text
	.align 12
	.globl EXT(hibernate_machine_entrypoint)
LEXT(hibernate_machine_entrypoint)
	b		Lhibernate_begin
#if KERNEL_EL2_SUPPORT
	/* As in LowResetVectorBase: the boot loader may enter at EL2 */
	.align	3
	.ascii	"XNUatEL2"
#endif

	.align	3
Lhibernate_begin:
#if KERNEL_EL2_SUPPORT
	BECOME_HOST_AT_EL2 x9
#endif
	msr		DAIFSet, #(DAIFSC_ALL)
	msr		OSLAR_EL1, xzr
	mov		w19, w0
	adrp	x0, Lhibernate_vectors@page
	add		x0, x0, Lhibernate_vectors@pageoff
	msr		VBAR_EL1, x0
	mov		x0, #(CPACR_FPEN_ENABLE)
	msr		CPACR_EL1, x0
	isb		sy

	// The stack: restore1StackOffset counts from the first page of this code
	lsl		x9, x19, #(ARM_PGSHIFT)
	ldr		w10, [x9, #HIBHDR_CODEPAGE]
	lsl		x10, x10, #(ARM_PGSHIFT)
	ldr		w11, [x9, #HIBHDR_STACKOFFSET]
	add		x10, x10, x11
	msr		SPSel, #1								// For exceptions, a page below
	sub		x11, x10, #(PGBYTES)
	mov		sp, x11
	msr		SPSel, #0
	mov		sp, x10
	mov		fp, xzr

	// Makes the temporary page tables, in pages that the image does not need
	mov		w0, w19
	bl		EXT(pal_hib_resume_tramp)

	adrp	x9, EXT(gHibTramp)@page
	add		x9, x9, EXT(gHibTramp)@pageoff
	ldr		x10, [x9, #HIBTRAMP_TTBR0]
	ldr		x11, [x9, #HIBTRAMP_TTBR1]
	ldr		x21, [x9, #HIBTRAMP_MEMSLIDE]
	adrp	x9, EXT(gHibernateGlobals)@page
	add		x9, x9, EXT(gHibernateGlobals)@pageoff
	ldr		x20, [x9, #HIBGLOBALS_KERNELSLIDE]

	msr		TPIDR_EL1, x20							// For the exceptions below
	msr		TTBR0_EL1, x10
	msr		TTBR1_EL1, x11
	MOV64	x0, TCR_EL1_BOOT
	msr		TCR_EL1, x0
	// The only two kinds of memory in hibernate_restore.c
	mov		x0, #(MAIR_WRITEBACK << MAIR_ATTR_SHIFT(CACHE_ATTRINDX_WRITEBACK))
	mov		x1, #(MAIR_DISABLE << MAIR_ATTR_SHIFT(CACHE_ATTRINDX_DISABLE))
	orr		x0, x0, x1
	msr		MAIR_EL1, x0
	isb		sy
	tlbi	vmalle1
	ic		iallu
	dsb		sy
	isb		sy
	MOV64	x0, SCTLR_EL1_DEFAULT
	msr		SCTLR_EL1, x0
	isb		sy

	// This code goes on at its physical address, which TTBR0 maps; the restore runs at the kernel's own
	mov		x9, sp
	add		x9, x9, x21
	mov		sp, x9
	msr		SPSel, #1
	mov		x9, sp
	add		x9, x9, x21
	mov		sp, x9
	msr		SPSel, #0
	adrp	x8, EXT(hibernate_kernel_entrypoint)@page
	add		x8, x8, EXT(hibernate_kernel_entrypoint)@pageoff
	add		x8, x8, x20
	mov		w0, w19
	mov		x1, xzr
	mov		x2, xzr
	mov		x3, xzr
	blr		x8

	// All memory is back. The reset vector reads it with the caches off
	bl		EXT(FlushPoC_Dcache)
	MOV64	x0, SCTLR_EL1_MMU_OFF
	msr		SCTLR_EL1, x0
	isb		sy
	bl		EXT(FlushPoC_Dcache)
	tlbi	vmalle1
	ic		iallu
	dsb		sy
	isb		sy
	adrp	x8, EXT(LowResetVectorBase)@page
	add		x8, x8, EXT(LowResetVectorBase)@pageoff
	br		x8

/*
 * Exceptions, none of which is expected. hibernate_trap() says on the serial line what has happened, which it can do only
 * while the temporary map is on.
 */
	.align	11
Lhibernate_vectors:
	.rept	16
#if DEVELOPMENT || DEBUG
	msr		SPSel, #1
	sub		sp, sp, #(ARM_CONTEXT_SIZE)
	stp		x0, x1, [sp, #SS64_X0]
	adr		x1, .
	b		Lhibernate_trapped
#else
	b		.
#endif
	.align	7
	.endr

#if DEVELOPMENT || DEBUG
Lhibernate_trapped:
	mrs		x0, SCTLR_EL1
	tbz		x0, #0, .								// The MMU is off
	stp		x2, x3, [sp, #SS64_X0 + 16]
	stp		x4, x5, [sp, #SS64_X0 + 32]
	stp		x6, x7, [sp, #SS64_X0 + 48]
	stp		x8, x9, [sp, #SS64_X0 + 64]
	stp		x10, x11, [sp, #SS64_X0 + 80]
	stp		x12, x13, [sp, #SS64_X0 + 96]
	stp		x14, x15, [sp, #SS64_X0 + 112]
	stp		x16, x17, [sp, #SS64_X0 + 128]
	stp		x18, x19, [sp, #SS64_X0 + 144]
	stp		x20, x21, [sp, #SS64_X0 + 160]
	stp		x22, x23, [sp, #SS64_X0 + 176]
	stp		x24, x25, [sp, #SS64_X0 + 192]
	stp		x26, x27, [sp, #SS64_X0 + 208]
	str		x28, [sp, #SS64_X0 + 224]
	str		fp, [sp, #SS64_FP]
	str		lr, [sp, #SS64_LR]
	mrs		x2, SP_EL0
	str		x2, [sp, #SS64_SP]
	mrs		x2, ELR_EL1
	str		x2, [sp, #SS64_PC]
	mrs		x2, SPSR_EL1
	str		w2, [sp, #SS64_CPSR]
	mrs		x2, FAR_EL1
	str		x2, [sp, #SS64_FAR]
	mrs		x2, ESR_EL1
	str		x2, [sp, #SS64_ESR]
	mov		x0, sp
	// VBAR is a physical address, but the data is there only at the kernel's own
	adrp	x8, EXT(hibernate_trap)@page
	add		x8, x8, EXT(hibernate_trap)@pageoff
	mrs		x9, TPIDR_EL1							// kernelSlide, from above
	add		x8, x8, x9
	br		x8
#endif /* DEVELOPMENT || DEBUG */
