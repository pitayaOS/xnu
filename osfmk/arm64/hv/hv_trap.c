/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * The calls of Hypervisor.framework: machines and virtual processors.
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

#include <mach/vm_statistics.h>
#include <mach/mach_vm.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/kalloc.h>
#include <kern/ast.h>
#include <kern/machine.h>
#include <kern/processor.h>
#include <kern/macos27.h>
#include <kern/misc_protos.h>
#include <pexpert/pexpert.h>
#include <kern/hv_support.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/pmap.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <IOKit/IOBSD.h>
#include <arm64/hv/hv.h>
#include <arm64/hv/hv_vm.h>
#include <arm64/hv/hv_space.h>
#include <arm64/hv/hv_vcpu.h>

LCK_GRP_DECLARE(hv_lck_grp, "hypervisor");
static LCK_MTX_DECLARE(targets_lock, &hv_lck_grp);   /* task->hv_task_target */

int hv_support_available = 0;
int hv_disable = 0;
unsigned int hv_max_address_spaces = 0;
unsigned long long hv_ipa_size_16k = 0;
unsigned long long hv_ipa_size_4k = 0;               /* not supported */

/* What the framework finds in a new block; start values as Apple's. */
#define HCR_REQUEST_AT_START  0x30000100000ULL
#define CPTR_REQUEST_AT_START 0x300000ULL

int
hv_get_support(void)
{
	return hv_support_available;
}

void
hv_support_init(void)
{
#if KERNEL_EL2_SUPPORT
	uint64_t mmfr0 = __builtin_arm_rsr64("ID_AA64MMFR0_EL1");
	bool pages = ((mmfr0 >> 20) & 0xf) != 0;     /* 16 KB */
	int wanted = 1;                              /* hv=0: no guests */

	(void)PE_parse_boot_argn("hv", &wanted, sizeof(wanted));

	if (__builtin_arm_rsr64("CurrentEL") == PSR64_MODE_EL2 && wanted && pages && (mmfr0 & 0xf) >= 1) {
		hv_space_startup();
		hv_support_available = 1;
		hv_max_address_spaces = 255;         /* VMIDs, without the Mac's own */
		hv_ipa_size_16k = 1ULL << HV_IPA_BITS;
	}
#endif
	printf("hypervisor: %s\n", hv_support_available ? "available" : "not available");
}

#pragma mark machines

/* The machine of this process, held until hv_vm_release(). */
static hv_vm_t *
current_vm(void)
{
	lck_mtx_lock(&targets_lock);
	hv_vm_t *vm = current_task()->hv_task_target;
	if (vm != NULL) {
		os_ref_retain(&vm->references);
	}
	lck_mtx_unlock(&targets_lock);
	return vm;
}

void
hv_vm_release(hv_vm_t *vm)
{
	if (os_ref_release(&vm->references) == 0) {
		hv_space_destroy(vm);
		lck_mtx_free(vm->mtx, &hv_lck_grp);
		kfree_type(hv_vm_t, vm);
	}
}

static hv_return_t
vm_create(uint64_t arg)
{
	hv_vm_create_t args;

	if (hv_disable || !IOCurrentTaskHasEntitlement("com.apple.security.hypervisor")) {
		return HV_DENIED;
	}
	if (copyin(arg, &args, sizeof(args))) {
		return HV_BAD_ARGUMENT;
	}
	if (args.isa != _HV_VM_ISA_GENERIC) {
		return HV_DENIED;
	}

	hv_vm_t *vm = kalloc_type(hv_vm_t, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	os_ref_init(&vm->references, NULL);
	vm->isa = args.isa;
	hv_return_t ret = hv_space_create_default(vm, &args);
	if (ret != HV_SUCCESS) {
		kfree_type(hv_vm_t, vm);
		return ret;
	}
	vm->mtx = lck_mtx_alloc_init(&hv_lck_grp, LCK_ATTR_NULL);
	for (uint32_t i = 0; i < HV_VCPU_MAX; i++) {
		vm->vcpu_byid[i].cpu = -1;
	}

	lck_mtx_lock(&targets_lock);
	bool busy = current_task()->hv_task_target != NULL;
	if (!busy) {
		current_task()->hv_task_target = vm;
	}
	lck_mtx_unlock(&targets_lock);
	if (busy) {
		hv_vm_release(vm);
		return HV_BUSY;
	}
	return HV_SUCCESS;
}

static hv_return_t
vm_destroy(void)
{
	hv_return_t ret = HV_NO_DEVICE;

	lck_mtx_lock(&targets_lock);
	hv_vm_t *vm = current_task()->hv_task_target;
	if (vm != NULL) {
		ret = HV_SUCCESS;
		lck_mtx_lock(vm->mtx);
		for (uint32_t i = 0; i < HV_VCPU_MAX; i++) {
			if (vm->vcpu_byid[i].used) {
				ret = HV_BUSY;
			}
		}
		lck_mtx_unlock(vm->mtx);
		if (ret == HV_SUCCESS) {
			current_task()->hv_task_target = NULL;
		}
	}
	lck_mtx_unlock(&targets_lock);
	if (ret == HV_SUCCESS) {
		hv_vm_release(vm);
	}
	return ret;
}

/* The last reference to the task is gone. Its threads are, too, but maybe their processors are not freed yet. */
void
hv_callback_task_destroy(void *target)
{
	hv_vm_release(target);
}

static hv_return_t
memory_call(uint64_t arg, hv_return_t (*function)(hv_vm_t *, const hv_vm_map_item_t *))
{
	hv_vm_map_item_t item;
	hv_vm_t *vm = current_vm();

	if (vm == NULL) {
		return HV_NO_DEVICE;
	}
	hv_return_t ret = copyin(arg, &item, sizeof(item)) ? HV_BAD_ARGUMENT : function(vm, &item);
	hv_vm_release(vm);
	return ret;
}

#pragma mark virtual processors

static const hv_layout_t *
hv_layout(void)
{
	static const hv_layout_t of_26 = HV_LAYOUT_OF_26, of_27 = HV_LAYOUT_OF_27;

	return macos27 ? &of_27 : &of_26;
}

hv_vcpu_t *
hv_get_vcpu(void)
{
	return current_thread()->hv_thread_target;
}

void
hv_set_vcpu(hv_vcpu_t *vcpu)
{
	current_thread()->hv_thread_target = vcpu;
}

static void
vcpu_free(hv_vcpu_t *vcpu)
{
	hv_vm_t *vm = vcpu->vm;

	if (vcpu->kif != NULL) {
		kmem_free(kernel_map, (vm_offset_t)vcpu->kif, sizeof(arm_guest_context_t));
	}
	lck_mtx_lock(vm->mtx);
	vm->vcpu_byid[vcpu->id].used = false;
	os_atomic_store(&vm->vcpu_byid[vcpu->id].notified, false, relaxed);
	lck_mtx_unlock(vm->mtx);
	kfree_type(hv_vcpu_t, vcpu);
	hv_vm_release(vm);
}

/* The block, in the kernel's map and in the program's: one page that the program writes and one that it only reads. */
static hv_return_t
context_create(hv_vcpu_t *vcpu)
{
	vm_offset_t address = 0;
	kern_return_t kr = kmem_alloc(kernel_map, &address, sizeof(arm_guest_context_t),
	    KMA_ZERO | KMA_DATA_SHARED, VM_KERN_MEMORY_HV);
	if (kr != KERN_SUCCESS) {
		return HV_NO_RESOURCES;
	}
	vcpu->kif = (arm_guest_context_t *)address;

	arm_guest_context_t *context = vcpu->kif;
	const hv_layout_t *layout = hv_layout();
	vcpu->asked = (arm_guest_controls_t *)(address + layout->controls);
	vcpu->debug_registers = (hv_debug_pair_t *)(address + layout->debug);
	vcpu->changed = (uint64_t *)(address + layout->changed);
	vcpu->time_in_guest = (uint64_t *)(address + layout->time_in_guest);
	context->ro.version = layout->version;
	*(uint64_t *)(context->ro.page + layout->valid) = ~0ULL; /* everything is saved at each exit */
	vcpu->asked->hcr_el2 = HCR_REQUEST_AT_START;
	vcpu->asked->cptr_el2 = CPTR_REQUEST_AT_START;
	vcpu->asked->vpidr_el2 = __builtin_arm_rsr64("MIDR_EL1");

	mach_vm_offset_ut user = 0;
	vm_prot_ut current = VM_PROT_DEFAULT, maximum = VM_PROT_DEFAULT;
	kr = mach_vm_remap_new_kernel(current_map(), &user, sizeof(arm_guest_context_t), 0,
	    VM_MAP_KERNEL_FLAGS_ANYWHERE(), kernel_map, address, FALSE, &current, &maximum, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		return HV_NO_RESOURCES;
	}
	vcpu->user_address = user;
	mach_vm_address_t second = vcpu->user_address + offsetof(arm_guest_context_t, ro);
	if (mach_vm_protect(current_map(), second, sizeof(arm_guest_ro_context_t), TRUE, VM_PROT_READ) != KERN_SUCCESS) {
		(void)mach_vm_deallocate(current_map(), vcpu->user_address, sizeof(arm_guest_context_t));
		return HV_ERROR;
	}
	return HV_SUCCESS;
}

static hv_return_t
vcpu_create(uint64_t arg)
{
	hv_vcpu_create_t args;

	if (copyin(arg, &args, sizeof(args)) || args.id >= HV_VCPU_MAX) {
		return HV_BAD_ARGUMENT;
	}
	hv_vm_t *vm = current_vm();
	if (vm == NULL) {
		return HV_NO_DEVICE;
	}
	bool busy = hv_get_vcpu() != NULL;
	if (!busy) {
		lck_mtx_lock(vm->mtx);
		busy = vm->vcpu_byid[args.id].used;
		vm->vcpu_byid[args.id].used = true;
		lck_mtx_unlock(vm->mtx);
	}
	if (busy) {
		hv_vm_release(vm);
		return HV_BUSY;
	}

	/* From here on vcpu_free() gives back the number and the machine. */
	hv_vcpu_t *vcpu = kalloc_type(hv_vcpu_t, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	assert(((uintptr_t)&vcpu->host_context & 15) == 0);
	vcpu->vm = vm;
	vcpu->id = args.id;
	hv_return_t ret = context_create(vcpu);
	if (ret == HV_SUCCESS) {
		args.context = vcpu->user_address;
		if (copyout(&args, arg, sizeof(args))) {
			(void)mach_vm_deallocate(current_map(), vcpu->user_address, sizeof(arm_guest_context_t));
			ret = HV_BAD_ARGUMENT;
		}
	}
	if (ret != HV_SUCCESS) {
		vcpu_free(vcpu);
		return ret;
	}
	hv_set_vcpu(vcpu);
	return HV_SUCCESS;
}

static hv_return_t
vcpu_destroy(void)
{
	hv_vcpu_t *vcpu = hv_get_vcpu();

	if (vcpu == NULL) {
		return HV_NO_DEVICE;
	}
	hv_set_vcpu(NULL);
	(void)mach_vm_deallocate(current_map(), vcpu->user_address, sizeof(arm_guest_context_t));
	vcpu_free(vcpu);
	return HV_SUCCESS;
}

/* The thread has ended without a call. The program's mapping of the block stays, and with it the memory. */
void
hv_callback_thread_destroy(void *target)
{
	vcpu_free(target);
}

/*
 * The flag first, then the question where the processor runs; hv_trap_vcpu_run() says where it runs first and then looks
 * at the flag. So one of the two always sees the other.
 */
static hv_return_t
vcpus_stop(uint64_t mask)
{
	hv_vm_t *vm = current_vm();

	if (vm == NULL) {
		return HV_NO_DEVICE;
	}
	for (uint32_t i = 0; i < HV_VCPU_MAX; i++) {
		if (!(mask & (1ULL << i)) || !vm->vcpu_byid[i].used) {
			continue;
		}
		os_atomic_store(&vm->vcpu_byid[i].notified, true, seq_cst);
		int cpu = os_atomic_load(&vm->vcpu_byid[i].cpu, seq_cst);
		if (cpu >= 0) {
			cause_ast_check(cpu_to_processor(cpu));
		}
	}
	hv_vm_release(vm);
	return HV_SUCCESS;
}

#pragma mark description of the machine

static void
read_cache_sizes(hv_capabilities_t *caps)
{
	caps->clidr_el1 = __builtin_arm_rsr64("CLIDR_EL1");
	disable_preemption();
	uint64_t before = __builtin_arm_rsr64("CSSELR_EL1");
	for (uint64_t level = 0; level < 7; level++) {
		uint64_t type = (caps->clidr_el1 >> (3 * level)) & 7;
		if (type & 1) {                      /* instructions apart */
			__builtin_arm_wsr64("CSSELR_EL1", (level << 1) | 1);
			__builtin_arm_isb(ISB_SY);
			caps->ccsidr_instruction[level] = __builtin_arm_rsr64("CCSIDR_EL1");
		}
		if (type & 6) {
			__builtin_arm_wsr64("CSSELR_EL1", level << 1);
			__builtin_arm_isb(ISB_SY);
			caps->ccsidr_data[level] = __builtin_arm_rsr64("CCSIDR_EL1");
		}
	}
	__builtin_arm_wsr64("CSSELR_EL1", before);
	enable_preemption();
}

static hv_return_t
capabilities(uint64_t arg)
{
	union {
		hv_capabilities_t caps;
		uint8_t           bytes[512];
	} answer;
#define caps answer.caps

	bzero(&answer, sizeof(answer));
	/* control_bits stay 0: no guests with EL2. */
	caps.ctr_el0 = __builtin_arm_rsr64("CTR_EL0");
	caps.dczid_el0 = __builtin_arm_rsr64("DCZID_EL0") & ~(1ULL << 4);
	read_cache_sizes(&caps);
	caps.id_aa64[0] = __builtin_arm_rsr64("ID_AA64DFR0_EL1");
	caps.id_aa64[1] = __builtin_arm_rsr64("ID_AA64DFR1_EL1");
	caps.id_aa64[2] = __builtin_arm_rsr64("ID_AA64ISAR0_EL1");
	caps.id_aa64[3] = __builtin_arm_rsr64("ID_AA64ISAR1_EL1");
	caps.id_aa64[4] = __builtin_arm_rsr64("ID_AA64MMFR0_EL1");
	caps.id_aa64[5] = __builtin_arm_rsr64("ID_AA64MMFR1_EL1");
	caps.id_aa64[6] = __builtin_arm_rsr64("ID_AA64MMFR2_EL1");
	/* EL0 and EL1 with 64 bits only: the framework tells the guest nothing about its 32-bit features. */
	caps.id_aa64[7] = (__builtin_arm_rsr64("ID_AA64PFR0_EL1") & ~0xffULL) | 0x11;
	caps.id_aa64[8] = __builtin_arm_rsr64("ID_AA64PFR1_EL1");
	caps.max_ipa_bits_4k = HV_IPA_BITS;          /* no 4 KB tables, but the framework takes the smaller one of the two */
	caps.max_ipa_bits_16k = HV_IPA_BITS;
#undef caps
	assert(hv_layout()->capabilities <= sizeof(answer));
	return copyout(&answer, arg, hv_layout()->capabilities) ? HV_BAD_ARGUMENT : HV_SUCCESS;
}

#pragma mark the entry

hv_return_t
hv_trap(uint64_t call, uint64_t arg)
{
	if (!hv_support_available) {
		return HV_UNSUPPORTED;
	}
#if DEVELOPMENT || DEBUG
	if (hv_trail > 0) {
		uint64_t w[8] = { 0 };
		bool there = call < 7 && call != 0 && arg != 0 && copyin(arg, w, sizeof(w)) == 0;
		printf("hv: call %llu 0x%llx%s 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n", call, arg, there ? ":" : "", w[0],
		    w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	}
#endif
	switch (call) {
	case TRAP_HV_CAPABILITIES:
		return capabilities(arg);
	case TRAP_HV_VM_CREATE:
		return vm_create(arg);
	case TRAP_HV_VM_DESTROY:
		return vm_destroy();
	case TRAP_HV_VM_MAP:
		return memory_call(arg, hv_space_map);
	case TRAP_HV_VM_UNMAP:
		return memory_call(arg, hv_space_unmap);
	case TRAP_HV_VM_PROTECT:
		return memory_call(arg, hv_space_protect);
	case TRAP_HV_VCPU_CREATE:
		return vcpu_create(arg);
	case TRAP_HV_VCPU_DESTROY:
		return vcpu_destroy();
	case TRAP_HV_VCPU_SYNC:                      /* nothing is ever left in the processor */
		return hv_get_vcpu() != NULL ? HV_SUCCESS : HV_NO_DEVICE;
	case TRAP_HV_VCPU_RUN:
		return hv_trap_vcpu_run(arg);
	case TRAP_HV_VCPU_RUN_CANCEL:
		return vcpus_stop(arg);
	default:
		return call < TRAP_HV_COUNT ? HV_UNSUPPORTED : HV_ERROR;
	}
}
