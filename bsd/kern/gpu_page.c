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
 * The GPU's plug-in for FileVault's password page.
 *
 * macOS asks for the password from its BaseSystem, while /Library is still locked, and has a temporary volume in its place. A
 * boot loader can bring the plug-in along in memory. If its SHA-256 is the one in the device tree, the kernel copies it to
 * /Library/GPUBundles on that temporary volume, and removes it when the root changes after the password.
 *
 * With SIP, Metal only loads a plug-in from a folder that has the flag SF_RESTRICTED, and nobody without Apple's entitlement can
 * change what has it. The kernel sets it on each file and folder as soon as it has made it, still empty. So it vouches for these
 * files to SIP. The checksum is all that it knows of them: it comes from the boot loader, as the kernel itself does.
 *
 * In memory, numbers little-endian: struct gpu_page, its files at their offsets, zeros up to a whole page.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2712)
#include <libkern/crypto/sha2.h>
#include <kern/clock.h>
#include <kern/gpu_page.h>
#include <kern/macos27.h>
#include <kern/startup.h>
#include <security/mac_framework.h>
#include <sys/dirent.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/proc_internal.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/ubc.h>
#include <sys/uio_internal.h>
#include <sys/vnode_internal.h>
#include <sys/xattr.h>

int unlink1(vfs_context_t, vnode_t, user_addr_t, enum uio_seg, int);     /* vfs_syscalls.c */

struct gpu_page {
	char            magic[8];               /* GPUPAGE1 */
	uint32_t        count, zero;
	struct gpu_file {
		char            path[176];      /* below /Library/GPUBundles, the first folder is the bundle */
		uint64_t        offset, size;
	} file[];
};

#define MOST_FILES 64
#define PIECE (256 * 1024)

static TUNABLE(bool, gpupage, "gpupage", true);
static LCK_GRP_DECLARE(gpu_page_group, "gpu_page");
static LCK_MTX_DECLARE(gpu_page_lock, &gpu_page_group);
static const struct gpu_page *page;             /* what has been copied */
static uint64_t owner;                          /* the WindowServer for which it was tried */
static int result;
bool gpu_page_in_use;                           /* a page is in memory and macOS's temporary volume there, until the password */


/* Folders and a name of letters, digits and "._-+", the first folder is `bundle` */
static bool
good_path(const struct gpu_file *file, const char *bundle)
{
	const size_t length = strnlen(file->path, sizeof(file->path)), first = strlen(bundle);
	size_t part = 0;

	if (length == sizeof(file->path) || length <= first || strncmp(file->path, bundle, first) != 0 || file->path[first] != '/') {
		return false;
	}
	for (size_t n = 0; n <= length; n++) {
		const char c = file->path[n];

		if (c == '/' || c == '\0') {
			const char *name = &file->path[part];
			const size_t letters = n - part;

			if (letters == 0 || (letters == 1 && name[0] == '.') || (letters == 2 && name[0] == '.' && name[1] == '.')) {
				return false;
			}
			part = n + 1;
		} else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		    c == '.' || c == '_' || c == '-' || c == '+')) {
			return false;
		}
	}
	return true;
}

static bool
good_table(const struct gpu_page *new, size_t length, const char *bundle)
{
	if (length < sizeof(*new) || memcmp(new->magic, "GPUPAGE1", sizeof(new->magic)) != 0 || new->zero != 0 ||
	    new->count == 0 || new->count > MOST_FILES) {
		return false;
	}
	const size_t head = sizeof(*new) + new->count * sizeof(new->file[0]);
	if (length < head) {
		return false;
	}
	for (uint32_t n = 0; n < new->count; n++) {
		const struct gpu_file *file = &new->file[n];

		if (file->size == 0 || file->size > length || file->offset < head || file->offset > length - file->size ||
		    !good_path(file, bundle)) {
			return false;
		}
	}
	return true;
}

/* A folder or file of root's on macOS's temporary volume, with the flag that keeps everybody else from changing it */
static bool
is_protected(vnode_t vp, enum vtype type, uint64_t size)
{
	const struct vfsstatfs *volume = vfs_statfs(vnode_mount(vp));
	struct vnode_attr va;

	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_flags);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_mode);
	VATTR_WANTED(&va, va_data_size);
	return vnode_vtype(vp) == type && strcmp(volume->f_fstypename, "tmpfs") == 0 &&
	       strcmp(volume->f_mntonname, "/System/Volumes/Data") == 0 && vnode_getattr(vp, &va, vfs_context_kernel()) == 0 &&
	       VATTR_IS_SUPPORTED(&va, va_flags) && (va.va_flags & SF_RESTRICTED) != 0 && va.va_uid == 0 &&
	       (va.va_mode & (S_IWGRP | S_IWOTH)) == 0 && (type != VREG || va.va_data_size == size);
}

/* Sets the flag on what has just been made here, if the security policies allow it, as chflags() asks them. */
static int
protect(vnode_t vp, enum vtype type)
{
	vfs_context_t ctx = vfs_context_kernel();
	struct vnode_attr va;
	int error = mac_vnode_check_setflags(ctx, vp, SF_RESTRICTED);

	if (error != 0) {
		printf("arm64e: a policy refuses the flag for the GPU's plug-in: %d\n", error);
		return error;
	}
	VATTR_INIT(&va);
	VATTR_SET(&va, va_flags, SF_RESTRICTED);
	error = vnode_setattr(vp, &va, ctx);
	if (error == 0) {
		mac_vnode_notify_setflags(ctx, vp, SF_RESTRICTED);
		error = is_protected(vp, type, 0) ? 0 : EPERM;
	}
	return error;
}

/* /Library/GPUBundles as macOS makes it: SIP gives plug-ins from there the class of a kernel extension's. */
static int
bundles_folder(vnode_t *folder)
{
	static const char class[] = "KernelExtensionManagement";
	char text[sizeof(class)] = "";
	size_t length = 0;
	UIO_STACKBUF(buffer, 1);
	uio_t uio = uio_createwithbuffer(1, 0, UIO_SYSSPACE, UIO_READ, buffer, sizeof(buffer));
	int error = vnode_lookup("/System/Volumes/Data/Library/GPUBundles", VNODE_LOOKUP_NOFOLLOW_ANY, folder, vfs_context_kernel());

	if (error != 0) {
		return error;
	}
	uio_addiov(uio, CAST_USER_ADDR_T(text), sizeof(text));
	error = vn_getxattr(*folder, "com.apple.rootless", uio, &length, XATTR_NOSECURITY, vfs_context_kernel());
	if (error == 0 && (sizeof(text) - uio_resid(uio) != sizeof(class) - 1 || memcmp(text, class, sizeof(class) - 1) != 0 ||
	    !is_protected(*folder, VDIR, 0))) {
		error = EPERM;
	}
	if (error != 0) {
		vnode_put(*folder);
	}
	return error;
}

/* Nobody has put anything in before it had the flag. */
bool
gpu_folder_is_empty(vnode_t folder)
{
	uint8_t *buffer = kalloc_data(PIECE, Z_WAITOK);
	UIO_STACKBUF(space, 1);
	uio_t uio = uio_createwithbuffer(1, 0, UIO_SYSSPACE, UIO_READ, space, sizeof(space));
	int eof = 0, entries = 0;
	bool empty = false;

	if (buffer == NULL) {
		return false;
	}
	uio_addiov(uio, CAST_USER_ADDR_T(buffer), PIECE);
	if (VNOP_READDIR(folder, uio, 0, &eof, &entries, vfs_context_kernel()) == 0 && eof) {
		const size_t length = PIECE - (size_t)uio_resid(uio);
		size_t at = 0;

		empty = true;
		while (empty && at + offsetof(struct dirent, d_name) < length) {
			const struct dirent *entry = (const struct dirent *)(buffer + at);

			empty = entry->d_reclen != 0 && (entry->d_ino == 0 || strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0);
			at += entry->d_reclen;
		}
	}
	kfree_data(buffer, PIECE);
	return empty;
}

/* With the flag and empty, or not at all */
static int
make_folder(vnode_t parent, const char *name)
{
	struct nameidata *nd = kalloc_type(struct nameidata, Z_WAITOK | Z_NOFAIL);
	vfs_context_t ctx = vfs_context_kernel();
	struct vnode_attr va;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_type, VDIR);
	VATTR_SET(&va, va_mode, 0755);
	VATTR_SET(&va, va_uid, 0);
	VATTR_SET(&va, va_gid, 0);
	NDINIT(nd, CREATE, OP_MKDIR, LOCKPARENT | USEDVP | WILLBEDIR, UIO_SYSSPACE, CAST_USER_ADDR_T(name), ctx);
	nd->ni_dvp = parent;
	int error = namei(nd);
	if (error == 0) {
		vnode_t folder = nd->ni_dvp, vp = nd->ni_vp;

		error = vp != NULLVP ? EEXIST : vn_authorize_mkdir(folder, &nd->ni_cnd, &va, ctx, NULL);
		if (error == 0 && (error = vn_create(folder, &vp, nd, &va, 0, 0, NULL, ctx)) == 0 && ((error = protect(vp, VDIR)) != 0 || (error = gpu_folder_is_empty(vp) ? 0 : EBUSY) != 0)) {
			vn_rmdir(folder, &vp, nd, NULL, ctx);
		}
		nameidone(nd);
		if (vp != NULLVP) {
			vnode_put(vp);
		}
		vnode_put(folder);
	}
	kfree_type(struct nameidata, nd);
	return error;
}

/* The folder that `path` lies in, from the folder of all bundles on, and the name in it. `make`: makes what is not there. */
static int
folder_of(vnode_t bundles, const char *path, bool make, vnode_t *folder, const char **name)
{
	vnode_t at = bundles, next;
	const char *slash;
	int error = vnode_get(at);

	while (error == 0 && (slash = strchr(path, '/')) != NULL) {
		char part[sizeof(page->file[0].path)];

		strlcpy(part, path, MIN(sizeof(part), (size_t)(slash - path) + 1));
		error = vnode_lookupat(part, VNODE_LOOKUP_NOFOLLOW, &next, vfs_context_kernel(), at);
		if (error == ENOENT && make && (error = make_folder(at, part)) == 0) {
			error = vnode_lookupat(part, VNODE_LOOKUP_NOFOLLOW, &next, vfs_context_kernel(), at);
		}
		vnode_put(at);
		if (error == 0 && !is_protected(next, VDIR, 0)) {
			vnode_put(next);
			error = EPERM;
		}
		at = next;
		path = slash + 1;
	}
	*folder = at;
	*name = path;
	return error;
}

static int
copy_file(vnode_t bundles, const struct gpu_file *file, uint8_t *buffer)
{
	const uint8_t *data = (const uint8_t *)page + file->offset;
	struct nameidata *nd = kalloc_type(struct nameidata, Z_WAITOK | Z_NOFAIL);
	vfs_context_t ctx = vfs_context_kernel();
	int fmode = FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW;
	struct vnode_attr va;
	vnode_t folder;
	const char *name;
	int error = folder_of(bundles, file->path, true, &folder, &name);

	if (error == 0) {
		VATTR_INIT(&va);
		VATTR_SET(&va, va_mode, 0755);
		VATTR_SET(&va, va_uid, 0);
		VATTR_SET(&va, va_gid, 0);
		NDINIT(nd, CREATE, OP_OPEN, USEDVP, UIO_SYSSPACE, CAST_USER_ADDR_T(name), ctx);
		nd->ni_dvp = folder;
		error = vn_open_auth(nd, &fmode, &va, NULLVP);
		vnode_put(folder);
	}
	if (error == 0) {
		vnode_t vp = nd->ni_vp;

		error = protect(vp, VREG);
		if (error == 0 && (vp->v_writecount != 1 || ubc_is_mapped_writable(vp))) {
			error = EBUSY;          /* somebody has opened it before it had the flag */
		}
		for (uint64_t at = 0; error == 0 && at < file->size; at += PIECE) {
			error = vn_rdwr(UIO_WRITE, vp, __DECONST(caddr_t, data + at), (int)MIN(PIECE, file->size - at), at, UIO_SYSSPACE,
			    IO_NODELOCKED | IO_UNIT, vfs_context_ucred(ctx), NULL, vfs_context_proc(ctx));
		}
		for (uint64_t at = 0; error == 0 && at < file->size; at += PIECE) {
			const int length = (int)MIN(PIECE, file->size - at);

			error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, length, at, UIO_SYSSPACE,
			    IO_NODELOCKED | IO_UNIT, vfs_context_ucred(ctx), NULL, vfs_context_proc(ctx));
			if (error == 0 && memcmp(buffer, data + at, length) != 0) {
				error = EIO;
			}
		}
		if (error == 0 && !is_protected(vp, VREG, file->size)) {
			error = EPERM;
		}
		const int closed = vnode_close(vp, FWRITE, ctx);
		error = error ? error : closed;
	}
	kfree_type(struct nameidata, nd);
	return error;
}

static int
remove_one(vnode_t bundles, const char *path, bool is_folder)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t folder;
	const char *name;
	int error = folder_of(bundles, path, false, &folder, &name);

	if (error != 0) {
		return error;
	}
	if (is_folder) {
		struct nameidata *nd = kalloc_type(struct nameidata, Z_WAITOK | Z_NOFAIL);

		NDINIT(nd, DELETE, OP_RMDIR, LOCKPARENT | USEDVP, UIO_SYSSPACE, CAST_USER_ADDR_T(name), ctx);
		nd->ni_dvp = folder;
		if ((error = namei(nd)) == 0) {
			vnode_t parent = nd->ni_dvp, vp = nd->ni_vp;

			error = vn_authorize_rmdir(parent, vp, &nd->ni_cnd, ctx, NULL);
			if (error == 0) {
				error = vn_rmdir(parent, &vp, nd, NULL, ctx);
			}
			nameidone(nd);
			vnode_put(vp);
			vnode_put(parent);
		}
		kfree_type(struct nameidata, nd);
	} else {
		error = unlink1(ctx, folder, CAST_USER_ADDR_T(name), UIO_SYSSPACE, 0);
	}
	vnode_put(folder);
	return error;
}

/* Only after the bundle's folder has been made here: everything in it is from the table. */
static void
remove_all(vnode_t bundles, const char *bundle)
{
	vnode_t left;

	for (uint32_t n = page->count; n-- > 0;) {
		char path[sizeof(page->file[0].path)], *slash;

		strlcpy(path, page->file[n].path, sizeof(path));
		remove_one(bundles, path, false);
		while ((slash = strrchr(path, '/')) != NULL) {
			*slash = '\0';
			remove_one(bundles, path, true);        /* fails while something is in it */
		}
	}
	int error = vnode_lookupat(bundle, VNODE_LOOKUP_NOFOLLOW, &left, vfs_context_kernel(), bundles);
	if (error == 0) {
		vnode_put(left);
	}
	printf("arm64e: the copy of the GPU's plug-in is %s\n", error == ENOENT ? "removed" : "NOT removed");
}

/* gpu_page_lock is held. Counted once in each start. */
static bool
sum_is_right(const uint8_t *data, size_t length, const uint8_t wanted[SHA256_DIGEST_LENGTH])
{
	static enum { UNKNOWN, WRONG, RIGHT } answer;
	uint8_t sum[SHA256_DIGEST_LENGTH];

	if (answer == UNKNOWN) {
		SHA256_CTX context;
		SHA256_Init(&context);
		SHA256_Update(&context, data, length);
		SHA256_Final(sum, &context);
		answer = memcmp(sum, wanted, sizeof(sum)) == 0 ? RIGHT : WRONG;
	}
	return answer == RIGHT;
}

bool gpu_page_awaits_mount = true;      /* until a volume is mounted at /System/Volumes/Data */

/*
 * From mount_common(), when the security policies know of the volume.
 *
 * Sandbox decides whether SIP protects files on a volume before it is mounted. In macOS 27 it only looks at what it has noted
 * about it then, and notes that a volume is macOS's Data volume when it has been mounted. So the temporary one never counts as
 * protected, and Metal takes no plug-in from it. Asked once more, Sandbox decides by its own note. This has to be done
 * before mount() returns: on a volume that does not count, every program of root's can set SF_RESTRICTED.
 */
void
gpu_page_mounted(vfs_context_t ctx, mount_t mp)
{
	extern bool mac_mount_label_associate_again(vfs_context_t ctx, struct mount *mp, const char *policy);
	const struct vfsstatfs *volume = vfs_statfs(mp);
	const uint8_t *data;
	size_t length;
	uint8_t wanted[SHA256_DIGEST_LENGTH];
	const char *wrong;
	vnode_t root;

	if (strcmp(volume->f_mntonname, "/System/Volumes/Data") != 0) {
		return;
	}
	gpu_page_awaits_mount = false;
	if (!gpupage || strcmp(volume->f_fstypename, "tmpfs") != 0 || IOInRecovery() || (root = vfs_rootvnode()) == NULLVP) {
		return;
	}
	const bool basesystem = vfs_is_basesystem(vnode_mount(root));
	vnode_put(root);
	if (!basesystem) {
		return;
	}
	lck_mtx_lock(&gpu_page_lock);
	gpu_page_in_use = IOPageInMemory(&data, &length, wanted, &wrong) && sum_is_right(data, length, wanted);
	lck_mtx_unlock(&gpu_page_lock);
	if (gpu_page_in_use && macos27) {
		printf("arm64e: Sandbox %s again about macOS's temporary Data volume\n",
		    mac_mount_label_associate_again(ctx, mp, "Sandbox") ? "is asked" : "cannot be asked");
	}
}

/*
 * With the BaseSystem as root: 1 if `plugin`.bundle is now in /Library/GPUBundles, each file as in memory. 0 if not, and then
 * WindowServer must not try the GPU, whatever lies there: it would end again and again, and nobody could type the password.
 * -1 with any other root, in Recovery, and if the system itself has the bundle. Tried once in each start of macOS: the
 * WindowServer for which it was tried gets the same answer again, any other 0.
 */
int
gpu_page_copy(const char *plugin)
{
	static bool tried;
	vnode_t root = vfs_rootvnode(), bundles;
	const bool basesystem = root != NULLVP && vfs_is_basesystem(vnode_mount(root));
	const uint8_t *data;
	size_t length;
	uint8_t wanted[SHA256_DIGEST_LENGTH];
	char bundle[128];
	const char *wrong = NULL;
	uint64_t bytes = 0, start = mach_absolute_time(), time;
	int error, copied = 0;

	if (root != NULLVP) {
		vnode_put(root);
	}
	if (!basesystem || IOInRecovery()) {
		return -1;
	}
	snprintf(bundle, sizeof(bundle), "/System/Library/Extensions/%s.bundle", plugin);
	if (vnode_lookup(bundle, VNODE_LOOKUP_NOFOLLOW, &root, vfs_context_kernel()) == 0) {
		vnode_put(root);
		return -1;
	}
	lck_mtx_lock(&gpu_page_lock);
	if (tried) {
		copied = owner == proc_uniqueid(current_proc()) ? result : 0;
		goto out;
	}
	if (!IOPageInMemory(&data, &length, wanted, &wrong)) {
		goto out;
	}
	tried = true;
	owner = proc_uniqueid(current_proc());
	if (!gpupage) {
		wrong = "gpupage=0";
		goto out;
	}
	if (!sum_is_right(data, length, wanted)) {
		wrong = "its checksum is not the one in the device tree";
		goto out;
	}
	snprintf(bundle, sizeof(bundle), "%s.bundle", plugin);
	if (!good_table((const struct gpu_page *)data, length, bundle)) {
		wrong = "its table is not right";
		goto out;
	}
	if ((error = bundles_folder(&bundles)) != 0) {
		printf("arm64e: /Library/GPUBundles is not as macOS makes it: %d\n", error);
		wrong = "there is no place for it";
		goto out;
	}
	page = (const struct gpu_page *)data;
	if ((error = make_folder(bundles, bundle)) == 0) {
		uint8_t *buffer = kalloc_data(PIECE, Z_WAITOK);

		error = buffer != NULL ? 0 : ENOMEM;
		for (uint32_t n = 0; error == 0 && n < page->count; n++) {
			error = copy_file(bundles, &page->file[n], buffer);
			bytes += page->file[n].size;
		}
		if (buffer != NULL) {
			kfree_data(buffer, PIECE);
		}
		if (error != 0) {
			remove_all(bundles, bundle);
		}
	}
	vnode_put(bundles);
	if (error == 0) {
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &time);
		printf("arm64e: the GPU's plug-in is copied, its checksum is right: %u files, %llu bytes, %llu ms\n",
		    page->count, bytes, time / NSEC_PER_MSEC);
		copied = result = 1;
	} else {
		printf("arm64e: the GPU's plug-in is not copied: %d\n", error);
		page = NULL;
	}
out:
	lck_mtx_unlock(&gpu_page_lock);
	if (wrong != NULL) {
		printf("PitayaPage is ignored: %s\n", wrong);
	}
	return copied;
}

/*
 * IOGraphicsForWindowServer(), but waits up to 10 s for a driver that is there and does not say yet. With the BaseSystem as
 * root a driver that never does counts as one that says no: WindowServer would wait for Metal and end again and again, and
 * nobody could type the password.
 */
int
gpu_answer(char *plugin, size_t size)
{
	int answer = IOGraphicsForWindowServer(plugin, size);

	for (unsigned n = 0; answer == -1 && n < 100; n++) {
		delay_for_interval(100, NSEC_PER_MSEC);
		answer = IOGraphicsForWindowServer(plugin, size);
	}
	return answer == -1 && vfs_is_basesystem(vnode_mount(rootvnode)) ? 0 : answer;
}

/*
 * From shared_region_check_np(), which dyld calls in each program before anything else. Metal looks for plug-ins once in a
 * process, so the copy has to be there before WindowServer asks for the first time. If the temporary volume or the driver is
 * not there yet, draws_with_gpu() makes the copy.
 */
void
gpu_page_begin(void)
{
	char plugin[64] = "";
	vnode_t bundles;

	if (!current_proc_starts_windowserver()) {
		return;
	}
	const uint64_t process = proc_uniqueid(current_proc());
	const int error = bundles_folder(&bundles);
	if (error != 0) {
		if (vfs_is_basesystem(vnode_mount(rootvnode))) {
			printf("arm64e: WindowServer starts before /Library/GPUBundles is there: %d\n", error);
		}
		return;
	}
	vnode_put(bundles);
	if (owner != 0 && owner != process) {
		if (page != NULL) {
			printf("arm64e: another WindowServer: the GPU's plug-in is hidden from it\n");
			IOHideMetalPlugin(true);
		}
		return;
	}
	if (owner == process) {
		return;
	}
	const int answer = gpu_answer(plugin, sizeof(plugin));
	if (answer != 1) {
		printf("arm64e: WindowServer starts before the GPU's driver has a plug-in: %d\n", answer);
	} else if (gpu_page_copy(plugin) == 0) {
		IOHideMetalPlugin(true);
	}
}

/* From vfs_switch_root(), after the password */
void
gpu_page_end(void)
{
	gpu_page_in_use = false;
	lck_mtx_lock(&gpu_page_lock);
	if (page != NULL) {
		char bundle[sizeof(page->file[0].path)];
		vnode_t bundles;
		const int error = bundles_folder(&bundles);

		strlcpy(bundle, page->file[0].path, strchr(page->file[0].path, '/') - page->file[0].path + 1);
		if (error == 0) {
			remove_all(bundles, bundle);
			vnode_put(bundles);
		} else {
			printf("arm64e: the copy of the GPU's plug-in is NOT removed: %d\n", error);
		}
		page = NULL;
	}
	lck_mtx_unlock(&gpu_page_lock);
	IOHideMetalPlugin(false);
}

/* From mmap(), for a file mapped executable: says once for each WindowServer that Metal has taken the GPU's plug-in. */
void
gpu_plugin_mapped(vnode_t file)
{
	static uint64_t told;
	const uint64_t process = proc_uniqueid(current_proc());
	char path[256], name[64] = "", folder[80];
	int length = sizeof(path);

	if (told == process || !current_proc_starts_windowserver() || vn_getpath(file, path, &length) != 0 ||
	    strnstr(path, ".bundle/", sizeof(path)) == NULL) {
		return;
	}
	IOGraphicsForWindowServer(name, sizeof(name));
	snprintf(folder, sizeof(folder), "/%s.bundle/", name);
	if (name[0] != '\0' && strnstr(path, folder, sizeof(path)) != NULL) {
		told = process;
		printf("arm64e: WindowServer runs the GPU's plug-in: %s\n", path);
	}
}
#endif
