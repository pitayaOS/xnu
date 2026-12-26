/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, December 2026; see CREDITS.md.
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
/*
 * Console debug output, by boot argument:
 * - proclog=1: each exec (pid, name) and exit (status, reason)
 * - taskdump=<s>: every <s> seconds, for each process: state, system call number (x16; negative for
 *   a Mach trap), pc, lr and continuation of up to six threads, and the kernel backtraces of
 *   waiting threads
 * - taskdump_user=1: with taskdump, user backtraces instead of the kernel ones
 */
#include <kern/kern_types.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/arm/thread_status.h>
#include <arm/thread.h>
#include <arm/pmap.h>
#include <vm/pmap.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_shared_region_xnu.h>

TUNABLE(int, bcm2712_proclog, "proclog", 0);
static TUNABLE(int, taskdump_seconds, "taskdump", 0);
extern char *proc_name_address(void *p);
extern int proc_pid(struct proc *);

/* The thread must not be running. */
static void
kernel_stack(thread_t thread)
{
	arm_kernel_saved_state_t *saved = (arm_kernel_saved_state_t *)thread->machine.kstackptr;
	vm_offset_t stack = thread->kernel_stack;

	if (saved == NULL || stack == 0) {
		printf("[k] no stack, continuation %llx\n", (uint64_t)thread->continuation);
		return;
	}
	printf("[k] %llx", (uint64_t)saved->lr);
	uint64_t fp = saved->fp;
	for (int depth = 0; depth < 16 && fp >= stack && fp < stack + kernel_stack_size - 16 && (fp & 7) == 0; depth++) {
		printf(" %llx", ((uint64_t *)fp)[1]);
		fp = ((uint64_t *)fp)[0];
	}
	printf("\n");
}

/* False if the page is not resident or `va` is unaligned. */
static bool
peek_user(pmap_t pmap, uint64_t va, uint64_t *value)
{
	pmap_paddr_t pa = (va & 7) == 0 ? pmap_find_pa(pmap, va) : 0;

	if (pa == 0 || !pmap_valid_address(pa)) {
		return false;
	}
	*value = *(uint64_t *)phystokv(pa);
	return true;
}

static TUNABLE(int, taskdump_user, "taskdump_user", 0);

static void
user_stack(task_t task, thread_t thread)
{
	arm_saved_state_t *state = find_user_regs(thread);

	if (state == NULL || task->map == NULL) {
		return;
	}
	uint64_t fp = get_saved_state_fp(state), next, lr;
	printf("[u] %llx %llx", (uint64_t)get_saved_state_pc(state), (uint64_t)get_saved_state_lr(state));
	for (int depth = 0; depth < 26 && fp != 0; depth++) {
		if (!peek_user(task->map->pmap, fp, &next) || !peek_user(task->map->pmap, fp + 8, &lr)) {
			break;
		}
		printf(" %llx", lr);
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	printf("\n");
}

/* proclog=1, nonzero exit status: Mach-O header address, shared cache slide, user backtrace. */
static TUNABLE(int, bcm2712_frame, "frame", 0);
void bcm2712_exit_stack(int pid, const char *name);
void
bcm2712_exit_stack(int pid, const char *name)
{
	task_t task = current_task();
	vm_shared_region_t region = vm_shared_region_get(task);

	printf("[x] %d %s %llx %x ", pid, name, (uint64_t)task->mach_header_vm_address, region != NULL ? region->sr_slide : 0);
	if (region != NULL) {
		vm_shared_region_deallocate(region);
	}
	user_stack(task, current_thread());
	if (bcm2712_frame > 0) {                             /* frame=<n>: two words <n> bytes below each frame pointer (variadic arguments) */
		arm_saved_state_t *state = find_user_regs(current_thread());
		uint64_t fp = state != NULL ? get_saved_state_fp(state) : 0, a, b;
		for (int i = 0; i < 12 && fp != 0; i++) {
			if (peek_user(task->map->pmap, fp - (uint64_t)bcm2712_frame, &a) && peek_user(task->map->pmap, fp - (uint64_t)bcm2712_frame + 8, &b)) {
				printf("[f] %d %llx %llx\n", i, a, b);
			}
			if (!peek_user(task->map->pmap, fp, &fp)) {
				break;
			}
		}
	}
}

static void
dump_tasks(void)
{
	task_t task;
	thread_t thread;

	int stacks = 0;
	printf("[tasks]\n");
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		struct proc *p = (struct proc *)get_bsdtask_info(task);
		if (task == kernel_task || p == NULL) {
			continue;
		}
		printf("[t] %d %s:", proc_pid(p), proc_name_address(p));
		int shown = 0;
		queue_iterate(&task->threads, thread, thread_t, task_threads) {
			arm_saved_state_t *state = find_user_regs(thread);
			if (state == NULL || shown++ == 6) {
				break;
			}
			printf(" [%s%s %d pc %llx lr %llx w %llx]", thread->state & TH_RUN ? "run" : "", thread->state & TH_WAIT ? "wait" : "",
			    (int)get_saved_state_reg(state, 16), (uint64_t)get_saved_state_pc(state), (uint64_t)get_saved_state_lr(state),
			    (uint64_t)VM_KERNEL_UNSLIDE_OR_PERM(thread->continuation));
		}
		printf("\n");
		if (stacks < 200) {
			queue_iterate(&task->threads, thread, thread_t, task_threads) {
				if (taskdump_user) {
					user_stack(task, thread);
					continue;
				}
				if ((thread->state & (TH_WAIT | TH_RUN)) == TH_WAIT && stacks++ < 200) {
					kernel_stack(thread);
				}
			}
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	printf("[tasks end]\n");
}

static void
dump_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		delay_for_interval((uint32_t)taskdump_seconds * 1000, NSEC_PER_MSEC);
		dump_tasks();
	}
}

__startup_func
static void
bcm2712_debug_start(void)
{
	thread_t thread;
	if (taskdump_seconds > 0 && kernel_thread_start(dump_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP(THREAD_CALL, STARTUP_RANK_LAST, bcm2712_debug_start);
