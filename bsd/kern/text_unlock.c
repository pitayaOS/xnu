/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, January 2027; see CREDITS.md.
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
 * FileVault's password, asked for in text.
 *
 * With FileVault macOS asks for the password from its BaseSystem, on a page for which a monitor and a keyboard are needed. In a
 * start with a text login (/chosen/text-start) the boot loader can bring a job for launchd along that asks on the console, which
 * may be the serial port: text-unlock-job in /chosen, a property list in XML. The kernel writes it to /Library/LaunchAgents on
 * the temporary volume that macOS has there until the password is given, and launchd takes it from there by itself, beside the
 * page. Nothing of macOS's own is changed. Without the job, or if something is not as expected, the page is all there is.
 *
 * launchd reads that folder some time after WindowServer has started, and macOS has filled /Library before. The job is not
 * checked here: who can change the device tree can change the kernel, too. It goes away with the temporary volume.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2712)

#include <kern/gpu_page.h>
#include <kern/kalloc.h>
#include <kern/text_unlock.h>
#include <sys/fcntl.h>
#include <sys/mount_internal.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/ubc.h>
#include <sys/uio_internal.h>
#include <sys/vnode_internal.h>

#define TEMPORARY       "/System/Volumes/Data"
#define FOLDER          TEMPORARY "/Library/LaunchAgents"
#define JOB             FOLDER "/org.pitayaos.text-unlock.plist"

extern bool csr_text_start;             /* kern_csr.c */
_Atomic bool text_unlock_waits;         /* the temporary volume is there, and WindowServer has not started yet */

/* Only to be read, also after the unlock: whether this start has had the job. */
static int text_unlock;
SYSCTL_INT(_kern, OID_AUTO, text_unlock, CTLFLAG_RD | CTLFLAG_LOCKED, &text_unlock, 0, "launchd has got a job that asks for FileVault's password in text");

/* From mount_common(), for the first volume at /System/Volumes/Data */
void
text_unlock_mounted(mount_t mp)
{
	const struct vfsstatfs *volume = vfs_statfs(mp);
	vnode_t root;

	if (!csr_text_start || strcmp(volume->f_mntonname, TEMPORARY) != 0 || strcmp(volume->f_fstypename, "tmpfs") != 0 ||
	    IOInRecovery() || (root = vfs_rootvnode()) == NULLVP) {
		return;
	}
	text_unlock_waits = vfs_is_basesystem(vnode_mount(root));
	vnode_put(root);
}

static int
write_job(const void *job, size_t length)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t folder, file;
	int error = vnode_lookup(FOLDER, VNODE_LOOKUP_NOFOLLOW, &folder, ctx);

	if (error != 0) {
		return error;
	}
	const struct vfsstatfs *volume = vfs_statfs(vnode_mount(folder));
	const bool is_right = vnode_isdir(folder) && strcmp(volume->f_mntonname, TEMPORARY) == 0 && strcmp(volume->f_fstypename, "tmpfs") == 0;
	vnode_put(folder);
	if (!is_right) {
		return ENOTDIR;
	}
	if ((error = vnode_open(JOB, FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW, 0644, 0, &file, ctx)) != 0) {
		return error;
	}
	error = vn_rdwr(UIO_WRITE, file, __DECONST(caddr_t, job), (int)length, 0, UIO_SYSSPACE, IO_NODELOCKED | IO_UNIT,
	    vfs_context_ucred(ctx), NULL, vfs_context_proc(ctx));
	if (error != 0) {
		(void)vnode_setsize(file, 0, 0, ctx);   /* launchd takes no half job and no empty one */
	}
	const int closed = vnode_close(file, FWRITE, ctx);
	return error != 0 ? error : closed;
}

/* From shared_region_check_np(), which dyld calls in each program before anything else */
void
text_unlock_begin(void)
{
	const char *wrong;
	size_t length;

	if (!current_proc_starts_windowserver() || !atomic_exchange(&text_unlock_waits, false)) {
		return;
	}
	char *job = IOCopyTextUnlockJob(&length, &wrong);
	if (wrong != NULL) {
		printf("text-unlock-job is ignored: %s\n", wrong);
	}
	if (job != NULL) {
		const int error = write_job(job, length);

		kfree_data(job, length);
		if (error == 0) {
			text_unlock = 1;
			printf("a text start: launchd gets a job that asks for FileVault's password on the console\n");
		} else {
			printf("a text start: FileVault's password is asked for on the page alone: %d\n", error);
		}
	}
}

#endif /* ARM64_BOARD_CONFIG_BCM2712 */
