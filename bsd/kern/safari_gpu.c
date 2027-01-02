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
 * The GPU's plug-in for web pages in Safari. safarigpu=0 in the boot arguments switches it off.
 *
 * A process of WebKit's, com.apple.WebKit.GPU, draws web pages. Its sandbox lets it open the GPU's driver, but it may load
 * programs only from folders of the system volume, and the plug-in is in /Library/GPUBundles. So the kernel shows this one
 * bundle's Contents a second time, read-only, by nullfs, in a folder of the system volume that is empty. Nothing on that volume changes.
 *
 * Metal takes a plug-in only from a folder on a volume that SIP protects, and what nullfs shows has no volume. So this one
 * process hears the name of another bundle: a folder inside the plug-in's own resources, Safari.bundle, whose Contents is a
 * link to the Contents of what is shown. Metal is asked about the one, and the sandbox about the other. Every other program
 * hears the name that it always did.
 *
 * It is a mount of the kernel's own: Sandbox is not asked about it. So the kernel looks first:
 * - SIP protects files, and no boot argument switches the check of signatures off.
 * - Every file is root's and has the flag SF_RESTRICTED: nobody without Apple's entitlement can change it afterwards.
 * - The signature of the plug-in's program is in a trust cache. It has the checksum of CodeResources, and that has the
 *   checksum of every other file, which are all counted here. Programs among them are left to the process that loads them: it
 *   has library validation, and takes only what Apple has signed or what is in a trust cache, page by page.
 * - The link leads to where it has to. It is in CodeResources, too.
 * A file that is not in CodeResources is not noticed.
 *
 * If this process crashes three times within an hour, it no longer hears the name, and web pages are drawn by the processor.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2712)
#include <stdbool.h>
#include <kern/cs_blobs.h>
#include <kern/gpu_page.h>
#include <kern/safari_gpu.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <libkern/crypto/sha2.h>
#include <mach/thread_act.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <sys/code_signing.h>
#include <sys/codesign.h>
#include <sys/csr.h>
#include <sys/mount_internal.h>
#include <sys/proc_internal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/trust_caches.h>
#include <sys/ubc.h>
#include <sys/uio_internal.h>
#include <sys/vnode_internal.h>
#include <sys/wait.h>
#include <miscfs/nullfs/nullfs.h>

#define DATA            "/System/Volumes/Data"
#define BUNDLES         DATA "/Library/GPUBundles/"
#define MOST            (64 * 1024 * 1024)      /* of one file */
#define PIECE           (256 * 1024)
#define CRASHES         3                       /* so many ... */
#define WITHIN          (60 * 60 * NSEC_PER_SEC) /* ... in an hour */
#define LONGEST         (120 * 1000)            /* ms until the driver has to name the plug-in */
#define COUNT(array)    (sizeof(array) / sizeof((array)[0]))

/* Empty, in a bundle of Apple's for virtual machines, which a Pi never loads. The link names it. */
#define PLACE           "/System/Library/Extensions/AppleParavirtGPUMetalIOGPUFamily.bundle/Contents/Resources"
#define LINK            "Resources/Safari.bundle/Contents"

void IOSleep(unsigned int);             /* IOLib.h */

static TUNABLE(bool, safarigpu, "safarigpu", true);
bool safari_gpu_waits;
int safari_gpu;
SYSCTL_INT(_kern, OID_AUTO, safari_gpu, CTLFLAG_RD | CTLFLAG_LOCKED, &safari_gpu, 0, "the GPU's plug-in is shown to Safari");

static char usual[64], shown[160];              /* the plug-in's two names */
static _Atomic uint64_t told[8];                /* the processes that have heard the second */
static _Atomic uint32_t next_told, crashes;
static _Atomic uint64_t crashed_at[CRASHES];

__startup_func
static void
safari_gpu_init(void)
{
	safari_gpu_waits = safarigpu;
}
STARTUP(TUNABLES, STARTUP_RANK_LAST, safari_gpu_init);

static int
look(vnode_t vp, bool on_root, enum vtype type, uint64_t *size)
{
	const struct vfsstatfs *volume = vfs_statfs(vnode_mount(vp));
	struct vnode_attr va;

	if (on_root ? vnode_mount(vp) != vnode_mount(rootvnode) : strcmp(volume->f_mntonname, DATA) != 0) {
		return EXDEV;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_flags);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_mode);
	VATTR_WANTED(&va, va_data_size);
	const int error = vnode_getattr(vp, &va, vfs_context_kernel());
	if (error != 0) {
		return error;
	}
	if (vnode_vtype(vp) != type || !VATTR_IS_SUPPORTED(&va, va_flags) || (va.va_flags & SF_RESTRICTED) == 0 || va.va_uid != 0 ||
	    (va.va_mode & (S_IWGRP | S_IWOTH)) != 0) {
		return EPERM;
	}
	if (size != NULL) {
		*size = va.va_data_size;
	}
	return 0;
}

static int
read_at(vnode_t vp, void *buffer, size_t length, uint64_t at)
{
	vfs_context_t ctx = vfs_context_kernel();

	return vn_rdwr(UIO_READ, vp, buffer, (int)length, at, UIO_SYSSPACE, IO_NODELOCKED | IO_UNIT, vfs_context_ucred(ctx), NULL,
	           vfs_context_proc(ctx));
}

/* A file below `contents`, protected. With `text` all of it is returned, with a 0 behind it, to be freed with *size + 1. */
static int
sum_of(vnode_t contents, const char *path, uint8_t *buffer, uint8_t sum[SHA256_DIGEST_LENGTH], char **text, uint64_t *size)
{
	SHA256_CTX context;
	uint64_t length = 0;
	char *all = NULL;
	vnode_t vp;
	int error = vnode_lookupat(path, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, vfs_context_kernel(), contents);

	if (error != 0) {
		return error;
	}
	error = look(vp, false, VREG, &length);
	if (error == 0 && length > MOST) {
		error = EFBIG;
	}
	if (error == 0 && text != NULL && (all = kalloc_data(length + 1, Z_WAITOK | Z_ZERO)) == NULL) {
		error = ENOMEM;
	}
	SHA256_Init(&context);
	for (uint64_t at = 0; error == 0 && at < length; at += PIECE) {
		const size_t piece = (size_t)MIN(PIECE, length - at);

		error = read_at(vp, buffer, piece, at);
		if (error == 0) {
			SHA256_Update(&context, buffer, piece);
			if (all != NULL) {
				memcpy(all + at, buffer, piece);
			}
		}
	}
	SHA256_Final(sum, &context);
	vnode_put(vp);
	if (error != 0) {
		kfree_data(all, length + 1);
	} else if (text != NULL) {
		*text = all;
		*size = length;
	}
	return error;
}

/* One architecture of the program, from `start` on: its code directory is in a trust cache. `sums`: of Info.plist and CodeResources */
static int
listed_part(vnode_t vp, uint64_t start, uint64_t length, uint8_t *buffer, uint8_t sums[2][SHA256_DIGEST_LENGTH])
{
	static const uint32_t slots[2] = { CSSLOT_INFOSLOT, CSSLOT_RESOURCEDIR };
	struct linkedit_data_command where = { 0 };
	struct mach_header_64 header;
	uint8_t hash[SHA256_DIGEST_LENGTH];
	TrustCacheQueryToken_t token;
	SHA256_CTX context;

	if (length < PIECE || read_at(vp, buffer, PIECE, start) != 0) {
		return EIO;
	}
	memcpy(&header, buffer, sizeof(header));
	if (header.magic != MH_MAGIC_64 || header.sizeofcmds > PIECE - sizeof(header)) {
		return ENOEXEC;
	}
	for (size_t at = sizeof(header), n = 0; n < header.ncmds; n++) {
		struct load_command command;

		if (at + sizeof(command) > sizeof(header) + header.sizeofcmds) {
			return ENOEXEC;
		}
		memcpy(&command, buffer + at, sizeof(command));
		if (command.cmdsize < sizeof(command) || command.cmdsize > sizeof(header) + header.sizeofcmds - at) {
			return ENOEXEC;
		}
		if (command.cmd == LC_CODE_SIGNATURE && command.cmdsize == sizeof(where)) {
			memcpy(&where, buffer + at, sizeof(where));
		}
		at += command.cmdsize;
	}
	if (where.datasize < sizeof(CS_SuperBlob) + sizeof(CS_CodeDirectory) || where.dataoff > length || where.datasize > length - where.dataoff) {
		return ENOEXEC;
	}
	/* the code directory is near the beginning, and a small one: 32 bytes for each 16 KB of program */
	const uint32_t size = MIN(where.datasize, PIECE);
	if (read_at(vp, buffer, size, start + where.dataoff) != 0) {
		return EIO;
	}
	const CS_SuperBlob *all = (const CS_SuperBlob *)buffer;
	const uint32_t count = ntohl(all->count);
	if (ntohl(all->magic) != CSMAGIC_EMBEDDED_SIGNATURE || count > (size - sizeof(*all)) / sizeof(all->index[0])) {
		return ENOEXEC;
	}
	for (uint32_t n = 0; n < count; n++) {
		const uint32_t at = ntohl(all->index[n].offset);

		if (ntohl(all->index[n].type) != CSSLOT_CODEDIRECTORY) {
			continue;
		}
		if (at > size - sizeof(CS_CodeDirectory)) {
			return ENOEXEC;
		}
		const CS_CodeDirectory *code = (const CS_CodeDirectory *)(buffer + at);
		const uint32_t bytes = ntohl(code->length), hashes = ntohl(code->hashOffset), special = ntohl(code->nSpecialSlots);
		if (ntohl(code->magic) != CSMAGIC_CODEDIRECTORY || bytes < sizeof(*code) || bytes > size - at ||
		    code->hashType != CS_HASHTYPE_SHA256 || code->hashSize != SHA256_DIGEST_LENGTH || special < CSSLOT_RESOURCEDIR ||
		    hashes > bytes || special > hashes / SHA256_DIGEST_LENGTH) {
			return ENOEXEC;
		}
		SHA256_Init(&context);
		SHA256_Update(&context, code, bytes);
		SHA256_Final(hash, &context);
		if (query_trust_cache(kTCQueryTypeAll, hash, &token) != KERN_SUCCESS) {
			return EAUTH;
		}
		for (int i = 0; i < 2; i++) {
			if (memcmp((const uint8_t *)code + hashes - slots[i] * SHA256_DIGEST_LENGTH, sums[i], SHA256_DIGEST_LENGTH) != 0) {
				return EBADMSG;
			}
		}
		return 0;
	}
	return ENOEXEC;
}

static int
listed(vnode_t contents, const char *path, uint8_t *buffer, uint8_t sums[2][SHA256_DIGEST_LENGTH])
{
	struct fat_arch parts[4];
	struct fat_header fat;
	uint64_t length;
	vnode_t vp;
	int error = vnode_lookupat(path, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, vfs_context_kernel(), contents);

	if (error != 0) {
		return error;
	}
	error = look(vp, false, VREG, &length);
	if (error == 0) {
		error = length < sizeof(fat) + sizeof(parts) ? ENOEXEC : read_at(vp, &fat, sizeof(fat), 0);
	}
	if (error == 0 && ntohl(fat.magic) != FAT_MAGIC) {
		error = listed_part(vp, 0, length, buffer, sums);
	} else if (error == 0) {
		const uint32_t count = ntohl(fat.nfat_arch);

		error = count == 0 || count > COUNT(parts) ? ENOEXEC : read_at(vp, parts, sizeof(parts), sizeof(fat));
		for (uint32_t n = 0; error == 0 && n < count; n++) {
			const uint64_t start = ntohl(parts[n].offset), size = ntohl(parts[n].size);

			error = start > length || size > length - start ? ENOEXEC : listed_part(vp, start, size, buffer, sums);
		}
	}
	vnode_put(vp);
	return error;
}

/* Safari.bundle in the plug-in, and its link */
static int
check_link(vnode_t contents)
{
	char target[sizeof(PLACE "/d/Contents") + 1] = "", folder[] = LINK;
	vfs_context_t ctx = vfs_context_kernel();
	UIO_STACKBUF(buffer, 1);
	uio_t uio = uio_createwithbuffer(1, 0, UIO_SYSSPACE, UIO_READ, buffer, sizeof(buffer));
	vnode_t vp;

	*strrchr(folder, '/') = '\0';
	int error = vnode_lookupat(folder, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx, contents);
	if (error == 0) {
		error = look(vp, false, VDIR, NULL);
		vnode_put(vp);
	}
	if (error == 0 && (error = vnode_lookupat(LINK, VNODE_LOOKUP_NOFOLLOW, &vp, ctx, contents)) == 0) {
		error = look(vp, false, VLNK, NULL);
		if (error == 0) {
			uio_addiov(uio, CAST_USER_ADDR_T(target), sizeof(target) - 1);
			error = VNOP_READLINK(vp, uio, ctx);
		}
		vnode_put(vp);
	}
	return error != 0 ? error : strcmp(target, PLACE "/d/Contents") == 0 ? 0 : EBADMSG;
}

/* 32 bytes in Base64, from `text` on, after white space */
static bool
base64(const char *text, uint8_t sum[SHA256_DIGEST_LENGTH])
{
	uint32_t bits = 0, have = 0, n = 0;

	while (*text == '\n' || *text == '\t' || *text == ' ') {
		text++;
	}
	for (; n < SHA256_DIGEST_LENGTH; text++) {
		const char c = *text;
		uint32_t six;

		if (c >= 'A' && c <= 'Z') {
			six = c - 'A';
		} else if (c >= 'a' && c <= 'z') {
			six = c - 'a' + 26;
		} else if (c >= '0' && c <= '9') {
			six = c - '0' + 52;
		} else if (c == '+' || c == '/') {
			six = c == '+' ? 62 : 63;
		} else {
			return false;
		}
		bits = bits << 6 | six;
		have += 6;
		if (have >= 8) {
			have -= 8;
			sum[n++] = (uint8_t)(bits >> have);
		}
	}
	return *text == '=';
}

/*
 * Every file that CodeResources names, as codesign writes it: below files2, each with two tabs, its path as a key and then a
 * dictionary with its SHA-256 as hash2, or with a cdhash if it is a program. The text's own checksum has been found right.
 */
static int
all_files(vnode_t contents, char *text, uint8_t *buffer, uint32_t *files, const char **wrong)
{
	static const char key[] = "\n\t\t<key>", hash2[] = "<key>hash2</key>", data[] = "<data>";
	char *at = strnstr(text, "\n\t<key>files2</key>", strlen(text)), *end;
	uint8_t wanted[SHA256_DIGEST_LENGTH], sum[SHA256_DIGEST_LENGTH];

	if (at == NULL || (end = strnstr(at, "\n\t</dict>", strlen(at))) == NULL) {
		return EFTYPE;
	}
	*end = '\0';
	while ((at = strnstr(at, key, end - at)) != NULL) {
		char *path = at + sizeof(key) - 1, *stop = strnstr(path, "</key>", end - path), *last, *hash;

		if (stop == NULL || (last = strnstr(stop, "\n\t\t</dict>", end - stop)) == NULL) {
			return EFTYPE;
		}
		*stop = '\0';
		*wrong = path;
		hash = strnstr(stop + 1, hash2, last - stop - 1);
		if (hash != NULL) {
			hash = strnstr(hash, data, last - hash);
			if (hash == NULL || !base64(hash + sizeof(data) - 1, wanted)) {
				return EFTYPE;
			}
			const int error = sum_of(contents, path, buffer, sum, NULL, NULL);
			if (error != 0 || memcmp(sum, wanted, sizeof(sum)) != 0) {
				return error != 0 ? error : EBADMSG;
			}
		} else if (strnstr(stop + 1, "<key>cdhash</key>", last - stop - 1) != NULL) {
			vnode_t vp;
			int error = vnode_lookupat(path, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, vfs_context_kernel(), contents);

			if (error == 0) {
				error = look(vp, false, VREG, NULL);
				vnode_put(vp);
			}
			if (error != 0) {
				return error;
			}
		} else if (strcmp(path, LINK) != 0) {
			return EFTYPE;          /* any other link; check_link() has looked at this one */
		}
		++*files;
		at = last;
	}
	*wrong = NULL;
	return *files != 0 ? 0 : EFTYPE;
}

/* The bundle is in order; `wrong`: what is not, in `text`, which is then to be freed */
static int
check(const char *bundle, const char *plugin, uint32_t *files, char wrong[static 128])
{
	uint8_t sums[2][SHA256_DIGEST_LENGTH], *buffer = kalloc_data(PIECE, Z_WAITOK);
	vfs_context_t ctx = vfs_context_kernel();
	const char *name = NULL;
	char program[96], *text = NULL;
	uint64_t size = 0;
	vnode_t vp, contents;

	strlcpy(wrong, "its folder", 128);
	int error = buffer == NULL ? ENOMEM : vnode_lookup(bundle, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (error == 0) {
		error = look(vp, false, VDIR, NULL);
		if (error == 0 && (error = vnode_lookupat("Contents", VNODE_LOOKUP_NOFOLLOW_ANY, &contents, ctx, vp)) == 0) {
			error = look(contents, false, VDIR, NULL);
			if (error == 0) {
				strlcpy(wrong, "Info.plist", 128);
				error = sum_of(contents, "Info.plist", buffer, sums[0], NULL, NULL);
			}
			if (error == 0) {
				strlcpy(wrong, "CodeResources", 128);
				error = sum_of(contents, "_CodeSignature/CodeResources", buffer, sums[1], &text, &size);
			}
			if (error == 0) {
				strlcpy(wrong, "its signature", 128);
				snprintf(program, sizeof(program), "MacOS/%s", plugin);
				/* a copy may have another name than its program */
				error = listed(contents, program, buffer, sums);
			}
			if (error == 0) {
				strlcpy(wrong, LINK, 128);
				error = check_link(contents);
			}
			if (error == 0) {
				strlcpy(wrong, "CodeResources", 128);
				error = all_files(contents, text, buffer, files, &name);
				if (name != NULL) {
					strlcpy(wrong, name, 128);
				}
			}
			vnode_put(contents);
		}
		vnode_put(vp);
	}
	if (text != NULL) {
		kfree_data(text, size + 1);
	}
	kfree_data(buffer, PIECE);
	return error;
}

static int
show(const char *bundle, const char *plugin)
{
	struct {
		struct null_mount_conf conf;
		char path[MAXPATHLEN];
	} *from = kalloc_data(sizeof(*from), Z_WAITOK | Z_ZERO);
	vnode_t folder;

	if (from == NULL) {
		return ENOMEM;
	}
	snprintf(from->path, sizeof(from->path), "%s/Contents", bundle);
	int error = vnode_lookup(PLACE, VNODE_LOOKUP_NOFOLLOW_ANY, &folder, vfs_context_kernel());
	if (error == 0) {
		error = look(folder, true, VDIR, NULL);
		if (error == 0 && !gpu_folder_is_empty(folder)) {
			error = ENOTEMPTY;
		}
		vnode_put(folder);
	}
	if (error == 0) {
		error = kernel_mount("nullfs", NULLVP, NULLVP, PLACE, from, sizeof(*from), MNT_RDONLY | MNT_NOSUID | MNT_NODEV | MNT_DONTBROWSE, 0,
		    vfs_context_kernel());
	}
	if (error == 0) {
		snprintf(shown, sizeof(shown), "%s.bundle/Contents/Resources/Safari", plugin);
	}
	kfree_data(from, sizeof(*from));
	return error;
}

static void
safari_gpu_thread(__unused void *parameter, __unused wait_result_t result)
{
	char bundle[160], wrong[128];
	uint32_t files = 0, waited = 0;
	uint64_t start, time;
	int answer;

	/* our driver says it when the GPU has started, which can be after WindowServer. Of one that never says it the name is enough. */
	while ((answer = IOGraphicsForWindowServer(usual, sizeof(usual))) != 1 && (answer != -1 || usual[0] == '\0') && waited < LONGEST) {
		IOSleep(250);
		waited += 250;
	}
	if ((answer != 1 && answer != -1) || usual[0] == '\0' || strchr(usual, '/') != NULL) {
		printf("arm64e: Safari is not shown the GPU's plug-in: the GPU's driver names none, %d\n", answer);
		thread_terminate(current_thread());
	}
	start = mach_absolute_time();
	snprintf(bundle, sizeof(bundle), BUNDLES "%s.bundle", usual);
	int error = check(bundle, usual, &files, wrong);
	if (error == 0) {
		strlcpy(wrong, "the system's folder", sizeof(wrong));
		error = show(bundle, usual);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &time);
	if (error == 0) {
		os_atomic_store(&safari_gpu, 1, release);
		printf("arm64e: Safari is shown the GPU's plug-in, %u files are right, %llu ms: %s\n", files, time / NSEC_PER_MSEC, shown);
	} else {
		printf("arm64e: Safari is not shown the GPU's plug-in: error %d, %s\n", error, wrong);
	}
	thread_terminate(current_thread());
}

/* From shared_region_check_np(), which dyld calls in each program. The Data volume is there when WindowServer starts from it. */
void
safari_gpu_begin(void)
{
	static _Atomic bool begun;
	code_signing_config_t config = 0;
	const char *wrong = NULL;
	thread_t thread;

	if (!current_proc_starts_windowserver() || vfs_is_basesystem(vnode_mount(rootvnode))) {
		return;
	}
	if (os_atomic_xchg(&begun, true, relaxed)) {
		return;
	}
	safari_gpu_waits = false;
	code_signing_configuration(NULL, &config);
	if (IOInRecovery()) {
		wrong = "this is Recovery";
	} else if (csr_check(CSR_ALLOW_UNRESTRICTED_FS) == 0) {
		wrong = "System Integrity Protection does not protect files";
	} else if (config & (CS_CONFIG_ALLOW_ANY_SIGNATURE | CS_CONFIG_ENFORCEMENT_DISABLED | CS_CONFIG_GET_OUT_OF_MY_WAY | CS_CONFIG_INTEGRITY_SKIP)) {
		wrong = "the check of signatures is off";
	}
	if (wrong != NULL) {
		printf("arm64e: Safari is not shown the GPU's plug-in: %s\n", wrong);
		return;
	}
	if (kernel_thread_start(safari_gpu_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* For a program that asks for the driver's MetalPluginName: the other name, if it is Safari's process for the GPU, or NULL */
const char *
safari_gpu_name(const char *plugin)
{
	proc_t p = current_proc();
	const char *identity;

	if (os_atomic_load(&safari_gpu, acquire) != 1 || strcmp(plugin, usual) != 0 || !csproc_get_platform_binary(p) ||
	    (identity = cs_identity_get(p)) == NULL || strcmp(identity, "com.apple.WebKit.GPU") != 0) {
		return NULL;
	}
	const uint64_t process = proc_uniqueid(p);
	for (uint32_t n = 0; n < COUNT(told); n++) {
		if (os_atomic_load(&told[n], relaxed) == process) {
			return shown;
		}
	}
	os_atomic_store(&told[os_atomic_inc_orig(&next_told, relaxed) % COUNT(told)], process, relaxed);
	return shown;
}

/* From exit_with_reason(). Who is ended by SIGKILL has not crashed, unless a page of its code was not right. */
void
safari_gpu_exit(proc_t p, int status, bool code_signing)
{
	if (!WIFSIGNALED(status) || WTERMSIG(status) == SIGTERM || (WTERMSIG(status) == SIGKILL && !code_signing)) {
		return;
	}
	for (uint32_t n = 0; n < COUNT(told); n++) {
		if (os_atomic_cmpxchg(&told[n], proc_uniqueid(p), 0, relaxed)) {        /* counted once, also if two threads end it */
			const uint32_t before = os_atomic_inc_orig(&crashes, relaxed);
			const uint64_t now = mach_absolute_time();
			uint64_t since;

			os_atomic_store(&crashed_at[before % CRASHES], now, relaxed);
			absolutetime_to_nanoseconds(now - os_atomic_load(&crashed_at[(before + 1) % CRASHES], relaxed), &since);
			const bool enough = before + 1 >= CRASHES && since < WITHIN;
			if (enough) {
				os_atomic_store(&safari_gpu, 2, release);
			}
			printf("arm64e: Safari's process for the GPU has crashed, signal %d, number %u%s\n", WTERMSIG(status), before + 1,
			    enough ? ": web pages are drawn by the processor until the next start" : "");
			return;
		}
	}
}
#endif
