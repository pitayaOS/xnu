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
 * arm64e user space on a CPU without pointer authentication.
 *
 * Instructions that sign, check or strip a pointer become NOPs; authenticated branches, returns and
 * loads become the plain ones. The hint forms (pacibsp, autibsp, ...) are NOPs on this CPU already.
 * The others trap as undefined on first use and are replaced in the physical page.
 *
 * For a file's page the process first gets its own copy. The file's page itself is changed in the
 * shared cache, in dyld with a64e_dyld=1, and in a process with code signing enforced, which cannot
 * run from a copy. It is not marked modified and never reaches the disk. After it has been dropped
 * and read back, the instructions trap again.
 *
 * A page is written only under the locks of its map entry and its object. It must be the process's
 * own memory or the shared cache's (by the entry, not the address); with code signing enforced also
 * a privately mapped file's. Otherwise (file mapped shared, no memory for a copy, busy page) the
 * instruction is emulated.
 *
 * In user space only words that have trapped are replaced, and in the shared cache only in sections
 * of instructions, see in_code(). The code sections of kexts are scanned whole at boot by
 * arm64e_compat_kexts().
 */
#define HAS_ADD_SAVED_STATE_PC 1        /* add_saved_state_pc() in release kernels */
#include <arm64/arm64e_compat.h>
#include <arm64/proc_reg.h>
#include <arm/caches_internal.h>
#include <arm/machine_routines.h>
#include <arm/pmap.h>
#include <kern/cpu_data.h>
#include <kern/macos27.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <mach/arm/thread_status.h>
#include <mach-o/loader.h>
#include <os/atomic_private.h>
#include <mach/memory_object_control.h>
#include <vm/memory_object_internal.h>
#include <vm/vm_protos_internal.h>
#include <vm/pmap.h>
#include <vm/vm_fault_internal.h>
#include <vm/vm_fault_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_shared_region_internal.h>
#include <vm/vm_shared_region_xnu.h>
#include <kern/task.h>

#define NOP     0xD503201Fu

extern uint32_t bcm2712_ssbs;                   /* PSR64_SSBS_64 or 0: machine_routines_bcm2712.c */
uint64_t arm64e_replaced, arm64e_emulated;       /* machdep.arm64e_*, bsd/dev/arm64/sysctl.c */
uint64_t arm64e_in_rows;                         /* emulated in the trap of an earlier one: next_in_row() */

/* ldraa/ldrab: the byte offset, -4096 to 4088. */
static int
ldra_offset(uint32_t i)
{
	int imm = (int)(((i >> 22 & 1) << 9) | (i >> 12 & 0x1FF));
	return ((imm & 0x200) ? imm - 0x400 : imm) * 8;
}

static bool
is_ldra(uint32_t i)
{
	return (i & 0xFF200400) == 0xF8200400;
}

/* Replacement for `i`, or 0. */
static uint32_t
replacement(uint32_t i)
{
	if (i == 0xD65F0BFF || i == 0xD65F0FFF) {               /* retaa, retab */
		return 0xD65F03C0;
	}
	switch (i & 0xFEFFF800) {
	case 0xD61F0800:                                        /* braa, brab, braaz, brabz */
		return 0xD61F0000 | (i & 0x3E0);
	case 0xD63F0800:                                        /* blraa, blrab, blraaz, blrabz */
		return 0xD63F0000 | (i & 0x3E0);
	}
	if ((i & 0xFFFF0000) == 0xDAC10000 && (i >> 10 & 0x3F) <= 17) {
		return NOP;                                     /* pac*, aut*, xpaci, xpacd */
	}
	if ((i & 0xFFE0FC00) == 0x9AC03000) {                   /* pacga: 0 */
		return 0xD2800000 | (i & 0x1F);
	}
	if (is_ldra(i)) {
		int offset = ldra_offset(i);
		uint32_t regs = i & 0x3FF, imm9 = ((uint32_t)offset & 0x1FF) << 12;
		if (i & 0x800) {                                /* with write-back */
			return (offset >= -256 && offset < 256) ? 0xF8400C00 | imm9 | regs : 0;
		}
		if (offset >= 0) {
			return 0xF9400000 | (uint32_t)(offset / 8) << 10 | regs;
		}
		return offset >= -256 ? 0xF8400000 | imm9 | regs : 0;
	}
	if ((i & 0xFFFFFFE0) == 0xD53B42A0) {                   /* mrs dit: 0 */
		return 0xD2800000 | (i & 0x1F);
	}
	if ((i & 0xFFFFFFE0) == 0xD51B42A0 || (i & 0xFFFFF0FF) == 0xD503405F) {
		return NOP;                                     /* msr dit */
	}
	if (i == 0xD50330FF) {                                  /* sb: isb */
		return 0xD5033FDF;
	}
	return 0;
}

uint64_t arm64e_first_pages;                    /* hash checks avoided by arm64e_compat_checked() */

/*
 * A page changed here fails the loader's hash check at exec. True if that check is not needed: the
 * page has been validated against the code signature since it was read or last written, was never
 * mapped writable, and begins with `commands`. The fault path applies the same test.
 */
bool
arm64e_compat_checked(memory_object_control_t file, uint64_t at, const void *commands, size_t bytes)
{
	vm_object_t object = memory_object_control_to_vm_object(file);
	bool right = false;

	if (object == VM_OBJECT_NULL || (at & PAGE_MASK) != 0 || bytes == 0 || bytes > PAGE_SIZE) {
		return false;
	}
	vm_object_lock_shared(object);
	vm_page_t m = vm_page_lookup(object, at - object->paging_offset);
	if (m == VM_PAGE_NULL || object->internal || !object->alive || object->terminating || !object->code_signed ||
	    m->vmp_busy || m->vmp_unusual || vm_page_is_fictitious(m) || m->vmp_wpmapped ||
	    m->vmp_cs_validated != VMP_CS_ALL_TRUE || m->vmp_cs_tainted != VMP_CS_ALL_FALSE) {
		goto out;
	}
	right = memcmp(commands, (const void *)phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m))), bytes) == 0;
out:
	vm_object_unlock(object);
	if (right) {
		os_atomic_inc(&arm64e_first_pages, relaxed);
	}
	return right;
}

uint64_t arm64e_kext_replaced, arm64e_kext_left;

/*
 * Emulates EOR3, which the Cortex-A76 lacks, in kexts of the boot kernel collection, such as Apple's
 * FairPlayIOKit. arm64e_compat_kexts() records their code sections that contain one. Every other
 * undefined instruction in the kernel, EOR3 in kexts loaded later included, still panics, and with
 * a64e_kext_eor3=0 these do too.
 *
 * Works on q0 to q31 in the trap's own frame (SPILL_REGISTERS), from which they are restored. Takes
 * no lock, never sleeps, runs at any interrupt level.
 */
static TUNABLE(bool, a64e_kext_eor3, "a64e_kext_eor3", true);
uint64_t arm64e_kext_eor3;                      /* machdep.arm64e_kext_eor3 */
#define IS_EOR3(i) (((i) & 0xFFE08000u) == 0xCE000000u)
#define KEXT_CODES 32
struct kext_code { uintptr_t start, end; };     /* code section with an EOR3 */
static SECURITY_READ_ONLY_LATE(struct kext_code) kext_code[KEXT_CODES];
static SECURITY_READ_ONLY_LATE(unsigned) kext_codes;

bool
arm64e_kext_fixup(arm_context_t *context)
{
	arm_saved_state_t *state = &context->ss;
	const uintptr_t pc = (uintptr_t)get_saved_state_pc(state);

	if (!a64e_kext_eor3 || !PSR64_IS_KERNEL(get_saved_state_cpsr(state)) || (pc & 3)) {
		return false;
	}
	for (unsigned k = 0; k < kext_codes; k++) {
		if (pc < kext_code[k].start || pc >= kext_code[k].end) {
			continue;
		}
		const uint32_t i = *(const volatile uint32_t *)pc;
		uint128_t *q = context->ns.ns_64.v.q;

		if (!IS_EOR3(i)) {
			return false;
		}
		q[i & 0x1F] = q[i >> 5 & 0x1F] ^ q[i >> 16 & 0x1F] ^ q[i >> 10 & 0x1F];
		add_saved_state_pc(state, 4);
		os_atomic_inc(&arm64e_kext_eor3, relaxed);
		return true;
	}
	return false;
}

void
arm64e_compat_kexts(const void *collection, uintptr_t slide)
{
	const struct mach_header_64 *kc = collection;
	const struct load_command *cmd = (const struct load_command *)(kc + 1);

	for (uint32_t n = 0; n < kc->ncmds; n++, cmd = (const struct load_command *)((uintptr_t)cmd + cmd->cmdsize)) {
		if (cmd->cmd != LC_FILESET_ENTRY) {
			continue;
		}
		const struct fileset_entry_command *entry = (const struct fileset_entry_command *)cmd;
		const struct mach_header_64 *kext = (const struct mach_header_64 *)(entry->vmaddr + slide);
		if (kext->filetype != MH_KEXT_BUNDLE) {
			continue;                               /* the kernel */
		}
		const struct segment_command_64 *seg = (const struct segment_command_64 *)(kext + 1);
		for (uint32_t k = 0; k < kext->ncmds; k++, seg = (const struct segment_command_64 *)((uintptr_t)seg + seg->cmdsize)) {
			if (seg->cmd != LC_SEGMENT_64 || !(seg->initprot & VM_PROT_EXECUTE)) {
				continue;
			}
			const struct section_64 *sect = (const struct section_64 *)(seg + 1);
			for (uint32_t j = 0; j < seg->nsects; j++) {
				if (!(sect[j].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) || sect[j].size == 0) {
					continue;
				}
				uint32_t *word = (uint32_t *)(sect[j].addr + slide), *end = word + sect[j].size / 4;
				bool eor3 = false;
				for (uint32_t *w = word; w < end; w++) {
					uint32_t new = replacement(*w);
					eor3 |= IS_EOR3(*w);
					if (new != 0) {
						*w = new;
						arm64e_kext_replaced++;
					} else if (is_ldra(*w)) {
						arm64e_kext_left++;
					}
				}
				CleanPoU_DcacheRegion((vm_offset_t)word, (size_t)((uintptr_t)end - (uintptr_t)word));
				if (eor3 && kext_codes < KEXT_CODES) {
					kext_code[kext_codes].start = (uintptr_t)word;
					kext_code[kext_codes++].end = (uintptr_t)end;
				}
			}
		}
	}
	__asm__ volatile ("dsb ish\n ic ialluis\n dsb ish\n isb");
}

static bool
in_cache(user_addr_t pc)
{
	return pc >= SHARED_REGION_BASE_ARM64 && pc < SHARED_REGION_BASE_ARM64 + shared_region_size();
}

/* 1: WindowServer is not patched, as if there were a GPU. 0: it is. Without the boot argument draws_with_gpu() decides. */
static TUNABLE(int, wsmetal, "wsmetal", -1);

#define PACDA_X16_X17 0xDAC10A30u
#define LONG_WAIT 0xF2C000C1u           /* movk x1, #6, lsl #32: see software_compositor() */
#define SHORTER_WAIT 0xF2C00041u        /* movk x1, #2, lsl #32: 13 s */

uint64_t arm64e_traps;                          /* traps for an instruction that has a replacement */
uint64_t arm64e_own, arm64e_in_file;            /* replaced in the process's own pages; in a file's, outside the shared cache */
uint64_t arm64e_in_dyld;                        /* change_in_dyld() */
uint64_t arm64e_stale;                          /* traps at a word already replaced */
uint64_t arm64e_again;                          /* written_again() */
uint64_t arm64e_written;                        /* drop_pages() */
extern bool current_proc_is_windowserver(void);         /* kern_exec.c */
extern int vnode_writecount(struct vnode *vp);
extern int copyin_once(user_addr_t user_addr, uint64_t *value, vm_size_t nbytes);    /* copyio.c */
extern int copyout_once(uint64_t value, user_addr_t user_addr, vm_size_t nbytes);
extern off_t ubc_getsize(struct vnode *vp);

/*
 * Is `m` what the process has at `page`? `w`: the word's place in `m`. A program with pages of 4 KB sees a quarter of `m`
 * there, the one with that word.
 */
static bool
runs_there(vm_map_address_t page, vm_page_t m, unsigned w)
{
	vm_map_t map = current_map();
	const pmap_paddr_t piece = vm_map_trunc_page(w * sizeof(uint32_t), vm_map_page_mask(map));

	return pmap_find_pa(vm_map_pmap(map), page) == ptoa(VM_PAGE_GET_PHYS_PAGE(m)) + piece;
}

static void
put(uint32_t *word, uint32_t old, uint32_t new)
{
	if (os_atomic_cmpxchg(word, old, new, acq_rel)) {
		CleanPoU_DcacheRegion((vm_offset_t)word, sizeof(*word));
		if (old != new) {
			os_atomic_inc(&arm64e_replaced, relaxed);
		}
	}
}

/*
 * Changes a page of the map entry's own object, not a file's. False: the page is not in memory, or
 * may be visible to others. `shared`: the program itself mapped it twice (vm_remap without a copy,
 * as in libffi); `page`, its address in the process, must then lead to it.
 */
static bool
change_own(vm_object_t object, vm_object_offset_t offset, vm_map_address_t page, bool shared, unsigned w, uint32_t old, uint32_t new)
{
	if (!object->internal || !object->alive || object->terminating || object->private || object->named ||
	    object->phys_contiguous || object->vo_copy != VM_OBJECT_NULL ||
	    (!shared && (object->true_share || os_ref_get_count_raw(&object->ref_count) != 1))) {
		return false;
	}
	vm_page_t m = vm_page_lookup(object, offset);

	if (m == VM_PAGE_NULL || m->vmp_busy || m->vmp_unusual || m->vmp_cleaning || m->vmp_laundry || vm_page_is_fictitious(m) ||
	    (shared && !runs_there(page, m, w))) {
		return false;
	}
	uint32_t *words = (uint32_t *)phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m)));

	put(&words[w], old, new);
	if (old != new) {
		os_atomic_inc(&arm64e_own, relaxed);
	}
	return true;
}

/* The piece of a file that vn_read_cache_file() is reading. Written with the object locked exclusively. */
static struct { vm_object_t object; uint64_t from, end; } cache_window;

/*
 * Replaced instructions must never reach the disk or a reader of the file. A file's page may be
 * changed only while it is clean, validated against the code signature and not wired, and the file
 * is not open for writing, mapped writable or being read. Validation after the change would fail.
 * arm64e_compat_written() and arm64e_compat_reading() drop the pages when one of these begins, if
 * code_replaced is set. The object is locked exclusively. Every path that changes a file's page
 * calls this, except change_in_place() for the shared cache (`file` false), which calls
 * cache_page_may_change().
 * A page that a mapping without execute permission may show (vmp_shown, set by vm_fault()) is taken
 * from all who map it. Who looks at it again faults, and vm_fault() reads it from the disk for them.
 */
extern bool a64e_shown;                                 /* vm_fault.c */
uint64_t arm64e_taken_back;

static bool
file_page_may_change(vm_object_t object, vm_page_t m)
{
	struct vnode *vnode;

	if (object->internal || object->code_kept || object->code_readers != 0 || cache_window.object == object || !object->pager_ready ||
	    object->pager == MEMORY_OBJECT_NULL || !object->alive || object->terminating || m->vmp_dirty || m->vmp_precious || m->vmp_wpmapped ||
	    VM_PAGE_WIRED(m) || m->vmp_cs_validated != VMP_CS_ALL_TRUE || m->vmp_cs_tainted != VMP_CS_ALL_FALSE ||
	    (vnode = vnode_pager_lookup_vnode(object->pager)) == NULL || vnode_writecount(vnode) != 0) {
		return false;
	}
	if (m->vmp_shown && a64e_shown) {
		if (pmap_disconnect(VM_PAGE_GET_PHYS_PAGE(m)) & VM_MEM_MODIFIED) {
			return false;
		}
		m->vmp_shown = 0;
		os_atomic_inc(&arm64e_taken_back, relaxed);
	}
	object->code_replaced = 1;
	return true;
}

/*
 * The shared cache's files. All processes run the replaced instructions there, so the rules above
 * would cost too much: any reader, or a writer count, would keep every word from being replaced.
 * Instead vn_read_common() reads such a file in pieces, one reader at a time, into a buffer of the
 * kernel's: arm64e_compat_cache_begin() drops the changed pages of the piece and keeps the piece
 * unchanged until arm64e_compat_cache_end(). Meanwhile its instructions are emulated. A mapping of
 * the file still shows the replaced words, and so does a read of a wired page: no program can wire
 * one, and arm64e_cache_wired counts them.
 * a64e_cacheread=0: readers get the replaced words.
 */
static TUNABLE(bool, a64e_cacheread, "a64e_cacheread", true);
/* macOS 26 has few files, of up to 2 GB; 27 has 82, those with instructions at most 130 MB long. */
#define CACHE_FILES     (macos27 ? CACHE_FILES_27 : 8u)
#define CACHE_PAGES     (macos27 ? CACHE_PAGES_27 : 1u << 17)
#define CACHE_FILES_27  96u
#define CACHE_PAGES_27  (1u << 14)
#define CACHE_PATCHES   8
/*
 * Those with replaced words. Entries are never removed: another file's object at the same address is
 * read in this way too, which is slower and no less right, see file_page_may_change().
 */
static vm_object_t cache_file[CACHE_FILES_27];
static unsigned cache_files;
static uint32_t cache_bits[CACHE_FILES_27 * CACHE_PAGES_27 / 32]; /* a bit for each page that may have replaced words */
#define CACHE_CHANGED(file) (cache_bits + (size_t)(file) * (CACHE_PAGES / 32))
static unsigned cache_windows;
static struct { vm_object_t object; uint64_t at; uint32_t old, new; } cache_patch[CACHE_PATCHES];
static unsigned cache_patches;
uint64_t arm64e_cache_reads, arm64e_cache_dropped, arm64e_cache_refused, arm64e_cache_wired, arm64e_cache_left;
static LCK_GRP_DECLARE(cache_group, "arm64e_cache");
static LCK_SPIN_DECLARE(cache_lock, &cache_group);
static LCK_MTX_DECLARE(cache_read_lock, &cache_group);

/* Its place in the table, or -1. */
static int
cache_file_number(vm_object_t object)
{
	for (unsigned k = 0, n = os_atomic_load(&cache_files, acquire); k < n; k++) {
		if (cache_file[k] == object) {
			return (int)k;
		}
	}
	return -1;
}

/* The object is locked at least shared. `at`: the word's offset. */
static bool
cache_page_may_change(vm_object_t object, vm_page_t m, uint64_t at, uint32_t old, uint32_t new)
{
	const uint64_t page = at / PAGE_SIZE;
	int file;

	if (object->internal) {
		return true;                                    /* a copy, not the file's page */
	}
	if (page >= CACHE_PAGES) {
		return false;
	}
	if (cache_window.object == object && at >= cache_window.from && at < cache_window.end) {
		os_atomic_inc(&arm64e_cache_refused, relaxed);
		return false;
	}
	if ((file = cache_file_number(object)) < 0) {
		if (object->code_readers != 0) {
			return false;                           /* its reader took it for an ordinary file */
		}
		lck_spin_lock(&cache_lock);
		if ((file = cache_file_number(object)) < 0 && cache_files < CACHE_FILES) {
			file = (int)cache_files;
			cache_file[file] = object;
			os_atomic_store(&cache_files, cache_files + 1, release);
		}
		lck_spin_unlock(&cache_lock);
		if (file < 0) {
			return false;
		}
	}
	os_atomic_or(&CACHE_CHANGED(file)[page / 32], 1u << (page % 32), relaxed);      /* the reader looks with the object locked exclusively */
	/* From patch(): nothing traps there again once the page was dropped, so it is kept. */
	if (old != 0 && old != new && replacement(old) == 0 && (new & 0xFC000000) != 0x14000000) {
		lck_spin_lock(&cache_lock);
		unsigned k = 0;
		while (k < cache_patches && (cache_patch[k].object != object || cache_patch[k].at != at)) {
			k++;
		}
		if (k < CACHE_PATCHES) {
			cache_patch[k].object = object;
			cache_patch[k].at = at;
			cache_patch[k].old = old;
			cache_patch[k].new = new;
			os_atomic_store(&cache_patches, MAX(cache_patches, k + 1), release);
		}
		lck_spin_unlock(&cache_lock);
	}
	return true;
}

/*
 * Changes a page for all who map it: the shared cache's, or a file's when code signing is enforced.
 * `page`: its address in the process. `object` comes locked, exclusively with `file`, and is
 * unlocked here.
 */
static bool
change_in_place(vm_object_t object, vm_object_offset_t offset, vm_map_address_t page, unsigned w, uint32_t old, uint32_t new, bool file)
{
	bool done = false;
	vm_page_t m;
	vm_object_t below;

	/* A compressed page may hide one further down: pmap_find_pa() tells which one runs. */
	while ((m = vm_page_lookup(object, offset)) == VM_PAGE_NULL && (below = object->shadow) != VM_OBJECT_NULL) {
		offset += object->vo_shadow_offset;
		if (file) {
			vm_object_lock(below);
		} else {
			vm_object_lock_shared(below);
		}
		vm_object_unlock(object);
		object = below;
	}
	if (m != VM_PAGE_NULL && object->alive && !object->terminating && !m->vmp_busy && !m->vmp_unusual && !m->vmp_cleaning && !m->vmp_laundry &&
	    !vm_page_is_fictitious(m) && runs_there(page, m, w) &&
	    (!file || object->internal || file_page_may_change(object, m))) {
		uint32_t *words = (uint32_t *)phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m)));

		if (!file && !cache_page_may_change(object, m, offset + w * sizeof(uint32_t), old, new)) {
			goto out;
		}
		put(&words[w], old, new);
		done = true;
	}
out:
	vm_object_unlock(object);
	return done;
}

/*
 * a64e_dyld=1: replaces instructions in the page of /usr/lib/dyld itself, not in a copy for each
 * process. In memory only: the page is not marked modified. load_dylinker() supplies the vnode and
 * the file range of __text.
 */
static TUNABLE(unsigned, a64e_dyld, "a64e_dyld", 0);
static LCK_GRP_DECLARE(dyld_group, "arm64e_dyld");
static LCK_SPIN_DECLARE(dyld_lock, &dyld_group);
static struct dyld_file { struct vnode *vnode; uint32_t vid; uint64_t text, end; } dyld_file;
extern uint32_t vnode_vid(struct vnode *vp);

void
arm64e_compat_dyld(struct vnode *vnode, uint64_t text, uint64_t end)
{
	if (a64e_dyld == 1) {
		struct dyld_file now = { vnode, vnode_vid(vnode), text, end };
		lck_spin_lock(&dyld_lock);
		dyld_file = now;
		lck_spin_unlock(&dyld_lock);
	}
}

/*
 * Unlocks `object`, the map entry's. The file is mapped as a copy, whose object lies above the
 * file's and has only the pages somebody wrote to. The vid is compared too: a vnode's address can
 * be reused. The vnode cannot go away while its object is mapped here and locked.
 */
static bool
change_in_dyld(vm_object_t object, vm_object_offset_t offset, vm_map_address_t page, unsigned w, uint32_t old, uint32_t new)
{
	bool done = false;
	vm_page_t m;
	vm_object_t below;

	while ((m = vm_page_lookup(object, offset)) == VM_PAGE_NULL && (below = object->shadow) != VM_OBJECT_NULL) {
		offset += object->vo_shadow_offset;
		vm_object_lock(below);
		vm_object_unlock(object);
		object = below;
	}
	if (m == VM_PAGE_NULL || object->internal || !object->alive || object->terminating || !object->pager_ready || object->pager == MEMORY_OBJECT_NULL ||
	    (new != old && new != replacement(old))) {
		goto out;
	}
	lck_spin_lock(&dyld_lock);
	struct dyld_file dyld = dyld_file;
	lck_spin_unlock(&dyld_lock);

	struct vnode *vnode = vnode_pager_lookup_vnode(object->pager);
	uint64_t at = offset + object->paging_offset + w * sizeof(uint32_t);
	if (vnode == NULL || vnode != dyld.vnode || vnode_vid(vnode) != dyld.vid || at < dyld.text || at >= dyld.end) {
		goto out;
	}
	if (m->vmp_busy || m->vmp_unusual || m->vmp_cleaning || m->vmp_laundry || vm_page_is_fictitious(m) ||
	    !runs_there(page, m, w) || !file_page_may_change(object, m)) {
		goto out;
	}
	put(&((uint32_t *)phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m))))[w], old, new);
	if (old != new) {
		os_atomic_inc(&arm64e_in_dyld, relaxed);
	}
	done = true;
out:
	vm_object_unlock(object);
	return done;
}

/*
 * vo_size dates from when the file came into the cache and does not grow with it. The object is
 * locked. The size may change right after, but only through a writer, which keeps replacements out,
 * or by a truncate, which follows arm64e_compat_written().
 */
static uint64_t
file_end(vm_object_t object)
{
	struct vnode *vnode = object->pager != MEMORY_OBJECT_NULL ? vnode_pager_lookup_vnode(object->pager) : NULL;
	const uint64_t bytes = vnode != NULL ? (uint64_t)ubc_getsize(vnode) : 0;

	return vm_object_round_page(MAX(bytes, object->vo_size));
}

static void
drop_pages(memory_object_control_t file, uint64_t from, uint64_t bytes)
{
	os_atomic_inc(&arm64e_written, relaxed);
	(void)memory_object_lock_request(file, from, bytes, NULL, NULL, MEMORY_OBJECT_RETURN_DIRTY,
	    MEMORY_OBJECT_DATA_FLUSH | MEMORY_OBJECT_DATA_NO_CHANGE | MEMORY_OBJECT_IO_SYNC, VM_PROT_NO_CHANGE);
}

/* Drops replaced pages before a signed file is read. If true, call arm64e_compat_read() after. */
bool
arm64e_compat_reading(memory_object_control_t file, uint64_t from, uint64_t bytes)
{
	vm_object_t object = memory_object_control_to_vm_object(file);
	uint64_t end;
	bool replaced, counted = false;

	if (object == VM_OBJECT_NULL) {
		return false;
	}
	vm_object_lock(object);
	replaced = object->code_replaced;
	if (!object->code_kept) {
		if (object->code_readers < 7) {
			object->code_readers++;
			counted = true;
		} else {
			object->code_kept = 1;                          /* counter full: no more replacements in this file */
		}
	}
	end = file_end(object);
	vm_object_unlock(object);
	from = vm_object_trunc_page(from);
	if (replaced && from < end) {
		drop_pages(file, from, bytes < end - from ? MIN(vm_object_round_page(bytes + PAGE_SIZE), end - from) : end - from);
	}
	return counted;
}

void
arm64e_compat_read(memory_object_control_t file)
{
	vm_object_t object = memory_object_control_to_vm_object(file);

	if (object != VM_OBJECT_NULL) {
		vm_object_lock(object);
		assert(object->code_readers != 0);
		object->code_readers--;
		vm_object_unlock(object);
	}
}

bool
arm64e_compat_cache_file(memory_object_control_t file)
{
	return a64e_cacheread && os_atomic_load(&cache_files, relaxed) != 0 && cache_file_number(memory_object_control_to_vm_object(file)) >= 0;
}

/* From here to arm64e_compat_cache_end() this piece of the file is as on the disk. For a short time only. */
void
arm64e_compat_cache_begin(memory_object_control_t file, uint64_t from, uint64_t bytes)
{
	vm_object_t object = memory_object_control_to_vm_object(file);
	const uint64_t end = vm_object_round_page(from + bytes);
	uint32_t *changed;
	uint64_t last;
	bool all;

	from = vm_object_trunc_page(from);
	lck_mtx_lock(&cache_read_lock);
	changed = CACHE_CHANGED(cache_file_number(object));
	vm_object_lock(object);
	cache_window.object = object;
	cache_window.from = from;
	cache_window.end = end;
	cache_windows++;
	all = object->code_replaced;                            /* no file of the cache, but one at such an object's old address */
	last = MIN(MIN(end, file_end(object)) / PAGE_SIZE, CACHE_PAGES);
	vm_object_unlock(object);
	arm64e_cache_reads++;
#define CHANGED(p) (all || os_atomic_load(&changed[(p) / 32], relaxed) >> ((p) % 32) & 1)
	for (uint64_t page = from / PAGE_SIZE, first; page < last; page++) {
		if (!CHANGED(page)) {
			continue;
		}
		for (first = page; page < last && CHANGED(page); page++) {
		}
		drop_pages(file, first * PAGE_SIZE, (page - first) * PAGE_SIZE);
		arm64e_cache_dropped += page - first;
		/* One that is there may be new, or is wired and could not be dropped: it keeps its bit. */
		vm_object_lock_shared(object);
		for (uint64_t p = first; p < page; p++) {
			const vm_page_t m = vm_page_lookup(object, p * PAGE_SIZE);

			if (m == VM_PAGE_NULL) {
				os_atomic_andnot(&changed[p / 32], 1u << (p % 32), relaxed);
			} else if (VM_PAGE_WIRED(m)) {
				arm64e_cache_wired++;                   /* its reader gets the replaced words */
			}
		}
		vm_object_unlock(object);
	}
#undef CHANGED
}

/*
 * vm_fault() is about to let a program run this page. The patches of patch() are put back if it came
 * from the disk again: nothing would trap for them. The object is locked at least shared. True: the
 * page was changed.
 */
bool
arm64e_compat_runs(vm_object_t object, vm_page_t m)
{
	bool changed = false;

	for (unsigned k = 0, n = os_atomic_load(&cache_patches, acquire); k < n; k++) {
		const uint64_t page = cache_patch[k].at / PAGE_SIZE;

		/* arm64e_compat_cache_end() does it for a piece that is being read. */
		if (cache_patch[k].object == object && m->vmp_offset == page * PAGE_SIZE && !object->internal &&
		    m->vmp_cs_validated == VMP_CS_ALL_TRUE && m->vmp_cs_tainted == VMP_CS_ALL_FALSE &&
		    !(cache_window.object == object && cache_patch[k].at >= cache_window.from && cache_patch[k].at < cache_window.end)) {
			uint32_t *word = &((uint32_t *)phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m))))[(cache_patch[k].at & PAGE_MASK) / 4];

			if (os_atomic_load(word, relaxed) == cache_patch[k].old) {
				os_atomic_or(&CACHE_CHANGED(cache_file_number(object))[page / 32], 1u << (page % 32), relaxed);         /* for the next reader */
				put(word, cache_patch[k].old, cache_patch[k].new);
				changed = true;
			}
		}
	}
	return changed;
}

/*
 * The piece may be patched again. First the patches of patch() are put back into pages that programs
 * may run already. A page that is not in memory gets them in arm64e_compat_runs(). One that stays
 * busy for two seconds is left to the next reader of the piece: arm64e_cache_left counts these.
 */
void
arm64e_compat_cache_end(memory_object_control_t file)
{
	vm_object_t object = memory_object_control_to_vm_object(file);
	uint64_t until, soon, left = 0;
	const char *why = NULL;
	bool again = false;

	clock_interval_to_deadline(2, NSEC_PER_SEC, &until);
	vm_object_lock(object);
	for (unsigned k = 0; k < cache_patches; k++) {
		const uint64_t page = cache_patch[k].at / PAGE_SIZE;
		vm_page_t m;
		bool busy = false;

		if (cache_patch[k].object != object || cache_patch[k].at < cache_window.from || cache_patch[k].at >= cache_window.end) {
			continue;
		}
		while ((m = vm_page_lookup(object, page * PAGE_SIZE)) != VM_PAGE_NULL) {
			if (m->vmp_busy || m->vmp_cleaning) {                                   /* somebody runs into it just now */
				if ((busy = mach_absolute_time() >= until)) {
					break;
				}
				clock_interval_to_deadline(10, NSEC_PER_MSEC, &soon);
				m->vmp_wanted = TRUE;
				lck_rw_sleep_deadline(&object->Lock, LCK_SLEEP_PROMOTED_PRI | LCK_SLEEP_EXCLUSIVE, (event_t)m, THREAD_UNINT, soon);
			} else if (m->vmp_unusual || vm_page_is_fictitious(m) || m->vmp_cs_validated == VMP_CS_ALL_TRUE) {
				break;
			} else {
				/* Its signature is checked first: with the patch it would fail, and end all who use the page. */
				vm_page_validate_cs(m, PAGE_SIZE, 0);                           /* may unlock */
				if ((m = vm_page_lookup(object, page * PAGE_SIZE)) != VM_PAGE_NULL && !m->vmp_busy && m->vmp_cs_validated != VMP_CS_ALL_TRUE) {
					break;
				}
			}
		}
		if (m == VM_PAGE_NULL) {
			continue;
		}
		if (!busy && !m->vmp_unusual && !vm_page_is_fictitious(m) && m->vmp_cs_validated == VMP_CS_ALL_TRUE && m->vmp_cs_tainted == VMP_CS_ALL_FALSE) {
			os_atomic_or(&CACHE_CHANGED(cache_file_number(object))[page / 32], 1u << (page % 32), relaxed);         /* for the next reader */
			put(&((uint32_t *)phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m))))[(cache_patch[k].at & PAGE_MASK) / 4], cache_patch[k].old, cache_patch[k].new);
			again = true;
		} else {
			arm64e_cache_left++;
			left = page * PAGE_SIZE;
			why = busy ? "stays busy" : "is not as signed";
		}
	}
	cache_window.object = VM_OBJECT_NULL;
	vm_object_unlock(object);
	lck_mtx_unlock(&cache_read_lock);
	if (why != NULL && arm64e_cache_left <= 10) {
		printf("arm64e: the page at 0x%llx of the shared cache's file %s; its patch waits for the next reader\n", left, why);
	}
	if (again) {
		__asm__ volatile ("dsb ish\n ic ialluis\n dsb ish\n isb");
	}
}

/* The writer count goes up first: file_page_may_change() reads it under the object lock. */
void
arm64e_compat_written(memory_object_control_t file, bool ever)
{
	vm_object_t object = memory_object_control_to_vm_object(file);
	memory_object_size_t size;
	bool replaced, counted = false;

	if (object == VM_OBJECT_NULL) {
		return;
	}
	vm_object_lock_shared(object);
	replaced = object->code_replaced;
	vm_object_unlock(object);
	if (!replaced && !ever) {
		return;
	}
	vm_object_lock(object);
	replaced = object->code_replaced;
	if (ever) {
		object->code_kept = 1;
	} else if (replaced && !object->code_kept) {
		if (object->code_readers < 7) {
			object->code_readers++;
			counted = true;
		} else {
			object->code_kept = 1;
		}
	}
	size = file_end(object);
	vm_object_unlock(object);
	if (replaced) {
		drop_pages(file, 0, size);
		/* Not before: until the pages are gone, other readers and writers have to drop them too. */
		vm_object_lock(object);
		object->code_replaced = 0;
		if (counted) {
			object->code_readers--;
		}
		vm_object_unlock(object);
	}
}

static bool in_code(vm_shared_region_t region, user_addr_t pc);

/* The pages of the shared region in which a word was replaced since the start, each counted once */
#define SEEN_PAGES (1u << 20)                   /* 16 GB */
static uint32_t seen_pages[SEEN_PAGES / 32];
uint64_t arm64e_cache_pages;

static void
count_page(user_addr_t pc)
{
	const uint64_t page = (pc - SHARED_REGION_BASE_ARM64) / PAGE_SIZE;
	const uint32_t bit = 1u << (page % 32);

	if (page < SEEN_PAGES && !(os_atomic_or_orig(&seen_pages[page / 32], bit, relaxed) & bit)) {
		os_atomic_inc(&arm64e_cache_pages, relaxed);
	}
}

/*
 * False: nothing written. An address in the shared region proves nothing: a process can map other
 * memory there. *cache: the page is the shared cache's and must not be copied.
 */
static bool
change(user_addr_t pc, uint32_t old, uint32_t new, bool *cache)
{
	vm_map_t map = current_map(), locked = map;
	vm_map_offset_t page = vm_map_trunc_page(pc, vm_map_page_mask(map));
	unsigned w;
	vm_map_entry_t entry;
	kern_return_t kr;
	bool done = false;

	*cache = false;
	/* Before any other lock: this takes the task's and the one for all regions. */
	vm_shared_region_t region = pc >= SHARED_REGION_BASE_ARM64 && pc < SHARED_REGION_BASE_ARM64 + shared_region_size() ?
	    vm_shared_region_get(current_task()) : NULL;
	/*
	 * Before the map's locks, too. A word of a stub (`old` is 0) lies behind the library's sections. Programs with pages of
	 * 4 KB have a shared region of their own, which the first of them fills: what it says about itself proves nothing, and
	 * the pages are those of all other programs. So there every instruction is emulated.
	 */
	const bool code = region != NULL && VM_MAP_PAGE_SIZE(map) == PAGE_SIZE && (old == 0 || in_code(region, pc));
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	if (vm_map_range_sh_lock(ctx, &locked, page, page + VM_MAP_PAGE_SIZE(map),
	    VMRL_SH_STREAM_NO_HOLES | VMRL_SH_DESCEND_INTO_CONSTANT | VMRL_SH_NO_MIN_MAX_CHECK) != KERN_SUCCESS) {
		goto out;
	}
	entry = vm_map_range_stream_next_with_error(ctx, &kr);
	if (kr == KERN_SUCCESS && entry != VM_MAP_ENTRY_NULL && !entry->is_sub_map && !entry->vme_kernel_object &&
	    (entry->protection & VM_PROT_EXECUTE) && VME_OBJECT(entry) != VM_OBJECT_NULL) {
		vm_object_t object = VME_OBJECT(entry);
		vm_object_offset_t offset = vm_map_lock_ctx_offset_for_parent_address(ctx, page);

		/* The object has pages of 16 KB, also when the program's are of 4 KB */
		w = (unsigned)((offset & PAGE_MASK) + (pc & vm_map_page_mask(map))) / sizeof(uint32_t);
		offset = vm_object_trunc_page(offset);

		if (vm_map_lock_ctx_is_descended(ctx)) {
			*cache = true;
			if (code && vm_shared_region_vm_map(region) == ctx->vmlc_map) {
				vm_object_lock_shared(object);
				done = change_in_place(object, offset, page, w, old, new, false);      /* unlocks */
			}
		} else if (pmap_get_vm_map_cs_enforced(vm_map_pmap(map))) {
			/*
			 * Code must come from a signed file: change its page, unless mapped shared. ldraa and ldrab are emulated: only
			 * ten of their bits are fixed, so data beside the code can look like one.
			 */
			if (!is_ldra(old) && (entry->needs_copy || object->internal)) {
				vm_object_lock(object);
				done = change_in_place(object, offset, page, w, old, new, true);        /* unlocks */
				if (done) {
					os_atomic_inc(&arm64e_in_file, relaxed);
				}
			}
		} else if (a64e_dyld == 1 && (entry->needs_copy || object->internal) && !entry->is_shared && !(entry->protection & VM_PROT_WRITE) &&
		    (vm_object_lock(object), change_in_dyld(object, offset, page, w, old, new))) {   /* unlocks */
			done = true;
		} else if (!entry->needs_copy) {
			vm_object_lock_shared(object);
			done = change_own(object, offset, page, entry->is_shared, w, old, new);
			vm_object_unlock(object);
		}
	}
	vm_map_range_sh_unlock(ctx, &locked);
out:
	if (region != NULL) {
		vm_shared_region_deallocate(region);
	}
	if (done && *cache && old != 0) {
		count_page(pc);
	}
	if (done) {
		/* Also when another CPU was first: this one may still hold the old instruction. */
		__asm__ volatile ("dsb ish\n ic ialluis\n dsb ish\n isb");
	}
	return done;
}

/* Emulates `i`. Not for ldraa and ldrab. */
static void
carry_out(arm_saved_state_t *state, uint32_t i, uint32_t new)
{
	uint64_t next = get_saved_state_pc(state) + 4, to = next;

	if (new == 0xD65F03C0) {                                /* ret */
		to = get_saved_state_lr(state);
	} else if ((new & 0xFFDFFC1F) == 0xD61F0000) {          /* br, blr */
		to = get_saved_state_reg(state, new >> 5 & 0x1F);
		if (new & 0x00200000) {
			set_user_saved_state_lr(state, next);
		}
	} else if ((new & 0xFFFFFFE0) == 0xD2800000 && (i & 0x1F) != 31) {
		set_user_saved_state_reg(state, i & 0x1F, 0);
	}
	set_user_saved_state_pc(state, to);
	os_atomic_inc(&arm64e_emulated, relaxed);
}

/* False: has to be emulated. */
static bool
replace_safely(user_addr_t pc, uint32_t old, uint32_t new)
{
	vm_map_t map = current_map();
	bool cache;

	if (change(pc, old, new, &cache)) {
		return true;
	}
	if (cache || pmap_get_vm_map_cs_enforced(vm_map_pmap(map))) {
		return false;                                   /* a copy of a cache page would stay for good */
	}
	/* Copies the page without giving write permission. */
	return vm_fault(map, vm_map_trunc_page(pc, vm_map_page_mask(map)), VM_PROT_READ | VM_PROT_EXECUTE | VM_PROT_COPY, FALSE,
	           VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS &&
	       change(pc, old, new, &cache);
}

/* Patches a word of WindowServer's code in the shared cache. Retries while the page is busy. */
static bool
patch(user_addr_t at, uint32_t old, uint32_t new)
{
	bool cache;

	for (unsigned tries = 0; !change(at, old, new, &cache); tries++) {
		uint32_t now;

		if (tries == 100) {
			printf("arm64e: WindowServer's code at 0x%llx could not be changed\n", (uint64_t)at);
			return false;
		}
		delay(1000);
		(void)copyin_atomic32(at, &now);                /* brings the page back */
	}
	return true;
}

#define SHADOW_NOW 0x00005AD0                                           /* udf #0x5ad0 */

/*
 * Limits how often a window's shadow is made anew: the first ten changes after two seconds without
 * any, then one per second. No lock: only WindowServer's main thread gets here.
 */
static bool
shadow_now(uint64_t window)
{
	static struct { uint64_t window, seen, made; unsigned count; } table[64];
	uint64_t now = mach_absolute_time(), second, oldest = UINT64_MAX;
	unsigned k = 0;

	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	for (unsigned n = 0; n < 64; n++) {
		if (table[n].window == window) {
			k = n;
			break;
		}
		if (table[n].seen < oldest) {
			oldest = table[n].seen;
			k = n;
		}
	}
	if (table[k].window != window || now - table[k].seen > 2 * second) {
		table[k].window = window;
		table[k].count = 0;
	}
	table[k].seen = now;
	if (table[k].count >= 10 && now - table[k].made < second) {
		return false;
	}
	table[k].count++;
	table[k].made = now;
	return true;
}

/* SLCADisplay's begin_update: ldrb w8, [x, #0x1c8] (macOS 27: #0x1d0); tbnz w8, #2; mov x19, #0; mov x21, #0; b */
static bool
is_set_aside(const uint32_t *w)
{
	return (w[0] & 0xFFFFFC1F) == (macos27 ? 0x39474008 : 0x39472008) && (w[1] == 0x37100088 || w[1] == NOP) && w[2] == 0xD2800013 && w[3] == 0xD2800015 &&
	       w[4] >> 26 == 5;
}

/* ca_prepare_begin_window_update: mov x0, x20; bl; cbz w0, +0x18; mov x0, x; mov x1, x20; bl; mov x0, x20; bl. macOS 27: x24 for x20 */
#define SHADOW_WINDOW (macos27 ? 24u : 20u)
static bool
is_wants_shadow(const uint32_t *w)
{
	const uint32_t window = SHADOW_WINDOW << 16;

	return w[0] == (0xAA0003E0 | window) && w[1] >> 26 == 0x25 && (w[2] == 0x340000C0 || w[2] == SHADOW_NOW) && (w[3] & 0xFFE0FFFF) == 0xAA0003E0 &&
	       w[4] == (0xAA0003E1 | window) && w[5] >> 26 == 0x25 && w[6] == w[0] && w[7] >> 26 == 0x25;
}

#define IF_NOT_FINALIZED 0x3620788Au    /* tbz w10, #4, to the assertion */
#define SKIP_BACKDROP 0x3620062Au       /* tbz w10, #4, to where the cbz after it goes */

/* CA::OGL::prepare_layers_roi of macOS 27.3.1: ldr x9, [x21, #8]; ldrb w10, [x9, #0x593]; tbz; ldr w10, [x9, #0x228]; cbz w10 */
static bool
is_backdrop_check(const uint32_t *w)
{
	return w[0] == 0xF94006A9 && w[1] == 0x39564D2A && (w[2] == IF_NOT_FINALIZED || w[2] == SKIP_BACKDROP) && w[3] == 0xB942292A &&
	       w[4] == 0x340005EA;
}

/*
 * Looks for `length` instructions in the pages within 32 KB of `about`, as they move from one macOS
 * to the next. 0: they are not there, or more than once. Pages that cannot be read are left out.
 */
static user_addr_t
find_code(user_addr_t about, bool (*is_it)(const uint32_t *), unsigned length)
{
	const unsigned words = PAGE_SIZE / sizeof(uint32_t), before = length - 1;
	const size_t size = PAGE_SIZE + before * sizeof(uint32_t);      /* a page, and the end of the one before it */
	uint32_t *w = kalloc_data(size, Z_WAITOK | Z_ZERO);
	user_addr_t found = 0;
	unsigned hits = 0, kept = 0;

	if (w == NULL) {
		return 0;
	}
	for (user_addr_t page = (about - 0x8000) & ~(user_addr_t)PAGE_MASK; page < about + 0x8000; page += PAGE_SIZE) {
		if (copyin(page, w + before, PAGE_SIZE) != 0) {
			kept = 0;
			continue;
		}
		for (unsigned k = before - kept; k + length <= before + words; k++) {
			if (is_it(w + k)) {
				found = page + k * sizeof(uint32_t) - before * sizeof(uint32_t);
				hits++;
			}
		}
		memmove(w, w + words, before * sizeof(uint32_t));
		kept = before;
	}
	kfree_data(w, size);
	return hits == 1 ? found : 0;
}

static user_addr_t library_start(const char *path);
static bool metal_check_found;          /* set by software_compositor() */

#if defined(ARM64_BOARD_CONFIG_BCM2712)
extern int gpu_answer(char *plugin, size_t size);                       /* gpu_page.c */
extern bool metal_plugin_exists(const char *name);                      /* kern_exec.c */
extern int gpu_page_copy(const char *plugin);                           /* gpu_page.c */
extern void IOHideMetalPlugin(bool hide);                               /* IOKitBSDInit.cpp */
extern uint64_t get_current_unique_pid(void);
static uint64_t gpu_from_memory;        /* the WindowServer that was the first to have gpu_page_copy()'s plug-in */

/*
 * May WindowServer draw with the GPU? Asked when it reaches its Metal check, once in each start of macOS. If a driver
 * is there and does not say, WindowServer waits for Metal as Apple made it.
 */
static bool
draws_with_gpu(void)
{
	char plugin[64] = "";
	const int answer = gpu_answer(plugin, sizeof(plugin));

	const int copied = answer == 1 ? gpu_page_copy(plugin) : -1;
	if (copied == 1) {
		gpu_from_memory = get_current_unique_pid();
	} else if (copied == 0) {
		IOHideMetalPlugin(true);
		printf("arm64e: WindowServer draws without the GPU: its plug-in is not copied\n");
		return false;
	} else if (answer == 1 && !metal_plugin_exists(plugin)) {
		printf("arm64e: WindowServer draws without the GPU: %s.bundle is not on the disk\n", plugin);
		return false;
	}
	printf("arm64e: WindowServer %s\n", answer == 1 ? "may draw with the GPU: its plug-in is found" :
	    answer == 0 ? "draws without the GPU, as its driver or a failed copy asks" :
	    answer == -1 ? "draws with the GPU if Metal finds it: its driver does not say" : "draws without a GPU: there is no driver");
	return answer == 1 || answer == -1;
}
#else
#define draws_with_gpu() false
#define IOHideMetalPlugin(hide)
#define get_current_unique_pid() 0
static const uint64_t gpu_from_memory = 0;
#endif

/*
 * WindowServer 26.5 can render on the CPU, but __WSSystemCanCompositeWithMetal aborts after 30 s
 * without a Metal device. The PACDA at +0x4c in that function traps on first use; the function is
 * then patched to answer no after 4 s. Every program's PACDA leads here: `seconds` and `timeout` say
 * whether it is this function, and the other places are only looked for if it is, near where
 * 26.5 has them.
 *
 * With the GPU and a plug-in from memory, nobody could type the password if WindowServer ended each time. So it does not
 * abort and goes on without the GPU after 13 s. If it ends all the same, the next one draws without the GPU.
 *
 * True: another program is here before WindowServer, or another WindowServer may come. The PACDA stays, or it would not trap.
 */
static bool
software_compositor(user_addr_t pacda)
{
	if (wsmetal == 1 || !in_cache(pacda)) {
		return false;
	}
	const user_addr_t seconds = pacda + (macos27 ? 0xa0 : 0x9c), timeout = seconds + 0x24;
	const uint32_t long_wait = LONG_WAIT, to_abort = 0xB5000275;    /* cbnz x21, abort */
	uint32_t a, b;

	if (copyin_atomic32(seconds, &a) != 0 || copyin_atomic32(timeout, &b) != 0 ||
	    (a != long_wait && a != SHORTER_WAIT && a != 0xD503201F) || (b != to_abort && b != 0xB5000095)) {
		return false;
	}
	metal_check_found = true;
	/* The words above are read from the program's memory. The patches are for all programs. */
	if (!current_proc_is_windowserver()) {
		return true;
	}
	bool again = false;
	if (a == SHORTER_WAIT) {
		if (gpu_from_memory == get_current_unique_pid()) {
			return true;
		}
		IOHideMetalPlugin(true);
		if (patch(seconds, SHORTER_WAIT, 0xD503201F)) {
			printf("arm64e: WindowServer ended with the plug-in from memory: now it draws without the GPU\n");
		}
	} else if (wsmetal != 0 && a == long_wait && b == to_abort && draws_with_gpu()) {
		if (gpu_from_memory != get_current_unique_pid()) {
			return false;
		}
		again = patch(timeout, to_abort, 0xB5000095) && patch(seconds, long_wait, SHORTER_WAIT);
	} else if (a == long_wait && b == to_abort) {
		/* cbnz x21, the return. With this alone it waits longer but does not abort. */
		if (patch(timeout, to_abort, 0xB5000095) && patch(seconds, long_wait, 0xD503201F)) {
			printf("arm64e: WindowServer may draw without Metal\n");
		}
	}
	/*
	 * WindowServer alternates between two buffers, and SLCADisplay::copy_forward copies what
	 * the other one is missing. Without Metal that copy does nothing and every other frame is
	 * stale. With this branch in begin_update removed, everything out of date in a buffer is
	 * redrawn.
	 */
	static bool told_buffers, told_shadow, told_backdrop;
	const uint32_t if_copied = 0x37100088;                          /* tbnz w8, #2 */
	user_addr_t place = pacda + (macos27 ? 0x1F17CC : 0x1C79C8), at = find_code(place, is_set_aside, 5);

	if (at == 0) {
		if (!told_buffers) {
			told_buffers = true;
			printf("arm64e: WindowServer's drawing code was not found: old pictures can stay on the screen\n");
		}
	} else if (copyin_atomic32(at + 4, &a) == 0 && a == if_copied && patch(at + 4, if_copied, NOP)) {
		printf("arm64e: WindowServer draws each buffer in full (code %lld bytes from its usual place)\n", (int64_t)(at + 4 - place));
	}
	/*
	 * A window drawn in layers gets a new shadow, made from the whole window, on every change
	 * (wants_inefficient_ca_shadow). The branch on that in ca_prepare_begin_window_update
	 * becomes an undefined instruction, handled with shadow_now().
	 */
	place = pacda - (macos27 ? 0x12733C : 0x11D010);
	at = find_code(place, is_wants_shadow, 8);
	if (at == 0) {
		if (!told_shadow) {
			told_shadow = true;
			printf("arm64e: WindowServer's shadow code was not found: windows are drawn more slowly\n");
		}
	} else if (copyin_atomic32(at + 8, &a) == 0 && a == 0x340000C0 &&      /* cbz w0, +0x18 */
	    patch(at + 8, 0x340000C0, SHADOW_NOW)) {
		printf("arm64e: WindowServer makes a window's shadow anew once a second at most (code %lld bytes from its usual place)\n",
		    (int64_t)(at + 8 - place));
	}
	if (!macos27) {
		return again;
	}
	/*
	 * In macOS 27 drawing without Metal never sets _backdrop_invalidations_finalized, and
	 * QuartzCore aborts at the first layer that shows what is behind it, such as glass. The branch
	 * now skips the backdrop areas instead: without that flag there is no list of them.
	 */
	place = library_start("/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore");
	at = 0;
	if (place != 0) {
		place += 0x148E10;
		at = find_code(place, is_backdrop_check, 5);
	}
	if (at == 0) {
		if (!told_backdrop) {
			told_backdrop = true;
			printf("arm64e: QuartzCore's check for backdrops was not found: WindowServer can abort\n");
		}
	} else if (copyin_atomic32(at + 8, &a) == 0 && a == IF_NOT_FINALIZED && patch(at + 8, IF_NOT_FINALIZED, SKIP_BACKDROP)) {
		printf("arm64e: WindowServer draws layers with a backdrop (code %lld bytes from its usual place)\n", (int64_t)(at + 8 - place));
	}
	return again;
}

/* The current process ends with an error. A WindowServer that software_compositor() does not know aborts after 30 s. */
void
arm64e_compat_failed(void)
{
	static bool told;

	if (wsmetal != 1 && !metal_check_found && !told && current_proc_is_windowserver()) {
		told = true;
		printf("arm64e: WindowServer ended, and its Metal check was not recognised in this macOS\n");
	}
}

/* What replacement() gives: another core may have replaced the word since the trap. */
static bool
already_replaced(uint32_t i)
{
	return i == NOP || i == 0xD65F03C0 || i == 0xD5033FDF ||              /* nop, ret, isb */
	       (i & 0xFFDFFC1F) == 0xD61F0000 ||                              /* br, blr */
	       (i & 0xFFFFFFE0) == 0xD2800000 ||                              /* mov x, #0 */
	       (i & 0xFFC00000) == 0xF9400000 ||                              /* ldr x, [x, #n] */
	       (i & 0xFFE00400) == 0xF8400400 || (i & 0xFFE00C00) == 0xF8400000; /* ldr with write-back, ldur */
}

/*
 * Instructions the Cortex-A76 lacks and macOS 26.5 uses without checking for them: SHA3 in vImage,
 * CoreGraphics and Foundation, fjcvtzs in JavaScriptCore, ldapur and stlur in libsystem_m.
 */
static uint64_t
ror64(uint64_t v, unsigned n)
{
	return n ? v >> n | v << (64 - n) : v;
}

static bool
emulate_vector(uint32_t i)
{
	arm_neon_saved_state_t *ns = current_thread()->machine.uNeon;
	if ((i & 0xFE000000) != 0xCE000000 || ns == NULL) {
		return false;
	}
	uint128_t *q = ns->ns_64.v.q;
	uint128_t n = q[i >> 5 & 0x1F], m = q[i >> 16 & 0x1F], a = q[i >> 10 & 0x1F], d;

	if ((i & 0xFFE08000) == 0xCE000000) {                   /* eor3 */
		d = n ^ m ^ a;
	} else if ((i & 0xFFE08000) == 0xCE200000) {            /* bcax */
		d = n ^ (m & ~a);
	} else if ((i & 0xFFE0FC00) == 0xCE608C00) {            /* rax1 */
		d = n ^ ((uint128_t)ror64((uint64_t)(m >> 64), 63) << 64 | ror64((uint64_t)m, 63));
	} else if ((i & 0xFFE00000) == 0xCE800000) {            /* xar */
		d = n ^ m;
		d = (uint128_t)ror64((uint64_t)(d >> 64), i >> 10 & 0x3F) << 64 | ror64((uint64_t)d, i >> 10 & 0x3F);
	} else {
		return false;
	}
	q[i & 0x1F] = d;
	return true;
}

/*
 * a64e_rows=1: the trap for one SHA3 instruction also emulates those directly after it, at most ROW
 * in all. The saved state, PC included, is complete after each one. A row ends:
 * - at the end of the page: the next page may be missing or not executable
 * - at a word that cannot be read or is another instruction, such as a debugger's brk
 * - after the first instruction, if the thread has debug state (hardware breakpoint, single step)
 */
#define ROW 8
static TUNABLE(bool, a64e_rows, "a64e_rows", false);

static bool
next_in_row(arm_saved_state_t *state)
{
	user_addr_t pc = get_saved_state_pc(state);
	uint32_t i;

	if (!a64e_rows || (pc & vm_map_page_mask(current_map())) == 0 || current_thread()->machine.DebugData != NULL ||
	    (get_saved_state_cpsr(state) & PSR64_SS) != 0 || copyin_atomic32(pc, &i) != 0 || !emulate_vector(i)) {
		return false;
	}
	add_saved_state_pc(state, 4);
	return true;
}

/*
 * Equivalent of a SHA3 instruction, ldapur or stlur without a spare register. Returns the number of
 * words in `out`, 0 if there is none. The order matters where the target is also a source.
 */
static unsigned
instead(uint32_t i, uint32_t out[3])
{
	uint32_t d = i & 0x1F, n = i >> 5 & 0x1F, m = i >> 16 & 0x1F, a = i >> 10 & 0x1F;
#define EOR(d, n, m) (0x6E201C00u | (m) << 16 | (n) << 5 | (d))
#define BIC(d, n, m) (0x4E601C00u | (m) << 16 | (n) << 5 | (d))
#define MOV(d, n)    (0x4EA01C00u | (n) << 16 | (n) << 5 | (d))

	if ((i & 0xFFE08000) == 0xCE000000) {                   /* eor3: two equal ones cancel out */
		if (n == m || n == a || m == a) {
			out[0] = MOV(d, n == m ? a : n == a ? m : n);
			return 1;
		}
		out[0] = d == a ? EOR(d, n, a) : EOR(d, n, m);
		out[1] = d == a ? EOR(d, d, m) : EOR(d, d, a);
		return 2;
	}
	if ((i & 0xFFE08000) == 0xCE200000 && d != n) {         /* bcax */
		out[0] = BIC(d, m, a);
		out[1] = EOR(d, d, n);
		return 2;
	}
	if ((i & 0xFFE0FC00) == 0xCE608C00 && d != n && d != m) { /* rax1: shl #1, sri #63 */
		out[0] = 0x4F415400u | m << 5 | d;
		out[1] = 0x6F414400u | m << 5 | d;
		out[2] = EOR(d, d, n);
		return 3;
	}
	/*
	 * ldapur, stlur: the plain ones with barriers, stronger than required. A fault or signal in
	 * between needs nothing undone.
	 */
	if ((i & 0x3F200C00) == 0x19000000) {
		uint32_t size = i >> 30, opc = i >> 22 & 3, plain = (i & ~0x3F000000u) | 0x38000000u;

		if ((opc == 2 && size == 3) || (opc == 3 && size >= 2)) {
			return 0;
		}
		if (opc == 0) {
			out[0] = 0xD5033BBFu;                   /* dmb ish: nothing before it passes the store */
			out[1] = plain;
			out[2] = 0xD5033BBFu;                   /* and no later ldar comes before it */
			return 3;
		}
		out[0] = plain;
		out[1] = 0xD50339BFu;                           /* dmb ishld */
		return 2;
	}
	return 0;
#undef EOR
#undef BIC
#undef MOV
}

/*
 * a64e_stubs=1: the first word of a row of SHA3 instructions, or a single ldapur or stlur, becomes
 * a branch to a stub with the equivalent from instead(), which ends with a branch past the row. No
 * other register, flag or stack is touched. The other words of the row stay: a jump into the middle
 * traps and gets a stub of its own.
 *
 * In the shared cache the stubs are in the zero padding between the end of the library's __TEXT and
 * the next 4 KB boundary, where the next library begins. A row without room is emulated. Stubs of a
 * program's own code: see OWN.
 *
 * The pages are not marked modified and may be dropped at any time. If the branch's page is
 * dropped, the row traps again. If the stub's page is, it reads as zeros, which are undefined: the
 * trap writes the stubs again from `copy`. Libraries are identified by UUID, valid across slides.
 */
static TUNABLE(unsigned, a64e_stubs, "a64e_stubs", 0);          /* 2: enables machdep.arm64e_stubs_drop, for tests */
uint64_t arm64e_stubs, arm64e_in_stubs, arm64e_stubs_healed, arm64e_stubs_refused, arm64e_stubs_noroom, arm64e_rooms, arm64e_stubs_left, arm64e_stubs_same;
uint64_t arm64e_kind[4];                                /* emulated: SHA3, fjcvtzs and frint, ldapur, stlur */

#define ROOM    4096
#define KNOWN   96
#define LONGEST 16
static struct stubbed {
	uint8_t uuid[16];
	user_addr_t cache, start, room;                 /* at the current slide: shared cache, library, its room for stubs */
	uint32_t words, used;                           /* size and use of the room, in words */
	uint32_t *copy;
} known[KNOWN];
static unsigned knowns;
/*
 * What gets no stub, so that it is not looked at again each time: a row by its address, or a page by
 * its address + 1 where nothing in it can get one.
 */
#define HOPELESS 2048
static uint64_t hopeless[HOPELESS];

static uint64_t *
hopeless_line(uint64_t key)
{
	return &hopeless[(key * 0x9E3779B97F4A7C15ull) >> 53];
}
static LCK_GRP_DECLARE(stubs_group, "arm64e_stubs");
static LCK_MTX_DECLARE(stubs_lock, &stubs_group);

/* Within one page. *its: that page is the shared region's own. False with *its: not in memory now. */
static bool
fetch_part(user_addr_t at, void *to, size_t size, bool *its)
{
	vm_map_t map = current_map(), locked = map;
	const vm_map_offset_t page = vm_map_trunc_page(at, vm_map_page_mask(map));
	vm_shared_region_t region = vm_shared_region_get(current_task());
	vm_map_entry_t entry;
	kern_return_t kr;
	bool done = false;

	*its = false;
	if (region == NULL) {
		return false;
	}
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	if (VM_MAP_PAGE_SIZE(map) != PAGE_SIZE || vm_map_range_sh_lock(ctx, &locked, page, page + PAGE_SIZE,
	    VMRL_SH_STREAM_NO_HOLES | VMRL_SH_DESCEND_INTO_CONSTANT | VMRL_SH_NO_MIN_MAX_CHECK) != KERN_SUCCESS) {
		goto out;
	}
	entry = vm_map_range_stream_next_with_error(ctx, &kr);
	if (kr == KERN_SUCCESS && entry != VM_MAP_ENTRY_NULL && !entry->is_sub_map && !entry->vme_kernel_object &&
	    VME_OBJECT(entry) != VM_OBJECT_NULL && vm_map_lock_ctx_is_descended(ctx) && vm_shared_region_vm_map(region) == ctx->vmlc_map) {
		vm_object_t object = VME_OBJECT(entry), below;
		vm_object_offset_t offset = vm_map_lock_ctx_offset_for_parent_address(ctx, page);
		vm_page_t m;

		*its = true;
		vm_object_lock_shared(object);
		while ((m = vm_page_lookup(object, offset)) == VM_PAGE_NULL && (below = object->shadow) != VM_OBJECT_NULL) {
			offset += object->vo_shadow_offset;
			vm_object_lock_shared(below);
			vm_object_unlock(object);
			object = below;
		}
		/* A compressed page may hide one further down: pmap_find_pa() tells which one is mapped. */
		if (m != VM_PAGE_NULL && object->alive && !object->terminating && !m->vmp_busy && !m->vmp_unusual && !vm_page_is_fictitious(m) &&
		    pmap_find_pa(vm_map_pmap(map), page) == ptoa(VM_PAGE_GET_PHYS_PAGE(m))) {
			memcpy(to, (const void *)(phystokv(ptoa(VM_PAGE_GET_PHYS_PAGE(m))) + (at & PAGE_MASK)), size);
			done = true;
		}
		vm_object_unlock(object);
	}
	vm_map_range_sh_unlock(ctx, &locked);
out:
	vm_shared_region_deallocate(region);
	return done;
}

/*
 * Reads the shared region, not what the program has at that address: a program can map memory of its
 * own there, and stubs are for all programs.
 */
static bool
fetch(user_addr_t at, void *to, size_t size)
{
	while (size != 0) {
		const size_t part = MIN(size, PAGE_SIZE - (at & PAGE_MASK));
		uint32_t now;
		bool its;

		for (unsigned tries = 0; !fetch_part(at, to, part, &its); tries++) {
			if (!its || tries == 100) {
				return false;
			}
			if (tries != 0) {
				delay(100);
			}
			(void)copyin_atomic32(at & ~3ull, &now);        /* brings the page back */
		}
		at += part;
		to = (char *)to + part;
		size -= part;
	}
	return true;
}

static user_addr_t
cache_start(void)
{
	vm_shared_region_t region = vm_shared_region_get(current_task());
	mach_vm_offset_t at = 0;

	if (region == NULL) {
		return 0;
	}
	if (vm_shared_region_start_address(region, &at) != KERN_SUCCESS) {
		at = 0;
	}
	vm_shared_region_deallocate(region);
	return at;
}

/* Where a library begins in the shared cache. 0: it is not in it. FileVault's password page has a cache of its own, in another order. */
static user_addr_t
library_start(const char *path)
{
	const user_addr_t cache = cache_start();
	struct { uint32_t offset, count; } images;
	struct { uint64_t address, times[2]; uint32_t path, pad; } image[16];
	uint64_t base;
	uint32_t mappings;
	char magic[4], name[128];
	const size_t length = strlen(path) + 1;

	if (cache == 0 || length > sizeof(name) || !fetch(cache, magic, 4) || memcmp(magic, "dyld", 4) != 0 ||
	    !fetch(cache + 0x10, &mappings, 4) || mappings > 0x10000 || !fetch(cache + mappings, &base, 8) ||
	    !fetch(cache + 0x1C0, &images, 8) || images.offset > (1u << 24) || images.count > 20000) {
		return 0;
	}
	for (uint32_t i = 0; i < images.count; i += 16) {
		const uint32_t n = MIN(images.count - i, 16);

		if (!fetch(cache + images.offset + i * sizeof(image[0]), image, n * sizeof(image[0]))) {
			return 0;
		}
		for (uint32_t j = 0; j < n; j++) {
			if (image[j].path <= (1u << 24) && image[j].address >= base && image[j].address - base < shared_region_size() &&
			    fetch(cache + image[j].path, name, length) && memcmp(name, path, length) == 0) {
				return image[j].address - base + cache;
			}
		}
	}
	return 0;
}

static const char *const left_alone[] = { "Osprey", "AuthKit", "AppleAccount", "AOSKit" };

/* Finds the shared cache library with `pc`. Every offset and count is bounded. */
/*
 * Which parts of the shared cache are instructions, by the lists of sections of its libraries. The constants of the libraries are
 * mapped executable, too, and some look like an instruction to be replaced. Each library is looked up once; its parts stay in a
 * table, in order. There is a table for each cache: macOS's, that of its BaseSystem, DriverKit's.
 */
#define PARTS   16384                           /* macOS 27.3.1 needs 12000 if each library is used */
#define MOST    16                              /* of one library */
struct part { uint32_t start, end: 31, code: 1; };      /* in words from the beginning of the cache */
static struct parts { uint32_t region; unsigned count; user_addr_t cache; struct part *part; } parts[4];
static unsigned parts_next;
static LCK_MTX_DECLARE(parts_lock, &cache_group);

/* 1: instructions, 0: data, -1: not known yet. parts_lock is held. */
static int
part_of(const struct parts *t, uint32_t word)
{
	unsigned low = 0, high = t->count;

	while (low < high) {
		const unsigned k = (low + high) / 2;

		if (t->part[k].start <= word) {
			low = k + 1;
		} else {
			high = k;
		}
	}
	return low != 0 && word < t->part[low - 1].end ? t->part[low - 1].code : -1;
}

/*
 * The parts of the library that begins at `start`. 0: its list of sections is not as expected. -1: it cannot be read now.
 */
static int
library_parts(user_addr_t cache, uint64_t start, struct part part[MOST])
{
	const user_addr_t library = cache + start;
	struct mach_header_64 h;
	uint32_t at = sizeof(h);

	if (!fetch(library, &h, sizeof(h))) {
		return -1;
	}
	if (h.magic != MH_MAGIC_64 || h.sizeofcmds > (1u << 20)) {
		return 0;
	}
	for (uint32_t i = 0; i < h.ncmds && at + sizeof(struct segment_command_64) <= sizeof(h) + h.sizeofcmds; i++) {
		struct segment_command_64 g;
		uint64_t end;
		int n = 0;

		if (!fetch(library + at, &g, sizeof(g))) {
			return -1;
		}
		if (g.cmdsize < sizeof(struct load_command)) {
			return 0;
		}
		if (g.cmd != LC_SEGMENT_64 || strncmp(g.segname, "__TEXT", sizeof(g.segname)) != 0) {
			at += g.cmdsize;
			continue;
		}
		if (g.nsects > 256 || start + g.vmsize >= (1ull << 33)) {
			return 0;
		}
		end = g.vmaddr;
		part[n++] = (struct part){ .start = (uint32_t)(start / 4) };
		for (uint32_t k = 0; k < g.nsects; k++) {
			struct section_64 t;

			if (!fetch(library + at + sizeof(g) + k * sizeof(t), &t, sizeof(t))) {
				return -1;
			}
			if (t.addr < end || t.size > g.vmsize || t.addr + t.size > g.vmaddr + g.vmsize) {
				return 0;
			}
			if (t.size == 0) {
				continue;
			}
			const bool instructions = (t.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0;
			if (instructions != part[n - 1].code) {
				if (n == MOST) {
					return 0;
				}
				/* What lies between two sections is no code. */
				part[n - 1].end = (uint32_t)((start + (instructions ? t.addr : end) - g.vmaddr) / 4);
				part[n].start = part[n - 1].end;
				part[n++].code = instructions;
			}
			end = t.addr + t.size;
		}
		part[n - 1].end = (uint32_t)((start + g.vmsize) / 4);
		return n;
	}
	return 0;
}

/*
 * The parts of the library that pc is in. Between two libraries lie the branches that they share, so that is one part, of
 * instructions. 0: not known now.
 */
static int
parts_around(user_addr_t cache, user_addr_t pc, struct part part[MOST])
{
	struct { uint32_t offset, count; } images;
	struct { uint64_t address, times[2]; uint32_t path, pad; } image;
	const uint64_t at = pc - cache;
	uint64_t base, start = 0, next = (1ull << 33) - 4;
	uint32_t mappings, low = 0, high;
	char magic[4];
	int n = 1;

	if (!fetch(cache, magic, 4) || memcmp(magic, "dyld", 4) != 0 || !fetch(cache + 0x10, &mappings, 4) || mappings > 0x10000 ||
	    !fetch(cache + mappings, &base, 8) || !fetch(cache + 0x1C0, &images, 8) || images.offset > (1u << 24) || images.count > 20000) {
		return 0;
	}
	/* The list is in the order of the libraries' addresses. */
	for (high = images.count; low < high;) {
		const uint32_t k = (low + high) / 2;

		if (!fetch(cache + images.offset + k * sizeof(image), &image, sizeof(image))) {
			return 0;
		}
		if (image.address - base <= at) {
			start = image.address - base;
			low = k + 1;
		} else {
			next = MIN(next, image.address - base);
			high = k;
		}
	}
	part[0] = (struct part){ };
	if (low != 0) {
		if ((n = library_parts(cache, start, part)) < 0) {
			return 0;
		}
		if (n > 0 && at / 4 < part[n - 1].end) {
			return n;
		}
		if (n == 0) {
			static bool told;

			if (!told) {
				told = true;
				printf("arm64e: a library in the shared cache has other sections than expected: all of it counts as code\n");
			}
			part[0] = (struct part){ .start = (uint32_t)(start / 4) };
		} else {
			part[0] = (struct part){ .start = part[n - 1].end };
		}
	}
	part[0].end = (uint32_t)(next / 4);
	part[0].code = 1;
	return 1;
}

uint64_t arm64e_parts_read, arm64e_parts_ns, arm64e_parts_most_ns;     /* calls of parts_around(), and their time */

/* Whether pc is in a part of the shared region with instructions. False if that is not known now: then the word is emulated. */
static bool
in_code(vm_shared_region_t region, user_addr_t pc)
{
	const uint32_t id = region->sr_id;
	struct part part[MOST] = { };
	struct parts *t;
	user_addr_t cache;
	uint32_t word;
	bool has_table;
	unsigned k;
	int n;
	int is = -1;

	lck_mtx_lock(&parts_lock);
	for (t = parts; t < parts + 4; t++) {
		if (t->part != NULL && t->region == id && pc >= t->cache) {
			is = part_of(t, (uint32_t)((pc - t->cache) / 4));
			break;
		}
	}
	has_table = t < parts + 4;
	lck_mtx_unlock(&parts_lock);
	if (is >= 0) {
		return is;
	}
	cache = cache_start();
	if (cache == 0 || pc < cache) {
		return false;
	}
	const uint64_t since = mach_absolute_time();
	uint64_t passed;
	n = parts_around(cache, pc, part);
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &passed);
	os_atomic_inc(&arm64e_parts_read, relaxed);
	os_atomic_add(&arm64e_parts_ns, passed, relaxed);
	os_atomic_max(&arm64e_parts_most_ns, passed, relaxed);
	if (n == 0) {
		return false;
	}
	word = (uint32_t)((pc - cache) / 4);
	for (k = 0; k + 1 < (unsigned)n && word >= part[k].end; k++) {
	}
	is = part[k].code;

	struct part *fresh = has_table ? NULL : kalloc_data(PARTS * sizeof(struct part), Z_WAITOK | Z_ZERO), *old = fresh;
	lck_mtx_lock(&parts_lock);
	for (t = parts; t < parts + 4 && (t->part == NULL || t->region != id); t++) {
	}
	if (t == parts + 4 && fresh != NULL) {
		t = &parts[parts_next++ % 4];
		old = t->part;                                  /* the oldest one, or none */
		*t = (struct parts){ .region = id, .cache = cache, .part = fresh };
	}
	if (t < parts + 4 && part_of(t, word) < 0 && t->count + n <= PARTS) {
		for (k = t->count; k > 0 && t->part[k - 1].start > part[0].start; k--) {
			t->part[k + n - 1] = t->part[k - 1];
		}
		memcpy(&t->part[k], part, n * sizeof(part[0]));
		t->count += n;
	}
	lck_mtx_unlock(&parts_lock);
	if (old != NULL) {
		kfree_data(old, PARTS * sizeof(struct part));
	}
	return is;
}

static bool
library_of(user_addr_t cache, user_addr_t pc, struct stubbed *s)
{
	struct { uint32_t offset, count; } images;
	struct { uint64_t address, times[2]; uint32_t path, pad; } image[16];
	struct mach_header_64 h;
	uint64_t base, best = 0, end = 0;
	uint32_t at, mappings, path = 0;
	char magic[4], name[192];
	bool named = false;

	if (!fetch(cache, magic, 4) || memcmp(magic, "dyld", 4) != 0 || !fetch(cache + 0x10, &mappings, 4) || mappings > 0x10000 ||
	    !fetch(cache + mappings, &base, 8) || !fetch(cache + 0x1C0, &images, 8) || images.offset > (1u << 24) || images.count > 20000) {
		return false;
	}
	for (uint32_t i = 0; i < images.count; i += 16) {
		uint32_t n = MIN(images.count - i, 16);

		if (!fetch(cache + images.offset + i * sizeof(image[0]), image, n * sizeof(image[0]))) {
			return false;
		}
		for (uint32_t j = 0; j < n; j++) {
			if (image[j].address - base <= pc - cache && image[j].address > best) {
				best = image[j].address;
				path = image[j].path;
			}
		}
	}
	if (best < base || !fetch(cache + path, name, sizeof(name))) {
		return false;
	}
	name[sizeof(name) - 1] = 0;
	s->cache = cache;
	s->start = best - base + cache;
	if (!fetch(s->start, &h, sizeof(h)) || h.magic != MH_MAGIC_64 || h.sizeofcmds > (1u << 20)) {
		return false;
	}
	at = sizeof(h);
	for (uint32_t i = 0; i < h.ncmds && at + 8 <= sizeof(h) + h.sizeofcmds; i++) {
		struct load_command c;

		if (!fetch(s->start + at, &c, sizeof(c)) || c.cmdsize < sizeof(c)) {
			return false;
		}
		if (c.cmd == LC_UUID) {
			named = fetch(s->start + at + 8, s->uuid, 16);
		} else if (c.cmd == LC_SEGMENT_64) {
			struct segment_command_64 g;

			if (!fetch(s->start + at, &g, sizeof(g))) {
				return false;
			}
			if (strncmp(g.segname, "__TEXT", 16) == 0) {
				if (g.vmaddr != best) {
					return false;
				}
				end = g.vmaddr + g.vmsize;
				for (uint32_t k = 0; k < g.nsects && k < 64; k++) {
					struct section_64 t;

					if (!fetch(s->start + at + sizeof(g) + k * sizeof(t), &t, sizeof(t))) {
						return false;
					}
					end = MAX(end, t.addr + t.size);
				}
			}
		}
		at += c.cmdsize;
	}
	if (!named || end <= best || pc >= end - base + cache + ROOM) {
		return false;
	}
	s->room = ((end + 3) & ~3ull) - base + cache;
	s->words = (uint32_t)((ROOM - (s->room & (ROOM - 1))) & (ROOM - 1)) / 4;
	s->used = 0;
	s->copy = NULL;
	/* These may check their own code: no stubs. */
	for (unsigned k = 0; k < sizeof(left_alone) / sizeof(left_alone[0]); k++) {
		const char *last = strrchr(name, '/');

		if (last != NULL && strcmp(last + 1, left_alone[k]) == 0) {
			s->words = 0;
		}
	}
	return true;
}

/* stubs_lock is held. */
static struct stubbed *
known_library(user_addr_t pc, bool make)
{
	user_addr_t cache = cache_start();
	struct stubbed new, *s;

	if (cache == 0 || pc < cache) {
		return NULL;
	}
	for (s = known; s < known + knowns; s++) {
		if (s->cache == cache && pc >= s->start && pc < s->room + s->words * 4) {
			return s;
		}
	}
	if ((!make && knowns == 0) || !library_of(cache, pc, &new)) {
		return NULL;
	}
	for (s = known; s < known + knowns; s++) {
		if (memcmp(s->uuid, new.uuid, 16) == 0 && s->words == new.words) {
			s->cache = new.cache;                   /* a new slide */
			s->start = new.start;
			s->room = new.room;
			return s;
		}
	}
	/* Libraries without room are remembered too. */
	if (!make || knowns == KNOWN || (new.words != 0 && (new.copy = kalloc_data(ROOM, Z_WAITOK | Z_ZERO)) == NULL)) {
		return NULL;
	}
	known[knowns] = new;
	return &known[knowns++];
}

/* Writes word k of the room from the copy, only over a zero. True: it is there now. */
static bool
stub_word(struct stubbed *s, unsigned k)
{
	user_addr_t at = s->room + k * 4;
	uint32_t is;
	bool cache;

	if (copyin_atomic32(at, &is) != 0) {                    /* also brings the page back */
		return false;
	}
	if (is == 0) {
		(void)change(at, 0, s->copy[k], &cache);
		return cache && copyin_atomic32(at, &is) == 0 && is == s->copy[k];
	}
	return is == s->copy[k];
}

/*
 * Stubs of a program's own code are in a private mapping near it, created on first use, with read
 * and execute as the maximum protection. change_own() writes it, only over zeros. A child inherits
 * it at fork.
 */
#define OWN     (256 * 1024u)
#define REACH   ((128ll << 20) - 2 * (int64_t)OWN)              /* a branch reaches 128 MB, to the room's last word and back */

/* Code nobody can write in place. Stubs for code made at run time would fill the rooms. */
static bool
lasting_code(user_addr_t pc)
{
	vm_map_t map = current_map(), locked = map;
	vm_map_offset_t page = vm_map_trunc_page(pc, vm_map_page_mask(map));
	vm_map_entry_t entry;
	kern_return_t kr;
	bool lasting = false;

	if (VM_MAP_PAGE_SIZE(map) != PAGE_SIZE || pmap_get_vm_map_cs_enforced(vm_map_pmap(map))) {
		return false;
	}
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	if (vm_map_range_sh_lock(ctx, &locked, page, page + PAGE_SIZE,
	    VMRL_SH_STREAM_NO_HOLES | VMRL_SH_DESCEND_INTO_CONSTANT | VMRL_SH_NO_MIN_MAX_CHECK) != KERN_SUCCESS) {
		return false;
	}
	entry = vm_map_range_stream_next_with_error(ctx, &kr);
	if (kr == KERN_SUCCESS && entry != VM_MAP_ENTRY_NULL && !entry->is_sub_map && !vm_map_lock_ctx_is_descended(ctx)) {
		lasting = (entry->protection & VM_PROT_EXECUTE) && !(entry->max_protection & VM_PROT_WRITE) && !entry->used_for_jit && !entry->is_shared;
	}
	vm_map_range_sh_unlock(ctx, &locked);
	return lasting;
}

static bool
make_room(vm_map_t map, unsigned r, uint64_t where)
{
	mach_vm_offset_ut at = where;

	if (mach_vm_map_kernel(map, &at, OWN, 0, VM_MAP_KERNEL_FLAGS_FIXED(), IPC_PORT_NULL, 0, FALSE,
	    VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, VM_INHERIT_COPY) != KERN_SUCCESS) {
		return false;
	}
	map->a64e_room[r] = at;
	map->a64e_used[r] = 0;
	os_atomic_inc(&arm64e_rooms, relaxed);
	return true;
}

/*
 * Called before a program runs, with the range it was loaded to. After a big program little address
 * space within a branch's reach of its code is left, and its own allocations take that. So a program
 * of 32 MB or more gets its first room here. That costs a map entry, no memory.
 */
void
arm64e_compat_program(vm_map_t map, uint64_t start, uint64_t end)
{
	if (a64e_stubs == 0 || VM_MAP_PAGE_SIZE(map) != PAGE_SIZE || pmap_get_vm_map_cs_enforced(vm_map_pmap(map)) ||
	    end <= start || end - start < (32ull << 20) || map->a64e_room[0] != 0) {
		return;
	}
	end = vm_map_round_page(end, vm_map_page_mask(map));
	for (unsigned k = 0; k < 16 && !make_room(map, 0, end + k * OWN); k++) {
	}
}

/* A room with n free words within reach of pc, a new one if needed, or -1. stubs_lock is held. */
static int
own_room(user_addr_t pc, unsigned n)
{
	vm_map_t map = current_map();
	int r;

	for (r = 0; r < VM_MAP_A64E_ROOMS && map->a64e_room[r] != 0; r++) {
		int64_t far = (int64_t)(map->a64e_room[r] - pc);

		if (far > -REACH && far < REACH && map->a64e_used[r] + n <= OWN / 4) {
			return r;
		}
	}
	if (r == VM_MAP_A64E_ROOMS) {
		return -1;
	}
	for (int64_t far = 1 << 20; far < REACH; far += 1 << 20) {
		for (int side = 0; side < 2; side++) {
			uint64_t at = (pc & ~((1ull << 20) - 1)) + (side ? -far : far);

			if (side && pc < (uint64_t)far + (1ull << 32)) {
				continue;                       /* kept free below 4 GB */
			}
			if (make_room(map, (unsigned)r, at)) {
				return r;
			}
		}
	}
	return -1;
}

/*
 * From vm_map_fork(), before it locks the map. Until arm64e_compat_forked() the parent gets no new stub. The map entries are
 * copied one after the other: the child could get a branch without its stub, and later put another stub in that place.
 */
void
arm64e_compat_fork(vm_map_t parent)
{
	if (a64e_stubs == 0) {
		return;
	}
	lck_mtx_lock(&stubs_lock);
	parent->a64e_forks++;
	lck_mtx_unlock(&stubs_lock);
}

void
arm64e_compat_forked(vm_map_t parent)
{
	if (a64e_stubs == 0) {
		return;
	}
	lck_mtx_lock(&stubs_lock);
	parent->a64e_forks--;
	lck_mtx_unlock(&stubs_lock);
}

/*
 * A stub in the process's own room. *none: nothing else in this page gets one either. *other: not now, but it may the next
 * time. stubs_lock is held.
 */
static bool
own_stub(user_addr_t pc, uint32_t first, uint32_t *stub, unsigned n, unsigned row, bool *none, bool *other)
{
	vm_map_t map = current_map();
	user_addr_t at;
	uint32_t is;
	int r;

	if (map->a64e_forks != 0) {
		*other = true;
		return false;
	}
	if (!lasting_code(pc)) {
		*none = true;
		return false;
	}
	if ((r = own_room(pc, n + 1)) < 0) {
		*none = true;
		arm64e_stubs_noroom++;
		return false;
	}
	at = map->a64e_room[r] + map->a64e_used[r] * 4;
	map->a64e_used[r] += n + 1;                             /* also on failure: nothing branches there */
	stub[n] = 0x14000000u | ((uint32_t)((int64_t)(pc + row * 4 - (at + n * 4)) >> 2) & 0x3FFFFFF);
	for (unsigned k = 0; k <= n; k++) {
		if (!replace_safely(at + k * 4, 0, stub[k]) || copyin_atomic32(at + k * 4, &is) != 0 || is != stub[k]) {
			return false;
		}
	}
	return replace_safely(pc, first, 0x14000000u | ((uint32_t)((int64_t)(at - pc) >> 2) & 0x3FFFFFF));
}

/* A stub in the shared cache. stubs_lock is held. */
static bool
cache_stub(user_addr_t pc, const uint32_t *words, uint32_t *stub, unsigned n, unsigned row, bool *other)
{
	const uint32_t first = words[0];
	struct stubbed *s;
	uint32_t there[LONGEST];
	int64_t far;
	unsigned k;
	bool done, cache;

	/*
	 * The stub was made from what the program has there. It has to be what the shared region has. If
	 * not, that says nothing about the row: the memory is the program's own, or another core was first.
	 */
	*other = row > LONGEST || !fetch(pc, there, row * sizeof(there[0])) || memcmp(there, words, row * sizeof(there[0])) != 0;
	if (*other || (s = known_library(pc, true)) == NULL) {
		return false;
	}
	/* A dropped row may still have its stub: reuse it. Its last branch identifies the row. */
	for (unsigned u = 0; u + n < s->used; u++) {
		far = (int64_t)(pc + row * 4) - (int64_t)(s->room + (u + n) * 4);
		if (s->copy[u + n] == (0x14000000u | ((uint32_t)(far >> 2) & 0x3FFFFFF)) && memcmp(s->copy + u, stub, n * 4) == 0) {
			for (k = 0; k <= n; k++) {
				if (!stub_word(s, u + k)) {
					return false;
				}
			}
			far = (int64_t)(s->room + u * 4) - (int64_t)pc;
			arm64e_stubs_same++;
			return change(pc, first, 0x14000000u | ((uint32_t)(far >> 2) & 0x3FFFFFF), &cache);
		}
	}
	if (s->used + n + 1 > s->words) {
		return false;
	}
	far = (int64_t)(pc + row * 4) - (int64_t)(s->room + (s->used + n) * 4);
	stub[n++] = 0x14000000u | ((uint32_t)(far >> 2) & 0x3FFFFFF);
	far = (int64_t)(s->room + s->used * 4) - (int64_t)pc;
	if (far < -REACH || far > REACH) {
		return false;
	}
	memcpy(s->copy + s->used, stub, n * 4);
	for (k = 0, done = true; k < n && done; k++) {
		done = stub_word(s, s->used + k);
	}
	/* The branch goes in last: change() has invalidated the instruction caches for the stub. */
	done = done && change(pc, first, 0x14000000u | ((uint32_t)(far >> 2) & 0x3FFFFFF), &cache);
	s->used += done ? n : k;                                /* words of a failed stub stay, unused */
	if (!done) {
		bzero(s->copy + s->used, (n - k) * 4);
	}
	return done;
}

/* True: the row at `pc`, which begins with `i`, now branches to a stub. */
static bool
row_to_stub(user_addr_t pc, uint32_t i)
{
	uint32_t stub[LONGEST * 3 + 1], words[LONGEST], first = i;
	unsigned n = 0, row = 0, more;
	uint64_t me = in_cache(pc) ? pc : pc ^ (uint64_t)current_map(), page = (me & ~(uint64_t)PAGE_MASK) | 1;
	bool done, none = false, other = false;
	const unsigned windows = cache_windows;

	if (in_cache(pc) && cache_window.object != VM_OBJECT_NULL) {
		return false;                                   /* it is being read: emulated until then */
	}
	if (a64e_stubs == 0 || *hopeless_line(me) == me || (!in_cache(pc) && *hopeless_line(page) == page) || current_thread()->machine.DebugData != NULL) {
		return false;
	}
	if (!in_cache(pc) && pmap_get_vm_map_cs_enforced(vm_map_pmap(current_map()))) {
		return false;
	}
	do {
		if ((more = instead(i, stub + n)) == 0) {
			break;
		}
		n += more;
		words[row++] = i;
		/*
		 * In a program's own code one stub per instruction: a stub for a row would skip
		 * breakpoints in it. A load or store stands alone, see arm64e_out_of_stub().
		 */
	} while (in_cache(pc) && (i & 0xFE000000) == 0xCE000000 && row < LONGEST && ((pc + row * 4) & PAGE_MASK) != 0 &&
	    copyin_atomic32(pc + row * 4, &i) == 0 && (i & 0xFE000000) == 0xCE000000);
	if (row == 0) {
		*hopeless_line(me) = me;
		return false;
	}
	lck_mtx_lock(&stubs_lock);
	done = in_cache(pc) ? cache_stub(pc, words, stub, n, row, &other) : own_stub(pc, first, stub, n, row, &none, &other);
	if (done) {
		arm64e_stubs++;
		arm64e_in_stubs += row;
	} else {
		arm64e_stubs_refused++;
		if (!other && (!in_cache(pc) || cache_windows == windows)) {
			*hopeless_line(none ? page : me) = none ? page : me;
		}
	}
	lck_mtx_unlock(&stubs_lock);
	return done;
}

/* A branch or a word from instead(): never undefined. */
static bool
ours(uint32_t i)
{
	return (i & 0xFC000000) == 0x14000000 || (i & 0xFFE0FC00) == 0x6E201C00 || (i & 0xFFE0FC00) == 0x4E601C00 || (i & 0xFFE0FC00) == 0x4EA01C00 ||
	       (i & 0xFFFFFC00) == 0x4F415400 || (i & 0xFFFFFC00) == 0x6F414400 || i == 0xD5033BBF || i == 0xD50339BF || (i & 0x3F200C00) == 0x38000000;
}

/* In the used part of one of the process's rooms. */
static bool
in_own_room(user_addr_t at)
{
	vm_map_t map = current_map();

	for (int r = 0; r < VM_MAP_A64E_ROOMS; r++) {
		if (map->a64e_room[r] != 0 && at >= map->a64e_room[r] && at < map->a64e_room[r] + map->a64e_used[r] * 4) {
			return true;
		}
	}
	return false;
}

/*
 * True: run the instruction at `pc` again. Either a stub page of the shared cache was dropped and
 * reads as zeros, and the library's stubs are written again from the copy, or the word was written
 * after this core fetched the old one.
 */
static bool
stub_again(user_addr_t pc, uint32_t i)
{
	struct stubbed *s;
	unsigned k;
	bool done = false, wait = false, cache;

	if (a64e_stubs == 0) {
		return false;
	}
	lck_mtx_lock(&stubs_lock);
	if (!in_cache(pc)) {
		user_addr_t to = pc + ((int64_t)((uint64_t)i << 38) >> 36);

		done = ours(i) && (in_own_room(pc) || ((i & 0xFC000000) == 0x14000000 && in_own_room(to)));
	} else if (knowns != 0 && (s = known_library(pc, false)) != NULL) {
		if (pc >= s->room) {
			k = (unsigned)(pc - s->room) / 4;
			if (k < s->used && s->copy[k] != 0) {
				if (i == 0) {
					arm64e_stubs_healed++;
					for (unsigned w = 0; w < s->used; w++) {
						if (s->copy[w] != 0) {
							(void)stub_word(s, w);
						}
					}
				}
				done = stub_word(s, k);
				if (!done && i == 0) {          /* its page is being read, see arm64e_compat_cache_begin() */
					done = wait = true;
				}
			}
		} else if ((i & 0xFC000000) == 0x14000000) {
			user_addr_t to = pc + ((int64_t)((uint64_t)i << 38) >> 36);

			done = to >= s->room && to < s->room + s->used * 4;
		}
	}
	lck_mtx_unlock(&stubs_lock);
	if (wait) {
		delay(1000);
	}
	if (done) {
		os_atomic_inc(&arm64e_stale, relaxed);
		__asm__ volatile ("dsb ish\n ic ialluis\n dsb ish\n isb");
	}
	(void)cache;
	return done;
}

/*
 * Without stubs_lock: entries are never removed, `copy` is never freed, `used` only grows, and
 * `room` changes only when the library is found at a new slide. *copy: the kernel's copy of the
 * words from `pc` on for the shared cache, whose page may have been dropped, else NULL.
 */
static bool
in_stub(user_addr_t pc, const uint32_t **copy)
{
	*copy = NULL;
	if (a64e_stubs == 0) {
		return false;
	}
	if (!in_cache(pc)) {
		return current_map()->a64e_room[0] != 0 && in_own_room(pc);
	}
	for (unsigned k = 0; k < knowns; k++) {
		if (pc >= known[k].room && pc < known[k].room + known[k].used * 4 && known[k].cache == cache_start()) {
			*copy = known[k].copy + (pc - known[k].room) / 4;
			return true;
		}
	}
	return false;
}

/*
 * Called before a signal handler, debugger or crash report sees the thread's state, which must not
 * show a PC in a stub. A thread at a load or store moves past the original instruction if the
 * access has been done, back to it if not. The rest of a row of SHA3 instructions is emulated.
 */
void
arm64e_out_of_stub(arm_saved_state_t *state)
{
	user_addr_t pc = get_saved_state_pc(state), at = pc;
	arm_neon_saved_state_t *ns = current_thread()->machine.uNeon;
	uint32_t w[LONGEST * 3 + 1];
	unsigned n = 0, k;
	bool access = false, first = false;
	const uint32_t *copy;

	if ((pc & 3) || !PSR64_IS_USER64(get_saved_state_cpsr(state)) || !in_stub(pc, &copy) || ns == NULL) {
		return;
	}
	do {
		if (n == sizeof(w) / 4 || (copy != NULL ? (w[n] = copy[n], 0) : copyin_atomic32(at, &w[n])) != 0 || !ours(w[n])) {
			return;                                 /* not a stub, or gone */
		}
		at += 4;
	} while ((w[n++] & 0xFC000000) != 0x14000000);
	at += -4 + ((int64_t)((uint64_t)w[n - 1] << 38) >> 36);         /* past the row */
	for (k = 0; k < n - 1; k++) {
		if ((w[k] & 0x3F200C00) == 0x38000000) {
			access = true;                          /* still to come */
		}
	}
	first = access;
	if (!first) {
		uint128_t *q = ns->ns_64.v.q;

		for (k = 0; k < n - 1; k++) {
			unsigned d = w[k] & 0x1F, a = w[k] >> 5 & 0x1F, b = w[k] >> 16 & 0x1F;
			const uint128_t ones = (uint128_t)1 << 64 | 1;

			if ((w[k] & 0xFFE0FC00) == 0x6E201C00) {
				q[d] = q[a] ^ q[b];
			} else if ((w[k] & 0xFFE0FC00) == 0x4E601C00) {
				q[d] = q[a] & ~q[b];
			} else if ((w[k] & 0xFFE0FC00) == 0x4EA01C00) {
				q[d] = q[a] | q[b];
			} else if ((w[k] & 0xFFFFFC00) == 0x4F415400) {
				q[d] = (q[a] & ~(ones << 63)) << 1;
			} else if ((w[k] & 0xFFFFFC00) == 0x6F414400) {
				q[d] = (q[d] & ~ones) | (q[a] >> 63 & ones);
			}
		}
	}
	if (!first) {
		/* The access may be done but not its barrier, which the thread now skips. */
		__builtin_arm_dmb(DMB_ISH);
	}
	set_user_saved_state_pc(state, first ? at - 4 : at);
	os_atomic_inc(&arm64e_stubs_left, relaxed);
}

/* A single step stopped in a stub: step on until the thread is past the row. */
bool
arm64e_step_in_stub(arm_saved_state_t *state)
{
	const uint32_t *copy;

	if (!in_stub(get_saved_state_pc(state), &copy)) {
		return false;
	}
	set_saved_state_cpsr(state, get_saved_state_cpsr(state) | PSR64_SS);
	return true;
}

/* a64e_stubs=2, for tests: zeros the stubs as a dropped page would. */
void arm64e_stubs_drop(void);
void
arm64e_stubs_drop(void)
{
	user_addr_t cache_now = cache_start();
	bool cache;

	if (a64e_stubs != 2) {
		return;
	}
	lck_mtx_lock(&stubs_lock);
	for (struct stubbed *s = known; s < known + knowns; s++) {
		for (unsigned w = 0; w < s->used && s->cache == cache_now; w++) {
			uint32_t is;

			if (s->copy[w] != 0 && copyin_atomic32(s->room + w * 4, &is) == 0) {
				(void)change(s->room + w * 4, s->copy[w], 0, &cache);
			}
		}
	}
	lck_mtx_unlock(&stubs_lock);
}

/* Fault at `at` in an emulated access. True: try again, or the exception was delivered. */
static bool
no_access(arm_saved_state_t *state, user_addr_t at, unsigned bytes, bool store)
{
	vm_map_t map = current_map();
	mach_exception_data_type_t codes[2];
	const vm_map_offset_t page = vm_map_trunc_page(at, vm_map_page_mask(map)), last = vm_map_trunc_page(at + bytes - 1, vm_map_page_mask(map));
	const vm_prot_t want = VM_PROT_READ | (store ? VM_PROT_WRITE : 0);
	kern_return_t kr = vm_fault(map, page, want, FALSE, VM_KERN_MEMORY_NONE, THREAD_ABORTSAFE, NULL, 0);

	if (kr == KERN_SUCCESS && last != page) {
		at = last;
		kr = vm_fault(map, last, want, FALSE, VM_KERN_MEMORY_NONE, THREAD_ABORTSAFE, NULL, 0);
	}
	if (kr == KERN_SUCCESS || kr == KERN_ABORTED) {
		return true;
	}
	/* For signal handlers: data abort from EL0, translation or permission fault, level 3. */
	set_saved_state_far(state, at);
	set_saved_state_esr(state, (uint64_t)ESR_EC_DABORT_EL0 << ESR_EC_SHIFT | 1u << 25 | (store ? 1u << 6 : 0) | (kr == KERN_PROTECTION_FAILURE ? 0xF : 0x7));
	codes[0] = kr;
	codes[1] = at;
	exception_triage(EXC_BAD_ACCESS, codes, 2);
	return true;
}

/* fjcvtzs: double to 32-bit integer, modulo 2^32. Z is set if the conversion was exact. */
static bool
emulate_fjcvtzs(arm_saved_state_t *state, uint32_t i)
{
	arm_neon_saved_state_t *ns = current_thread()->machine.uNeon;
	if ((i & 0xFFFFFC00) != 0x1E7E0000 || ns == NULL) {
		return false;
	}
	uint64_t v = (uint64_t)ns->ns_64.v.q[i >> 5 & 0x1F], whole = 0;
	uint64_t mantissa = (v & 0xFFFFFFFFFFFFFULL) | 1ULL << 52;
	int e = (int)(v >> 52 & 0x7FF) - 1023;
	bool negative = v >> 63, exact = false;

	if (v == 0) {
		exact = true;                                   /* but not -0 */
	} else if (e >= 0 && e <= 52) {
		whole = mantissa >> (52 - e);
		exact = (mantissa & ((1ULL << (52 - e)) - 1)) == 0 && whole <= (negative ? 0x80000000ULL : 0x7FFFFFFFULL);
	} else if (e > 52 && e < 84) {
		whole = mantissa << (e - 52);
	}
	if ((i & 0x1F) != 31) {
		set_user_saved_state_reg(state, i & 0x1F, (uint32_t)(negative ? 0 - whole : whole));
	}
	set_user_saved_state_cpsr(state, (get_saved_state_cpsr(state) & 0x0FFFFFFF) | (exact ? 0x40000000 : 0));
	return true;
}

/*
 * frint32z/x, frint64z/x: round to an integral value of 32 or 64 bits, toward zero (z) or in the
 * FPCR rounding mode (x). A value that does not fit gives -2^31 or -2^63. JavaScriptCore's JIT
 * emits frint32z without checking for it.
 */
static uint64_t
frint_one(uint64_t v, bool wide, unsigned bits, bool by_fpcr, uint32_t fpcr, uint32_t *fpsr)
{
	unsigned fraction = wide ? 52 : 23, top = wide ? 63 : 31, bias = wide ? 1023 : 127;
	uint64_t sign = v & 1ULL << top, size = v ^ sign, one = 1ULL << fraction;
	int e = (int)(size >> fraction) - (int)bias;
	uint64_t least = 1ULL << top | (uint64_t)(bias + bits - 1) << fraction;     /* -2^(bits - 1) */
	unsigned mode = by_fpcr ? fpcr >> 22 & 3 : 3;                               /* nearest, up, down, zero */

	if (e < (int)fraction && size != 0) {
		uint64_t mask = e < 0 ? 0 : (one << 1) - 1, whole, rest, half;
		if (e < 0) {
			/* below 1: what is left is 0 or 1 */
			bool more = mode == 0 ? e == -1 && (size & (one - 1)) != 0 : mode == 1 ? !sign : mode == 2 ? sign != 0 : false;
			*fpsr |= 1U << 4;
			return sign | (more ? (uint64_t)bias << fraction : 0);
		}
		mask = (1ULL << (fraction - (unsigned)e)) - 1;
		rest = size & mask;
		whole = size & ~mask;
		half = (mask + 1) >> 1;
		if (rest != 0) {
			bool odd = e == 0 ? true : (whole & (mask + 1)) != 0;       /* at e = 0 the 1 is the hidden one */
			bool more = mode == 0 ? rest > half || (rest == half && odd) : mode == 1 ? !sign : mode == 2 ? sign != 0 : false;
			size = whole + (more ? mask + 1 : 0);                       /* may carry into the exponent */
			e = (int)(size >> fraction) - (int)bias;
		}
		if (e < (int)bits - 1 || (sign | size) == least) {
			*fpsr |= rest != 0 ? 1U << 4 : 0;
			return sign | size;
		}
	} else if (size == 0 || e < (int)bits - 1 || v == least) {
		return v;
	}
	*fpsr |= 1;
	return least;
}

static bool
emulate_frint(uint32_t i)
{
	arm_neon_saved_state_t *ns = current_thread()->machine.uNeon;
	bool vector = (i & 0x9FBFEC00) == 0x0E21E800, wide = i >> 22 & 1;
	if ((!vector && (i & 0xFFBE7C00) != 0x1E284000) || ns == NULL || (vector && wide && !(i >> 30 & 1))) {
		return false;
	}
	unsigned bits = i >> (vector ? 12 : 16) & 1 ? 64 : 32, width = wide ? 64 : 32;
	unsigned lanes = !vector ? 1 : (i >> 30 & 1 ? 128 : 64) / width;
	uint128_t n = ns->ns_64.v.q[i >> 5 & 0x1F], d = 0;
	uint32_t fpsr = ns->ns_64.fpsr;

	for (unsigned lane = 0; lane < lanes; lane++) {
		uint64_t v = (uint64_t)(n >> (lane * width));
		d |= (uint128_t)frint_one(wide ? v : (uint32_t)v, wide, bits, i >> (vector ? 29 : 15) & 1, ns->ns_64.fpcr, &fpsr) << (lane * width);
	}
	ns->ns_64.v.q[i & 0x1F] = d;
	ns->ns_64.fpsr = fpsr;
	return true;
}

/* ldapur*, stlur*: 1 done, 2 try again or an exception is on its way, 0 neither. Little-endian only. */
static int
emulate_rcpc(arm_saved_state_t *state, uint32_t i)
{
	if ((i & 0x3F200C00) != 0x19000000) {
		return 0;
	}
	unsigned size = i >> 30, opc = i >> 22 & 3, rt = i & 0x1F, rn = i >> 5 & 0x1F, bytes = 1u << size;
	if ((opc == 2 && size == 3) || (opc == 3 && size >= 2)) {
		return 0;
	}
	int64_t offset = (int64_t)((uint64_t)i << 43) >> 55;
	user_addr_t at = VM_USER_STRIP_TBI((rn == 31 ? get_saved_state_sp(state) : get_saved_state_reg(state, rn)) + offset);
	uint64_t value = 0;

	/* Apple's processors take any address whose bytes lie within 16 aligned ones. */
	if ((at & 15) + bytes > 16) {
		mach_exception_data_type_t codes[2] = {EXC_ARM_DA_ALIGN, at};

		set_saved_state_far(state, at);
		set_saved_state_esr(state, (uint64_t)ESR_EC_DABORT_EL0 << ESR_EC_SHIFT | 1u << 25 | (opc == 0 ? 1u << 6 : 0) | 0x21);
		exception_triage(EXC_BAD_ACCESS, codes, 2);
		return 2;
	}
	if (opc == 0) {
		value = rt == 31 ? 0 : get_saved_state_reg(state, rt);
		__asm__ volatile ("dmb ish");
		bool stored = copyout_once(value, at, bytes) == 0;
		/* A later ldar must not pass this store. The return to user mode is no barrier. */
		__asm__ volatile ("dmb ish");
		return stored ? 1 : no_access(state, at, bytes, true) ? 2 : -1;
	}
	if (copyin_once(at, &value, bytes) != 0) {
		return no_access(state, at, bytes, false) ? 2 : -1;
	}
	__asm__ volatile ("dmb ish");
	if (opc >= 2) {
		unsigned up = 64 - 8 * bytes;
		value = (uint64_t)((int64_t)(value << up) >> up);
		if (opc == 3) {
			value = (uint32_t)value;
		}
	}
	if (rt != 31) {
		set_user_saved_state_reg(state, rt, value);
	}
	return 1;
}

/*
 * MRS and MSR of SSBS (speculative store bypass). The Cortex-A76 has the bit but not the
 * instructions (ID_AA64PFR1_EL1.SSBS is 1, not 2), while hw.optional.arm.FEAT_SSBS tells programs
 * 1. Exceptions save and restore the bit. With ssbs=0 it is never set. As on the M1, only the
 * lowest bit of the immediate counts.
 */
static bool
ssbs_of_program(arm_saved_state_t *state, uint32_t i)
{
	uint32_t cpsr = get_saved_state_cpsr(state);
	unsigned rt = i & 0x1F;
	bool on;

	if ((i & 0xFFFFFFE0) == 0xD53B42C0) {                   /* mrs xt, SSBS */
		if (rt != 31) {
			set_user_saved_state_reg(state, rt, cpsr & PSR64_SSBS_64);
		}
		return true;
	} else if ((i & 0xFFFFFFE0) == 0xD51B42C0) {            /* msr SSBS, xt */
		on = rt != 31 && (get_saved_state_reg(state, rt) & PSR64_SSBS_64) != 0;
	} else if ((i & 0xFFFFF0FF) == 0xD503403F) {            /* msr SSBS, #imm */
		on = (i >> 8 & 1) != 0;
	} else {
		return false;
	}
	set_user_saved_state_cpsr(state, (cpsr & ~(uint32_t)PSR64_SSBS_64) | (on ? bcm2712_ssbs : 0));
	return true;
}

/*
 * A core can keep trapping at a word that is already correct in memory. QEMU drops its translation
 * of the old word before the compare and swap in put(), and another core may translate the old word
 * in between; ic ialluis does not undo that, only a write to the word does. After TRIES consecutive
 * traps on one core the word is written again, under the same locks. On hardware this takes a core
 * delayed between the swap and its cache clean.
 */
#define TRIES 1000
static struct { user_addr_t pc; unsigned count; } tried[MAX_CPUS];

static void
written_again(user_addr_t pc, uint32_t i)
{
	unsigned cpu = (unsigned)cpu_number();                  /* preemption here only miscounts */
	bool cache;

	if (tried[cpu].pc != pc) {
		tried[cpu].pc = pc;
		tried[cpu].count = 0;
	}
	if (++tried[cpu].count >= TRIES) {
		tried[cpu].count = 0;
		if (change(pc, i, i, &cache)) {
			os_atomic_inc(&arm64e_again, relaxed);
		}
	}
}

bool
arm64e_compat_fixup(arm_saved_state_t *state)
{
	user_addr_t pc = get_saved_state_pc(state);
	uint32_t i, new;

	if (!PSR64_IS_USER64(get_saved_state_cpsr(state)) || (pc & 3) || copyin_atomic32(pc, &i) != 0) {
		return false;
	}
	/*
	 * copyin_atomic32() above: copyin() goes by bytes and could mix the old word with the new
	 * one.
	 */
	if (i == SHADOW_NOW && in_cache(pc)) {                                  /* for cbz w0, +0x18 */
		bool make = (uint32_t)get_saved_state_reg(state, 0) != 0 && shadow_now(get_saved_state_reg(state, SHADOW_WINDOW));
		add_saved_state_pc(state, make ? 4 : 0x18);
		return true;
	}
	if ((new = replacement(i)) != 0) {
		os_atomic_inc(&arm64e_traps, relaxed);
		if (i == PACDA_X16_X17 && software_compositor(pc)) {
			carry_out(state, i, new);
			return true;
		}
		if (replace_safely(pc, i, new)) {
			return true;
		}
		if (!is_ldra(i)) {
			carry_out(state, i, new);
			return true;
		}
	}
	if (is_ldra(i)) {                                       /* too far for a plain load, or it cannot be replaced */
		unsigned rt = i & 0x1F, rn = i >> 5 & 0x1F;
		user_addr_t at = (rn == 31 ? get_saved_state_sp(state) : get_saved_state_reg(state, rn)) + (int64_t)ldra_offset(i);
		uint64_t value;
		/* Atomic if aligned: another thread may be storing there. */
		if ((at & 7) ? copyin(VM_USER_STRIP_TBI(at), (char *)&value, sizeof(value)) != 0 : copyin_atomic64(VM_USER_STRIP_TBI(at), &value) != 0) {
			return no_access(state, VM_USER_STRIP_TBI(at), 8, false);
		}
		if (i & 0x800) {
			if (rn == 31) {
				set_saved_state_sp(state, at);
			} else {
				set_user_saved_state_reg(state, rn, at);
			}
		}
		if (rt != 31) {
			set_user_saved_state_reg(state, rt, value);
		}
		add_saved_state_pc(state, 4);
		os_atomic_inc(&arm64e_emulated, relaxed);
		return true;
	}
	if (ssbs_of_program(state, i)) {
		add_saved_state_pc(state, 4);
		return true;
	}
	if (((i & 0xFE000000) == 0xCE000000 || (i & 0x3F200C00) == 0x19000000) && row_to_stub(pc, i)) {
		return true;
	}
	if (emulate_vector(i)) {
		unsigned more = 0;

		add_saved_state_pc(state, 4);
		while (more < ROW - 1 && next_in_row(state)) {
			more++;
		}
		os_atomic_add(&arm64e_emulated, 1 + more, relaxed);
		os_atomic_add(&arm64e_kind[0], 1 + more, relaxed);
		if (more != 0) {
			os_atomic_add(&arm64e_in_rows, more, relaxed);
		}
		return true;
	}
	int rcpc = emulate_rcpc(state, i);
	if (rcpc == 2) {
		return true;
	}
	if (rcpc == 1 || emulate_fjcvtzs(state, i) || emulate_frint(i)) {
		os_atomic_inc(&arm64e_kind[(i & 0x3F200C00) != 0x19000000 ? 1 : (i >> 22 & 3) != 0 ? 2 : 3], relaxed);
		add_saved_state_pc(state, 4);
		os_atomic_inc(&arm64e_emulated, relaxed);
		return true;
	}
	if (stub_again(pc, i)) {
		return true;
	}
	if (already_replaced(i)) {
		os_atomic_inc(&arm64e_stale, relaxed);
		written_again(pc, i);
		__asm__ volatile ("dsb ish\n ic ialluis\n dsb ish\n isb");
		return true;
	}
	static uint32_t reports;
	if (os_atomic_inc_orig(&reports, relaxed) < 40) {
		printf("arm64e: no replacement for %08x at 0x%llx\n", i, (uint64_t)pc);
	}
	return false;
}

#if DEVELOPMENT || DEBUG
/*
 * Debugging aid: logs the registers of a user thread about to get an exception, and the code around
 * the PC and each return address. At most 40 reports.
 */
void
arm64e_compat_report(int exception, const int64_t *code, unsigned count)
{
	static uint32_t reports;
	arm_saved_state_t *state = find_user_regs(current_thread());
	uint64_t frame[2], at;
	uint32_t words[12];

	if (state == NULL || !PSR64_IS_USER64(get_saved_state_cpsr(state)) || os_atomic_inc_orig(&reports, relaxed) >= 40) {
		return;
	}
	printf("[user] exception %d code 0x%llx 0x%llx pc 0x%llx lr 0x%llx sp 0x%llx far 0x%llx esr 0x%llx\n", exception,
	    count > 0 ? code[0] : 0, count > 1 ? code[1] : 0, (uint64_t)get_saved_state_pc(state), (uint64_t)get_saved_state_lr(state),
	    (uint64_t)get_saved_state_sp(state), (uint64_t)get_saved_state_far(state), (uint64_t)get_saved_state_esr(state));
	for (unsigned r = 0; r < 29; r += 4) {
		printf("[user] x%u 0x%llx 0x%llx 0x%llx 0x%llx\n", r, (uint64_t)get_saved_state_reg(state, r),
		    (uint64_t)get_saved_state_reg(state, r + 1), (uint64_t)get_saved_state_reg(state, r + 2), (uint64_t)get_saved_state_reg(state, r + 3));
	}
	frame[0] = get_saved_state_fp(state);
	at = get_saved_state_pc(state);
	for (unsigned depth = 0; depth < 14; depth++) {
		if (copyin((at & ~3ULL) - 24, (char *)words, sizeof(words)) == 0) {
			printf("[user] code 0x%llx:", at);
			for (unsigned k = 0; k < 12; k++) {
				printf(" %08x", words[k]);
			}
			printf("\n");
		} else {
			printf("[user] code 0x%llx: unreadable\n", at);
		}
		if (depth == 0) {
			at = get_saved_state_lr(state);
			continue;
		}
		if (frame[0] == 0 || (frame[0] & 7) || copyin(frame[0], (char *)frame, sizeof(frame)) != 0 || frame[1] == 0) {
			break;
		}
		at = frame[1];
	}
}
#endif /* DEVELOPMENT || DEBUG */
