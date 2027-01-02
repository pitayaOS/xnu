/*
 * Copyright (c) 2005-2006 Apple Computer, Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/* Changed for the Raspberry Pi 5 by Tanuj Ravi Rao, September 2026, and by Alex Garcia, December 2026; see CREDITS.md. */
/*
 * @OSF_COPYRIGHT@
 */
/*
 * @APPLE_FREE_COPYRIGHT@
 */

#include <kern/spl.h>
#include <mach/std_types.h>
#include <types.h>
#include <kern/thread.h>
#include <console/serial_protos.h>
#include <kern/debug.h>
#include <libkern/section_keywords.h>
#if defined(ARM64_BOARD_CONFIG_BCM)
#include <pexpert/arm/protos.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <os/atomic_private.h>
static _Atomic uint64_t serial_keyboard_polls;
static _Atomic bool serial_keyboard_started;
static thread_t serial_keyboard_thread;

#if defined(ARM64_BOARD_CONFIG_BCM2711)
void
serial_keyboard_stats(uint64_t *polls, uint64_t *runtime_us)
{
	time_value_t user, system;
	*polls = os_atomic_load(&serial_keyboard_polls, relaxed);
	*runtime_us = 0;
	if (serial_keyboard_thread != THREAD_NULL) {
		thread_read_times(serial_keyboard_thread, &user, &system, NULL);
		*runtime_us = (uint64_t)system.seconds * 1000000 + system.microseconds;
	}
}
#endif
#endif

extern void cons_cinput(char ch);               /* The BSD routine that gets characters */

#if defined(ARM64_BOARD_CONFIG_BCM)
/*
 * With the boot argument serial_restart=1, typing Ctrl-] three times and then "restart" on the serial port writes the file
 * systems out and restarts the machine, also when nobody can log in.
 */
static const char serial_restart_word[] = "\x1d\x1d\x1d" "restart";

static void
serial_restart(__unused void *argument, __unused wait_result_t result)
{
	extern int sync(void *, void *, int32_t *);
	extern int PEHaltRestart(unsigned int type);            /* IOPlatformExpert.h is for C++ */
	printf("serial: restart asked for; writing the file systems out\n");
	sync(NULL, NULL, NULL);
	delay_for_interval(1500, NSEC_PER_MSEC);
	sync(NULL, NULL, NULL);
	delay_for_interval(1500, NSEC_PER_MSEC);
	printf("serial: restart\n");
	PEHaltRestart(1);                                       /* kPERestartCPU */
	thread_terminate(current_thread());
}

static void
serial_restart_look(char c)
{
	static uint32_t allowed = 2, matched;
	thread_t thread;

	if (allowed == 2) {
		allowed = 0;
		PE_parse_boot_argn("serial_restart", &allowed, sizeof(allowed));
		allowed = allowed == 1;
	}
	if (!allowed) {
		return;
	}
	if (c == serial_restart_word[matched]) {
		matched++;
	} else if (!(c == serial_restart_word[0] && matched == 3)) {    /* a fourth Ctrl-]: still three */
		matched = c == serial_restart_word[0];
	}
	if (matched == sizeof(serial_restart_word) - 1) {
		allowed = matched = 0;                                  /* once */
		if (kernel_thread_start(serial_restart, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
#endif

SECURITY_READ_ONLY_LATE(unsigned int) serialmode;                               /* Serial mode keyboard and console control */

/*
 *  This routine will start a thread that polls the serial port, listening for
 *  characters that have been typed.
 */

void
serial_keyboard_init(void)
{
	kern_return_t   result;
	thread_t                thread;

	if (!(serialmode & SERIALMODE_INPUT)) { /* Leave if we do not want a serial console */
		return;
	}

#if defined(ARM64_BOARD_CONFIG_BCM)
	/* called by kminit(), and again by the normal startup */
	if (!os_atomic_cmpxchg(&serial_keyboard_started, false, true, relaxed)) {
		return;
	}
#endif
	kprintf("Serial keyboard started\n");
	result = kernel_thread_start_priority((thread_continue_t)serial_keyboard_start, NULL, MAXPRI_KERNEL, &thread);
	if (result != KERN_SUCCESS) {
		panic("serial_keyboard_init");
	}

#if defined(ARM64_BOARD_CONFIG_BCM)
	serial_keyboard_thread = thread; /* reference kept for serial_keyboard_stats() */
#else
	thread_deallocate(thread);
#endif
}

void
serial_keyboard_start(void)
{
	/* Go see if there are any characters pending now */
	serial_keyboard_poll();
}

__dead2
void
serial_keyboard_poll(void)
{
	int chr;
	uint64_t next;
#if defined(ARM64_BOARD_CONFIG_BCM)
	os_atomic_inc(&serial_keyboard_polls, relaxed);
#endif

	while (1) {
		chr = _serial_getc(false); /* Get a character if there is one */
		if (chr < 0) { /* The serial buffer is empty */
			break;
		}
#if defined(ARM64_BOARD_CONFIG_BCM)
		serial_restart_look((char)chr);
#endif
		cons_cinput((char)chr); /* Buffer up the character */
	}

#if defined(ARM64_BOARD_CONFIG_BCM)
	clock_interval_to_deadline(console_send_rest() ? 1 : 200, NSEC_PER_MSEC, &next);
	if (serial_rx_wait_prepare(next)) {
		thread_block((thread_continue_t)serial_keyboard_poll);
		__builtin_unreachable();
	}
#endif
	clock_interval_to_deadline(16, 1000000, &next); /* Get time of pop */

	assert_wait_deadline((event_t)serial_keyboard_poll, THREAD_UNINT, next); /* Show we are "waiting" */
	thread_block((thread_continue_t)serial_keyboard_poll); /* Wait for it */
	panic("serial_keyboard_poll: Shouldn't never ever get here...");
}

boolean_t
console_is_serial(void)
{
	return cons_ops_index == SERIAL_CONS_OPS;
}

int
switch_to_video_console(void)
{
	int old_cons_ops = cons_ops_index;
	cons_ops_index = VC_CONS_OPS;
	return old_cons_ops;
}

int
switch_to_serial_console(void)
{
	extern bool serial_console_enabled;
	int old_cons_ops = cons_ops_index;

	if (serial_console_enabled) {
		cons_ops_index = SERIAL_CONS_OPS;
	}

	return old_cons_ops;
}

/* The switch_to_{video,serial,kgdb}_console functions return a cookie that
 *  can be used to restore the console to whatever it was before, in the
 *  same way that splwhatever() and splx() work.  */
void
switch_to_old_console(int old_console)
{
	static boolean_t squawked;
	uint32_t ops = old_console;

	if ((ops >= nconsops) && !squawked) {
		squawked = TRUE;
		printf("switch_to_old_console: unknown ops %d\n", ops);
	} else {
		cons_ops_index = ops;
	}
}

/*
 * kern.consmute: if nonzero, kernel messages go to the log only. log() (osfmk/kern/debug.c) and
 * putchar() (bsd/kern/subr_prf.c) do not pass through here and check cn_mute themselves. From 2 on
 * launchd's writes to /dev/console are dropped, and from 3 on those of all but the process group
 * that has set it, as long as that lives, see is_muted() in bsd/dev/arm/km.c. Panic output is always shown. A change of the root
 * sets it to 0: who has set it may be gone.
 */
int cn_mute;

static void
console_printbuf_write(struct console_printbuf_state * info)
{
	if (!cn_mute || panic_active()) {
		console_write(info->str, info->pos);
	}
}

void
console_printbuf_state_init(struct console_printbuf_state * data, int write_on_newline, int can_block)
{
	if (data == NULL) {
		return;
	}
	bzero(data, sizeof(struct console_printbuf_state));
	if (write_on_newline) {
		data->flags |= CONS_PB_WRITE_NEWLINE;
	}
	if (can_block) {
		data->flags |= CONS_PB_CANBLOCK;
	}
}

void
console_printbuf_putc(int ch, void * arg)
{
	struct console_printbuf_state * info = (struct console_printbuf_state *)arg;
	info->total += 1;
	if (info->pos < (SERIAL_CONS_BUF_SIZE - 1)) {
		info->str[info->pos] = (char)ch;
		info->pos += 1;
	} else {
		/*
		 * when len(line) > SERIAL_CONS_BUF_SIZE, we truncate the message
		 * if boot-arg 'drain_uart_sync=1' is set, then
		 * drain all the buffer right now and append new ch
		 */
		if (serialmode & SERIALMODE_SYNCDRAIN) {
			info->str[info->pos] = '\0';
			console_printbuf_write(info);
			info->pos            = 0;
			info->str[info->pos] = (char)ch;
			info->pos += 1;
		}
	}

	info->str[info->pos] = '\0';
	/* if newline, then try output to console */
	if (ch == '\n' && info->flags & CONS_PB_WRITE_NEWLINE) {
		console_printbuf_write(info);
		info->pos            = 0;
		info->str[info->pos] = '\0';
	}
}

void
console_printbuf_clear(struct console_printbuf_state * info)
{
	if (info->pos != 0) {
		console_printbuf_write(info);
	}
	info->pos = 0;
	info->str[info->pos] = '\0';
	info->total = 0;
}
