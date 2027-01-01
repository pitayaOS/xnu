/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * The guest's memory: second-stage tables with 16 KB pages, and the program's pages behind them.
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

/*
 * "map" makes a second mapping of the program's memory, in a vm_map that belongs to the machine. So the guest keeps the
 * memory even if the program unmaps it on its own side. A page is brought in when the guest touches it or a neighbour for the first time, and
 * from then on it is held fixed (a UPL with UPL_SET_IO_WIRE, as for a device that writes to memory by itself) until
 * "unmap" or the end of the machine. A guest so takes what it has used, not what it has been given; nothing is paged out.
 */

#include <mach/vm_statistics.h>
#include <mach/mach_vm.h>
#include <mach/memory_object_types.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/kalloc.h>
#include <vm/pmap.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_pageout_xnu.h>
#include <arm/caches_internal.h>
#include <arm/pmap/pmap_data.h>
#include <arm64/proc_reg.h>
#include <arm64/hv/hv_vm.h>
#include <arm64/hv/hv_space.h>
#include <arm64/hv/hv_vcpu.h>

extern int ubc_upl_commit(upl_t);

bool hv_check_is_on = false;                         /* kern.hv.check: the pages that guests have are watched */
#if DEVELOPMENT || DEBUG
int hv_clean = 1;                                    /* kern.hv.clean: 0 leaves out the write-back, so that a test can see what it is for */
#else
#define hv_clean 1
#endif

#define S2_PAGE_SHIFT  14
#define S2_PAGE_SIZE   (1ULL << S2_PAGE_SHIFT)
#define S2_PAGE_MASK   (S2_PAGE_SIZE - 1)
#define S2_LEAF_SHIFT  25                            /* one third-level table: 32 MB */
#define S2_ENTRIES     (1U << (HV_IPA_BITS - S2_LEAF_SHIFT))
_Static_assert(S2_ENTRIES * sizeof(uint64_t) == S2_PAGE_SIZE, "the root is one page");
_Static_assert(PAGE_MAX_SHIFT == S2_PAGE_SHIFT, "16 KB pages");

#define S2_TABLE       0x3ULL
#define S2_PAGE        0x3ULL
#define S2_WRITEBACK   (0xfULL << 2)
#define S2_READ        (1ULL << 6)
#define S2_WRITE       (1ULL << 7)
#define S2_INNER       (3ULL << 8)
#define S2_ACCESSED    (1ULL << 10)
#define S2_NO_EXECUTE  (1ULL << 54)
#define S2_ADDRESS     0x0000ffffffffc000ULL
#define S2_RIGHTS      (S2_READ | S2_WRITE | S2_NO_EXECUTE)
/*
 * For software. An entry with it belongs to the guest; without S2_PAGE the page has not been touched yet, and the
 * processor only sees that the entry is not valid.
 */
#define S2_MAPPED      (1ULL << 55)
#define IS_VALID(e)    (((e) & S2_PAGE) == S2_PAGE)

#define VTCR_16_KB_FROM_LEVEL_2 \
	((64ULL - HV_IPA_BITS) |                     /* T0SZ */ \
	(1ULL << 6) |                                /* SL0: start at the second level */ \
	(1ULL << 8) | (1ULL << 10) | (3ULL << 12) |  /* tables: write-back, inner shareable */ \
	(2ULL << 14) |                               /* TG0: 16 KB */ \
	(1ULL << 31))                                /* always 1 */

#define CHUNK_PAGES 32U                              /* brought in together: 512 KB */
#define CHUNK_SIZE  (CHUNK_PAGES * S2_PAGE_SIZE)

/* Pages that are held fixed: up to one chunk. */
struct hv_hold {
	SLIST_ENTRY(hv_hold) link;
	upl_t                upl;
	uint32_t             first;                  /* page in the chunk */
	uint32_t             count;
	uint32_t             in_use;                 /* one bit for each page of the chunk that the guest has from here */
};
SLIST_HEAD(hv_chunk, hv_hold);

/* A part of the program's memory, mapped in one go. */
struct hv_region {
	LIST_ENTRY(hv_region) link;
	mach_vm_address_t     here;                  /* the address in vm->memory */
	uint64_t              ipa;
	uint64_t              size;
	uint64_t              pages;                 /* still the guest's, one bit in "mapped" for each */
	bitmap_t             *mapped;                /* after "unmap" and "map" a page can belong to a newer region */
	struct hv_chunk      *chunks;
};

/* Of all machines together. */
static uint64_t _Atomic held_pages;                  /* kern.hv.held_pages */
static uint64_t held_pages_limit;                    /* the rest of the system needs memory that can be paged out */
static uint64_t _Atomic mapped_bytes;
static uint64_t mapped_bytes_limit;                  /* and the tables cost something, too */

#define VMIDS 256                                    /* 0 is the Mac's own */
static bitmap_t vmids[BITMAP_LEN(VMIDS)];
static LCK_MTX_DECLARE(vmid_lock, &hv_lck_grp);

void
hv_space_startup(void)
{
	bitmap_full(vmids, VMIDS);                   /* set: free */
	bitmap_clear(vmids, 0);
	held_pages_limit = atop(max_mem / 2);
	mapped_bytes_limit = max_mem * 2;
}

uint64_t
hv_space_vtcr(void)
{
	uint64_t pa_range = __builtin_arm_rsr64("ID_AA64MMFR0_EL1") & 0xf;
	return VTCR_16_KB_FROM_LEVEL_2 | (MIN(pa_range, 5) << 16);
}

uint64_t
hv_space_held_pages(void)
{
	return os_atomic_load(&held_pages, relaxed);
}

/*
 * How many valid entries of guests lead to each page of memory. The kernel's own checks do not know the guests' tables: a
 * page that is free while a guest can still write to it would only be noticed by the damage. With this the kernel stops
 * at the moment when such a page becomes free (vm_page_free_queue_enter()).
 */
static uint32_t *_Atomic entries_to;
static uint64_t _Atomic entries;                     /* kern.hv.entries: of all guests, 0 when there are none */

/* Without the memory for it there are no machines: false. */
static bool
check_startup(void)
{
	vm_offset_t counts = 0;

	lck_mtx_lock(&vmid_lock);
	if (os_atomic_load(&entries_to, relaxed) == NULL && kmem_alloc(kernel_map, &counts,
	    round_page(atop(vm_last_phys - vm_first_phys) * sizeof(uint32_t)), KMA_KOBJECT | KMA_ZERO | KMA_DATA_SHARED, VM_KERN_MEMORY_HV) == KERN_SUCCESS) {
		os_atomic_store(&entries_to, (uint32_t *)counts, release);
		hv_check_is_on = true;
	}
	lck_mtx_unlock(&vmid_lock);
	return hv_check_is_on;
}

/* "change" is 1 before an entry becomes valid, and -1 after it is gone. */
static void
check_entry(uint64_t entry, int change)
{
	uint32_t *counts = os_atomic_load(&entries_to, acquire);
	pmap_paddr_t pa = entry & S2_ADDRESS;

	if (counts == NULL) {
		return;
	}
	if (pa < vm_first_phys || pa >= vm_last_phys) {
		panic("hypervisor: a guest has 0x%llx, which is not memory of the kernel's", (uint64_t)pa);
	}
	uint32_t before = os_atomic_add_orig(&counts[atop(pa - vm_first_phys)], (uint32_t)change, relaxed);
	if (change < 0 && before == 0) {
		panic("hypervisor: page 0x%llx taken from guests once too often", (uint64_t)pa);
	}
	os_atomic_add(&entries, (uint64_t)(int64_t)change, relaxed);
}

void
hv_check_free_page(ppnum_t page)
{
	uint32_t *counts = os_atomic_load(&entries_to, acquire);
	pmap_paddr_t pa = ptoa(page);

	if (__improbable(counts != NULL && pa >= vm_first_phys && pa < vm_last_phys &&
	    os_atomic_load(&counts[atop(pa - vm_first_phys)], relaxed) != 0)) {
		panic("hypervisor: page 0x%llx becomes free, and a guest still has it", (uint64_t)pa);
	}
}

uint64_t
hv_space_entries(void)
{
	return os_atomic_load(&entries, relaxed);
}

static inline uint32_t
vmid_of(hv_vm_t *vm)
{
	return (uint32_t)(vm->vttbr >> 48);
}

static vm_offset_t
table_alloc(void)
{
	vm_offset_t table = 0;
	kern_return_t kr = kmem_alloc(kernel_map, &table, S2_PAGE_SIZE, KMA_KOBJECT | KMA_ZERO, VM_KERN_MEMORY_HV);
	return kr == KERN_SUCCESS ? table : 0;
}

static void
flush(hv_vm_t *vm)
{
	hv_flush_tlb(vm->vttbr, hv_space_vtcr(), HV_HCR_TLB);
}

hv_return_t
hv_space_create_default(hv_vm_t *vm, const hv_vm_create_t *args)
{
	if (args->granule != S2_PAGE_SIZE && args->granule != 0) {
		return HV_UNSUPPORTED;
	}
	uint64_t end;
	if (os_add_overflow(args->min_ipa, args->ipa_size, &end) || args->ipa_size == 0 ||
	    end > (1ULL << HV_IPA_BITS) || ((args->min_ipa | args->ipa_size) & S2_PAGE_MASK)) {
		return HV_BAD_ARGUMENT;
	}

	if (!check_startup()) {
		return HV_NO_RESOURCES;
	}
	lck_mtx_lock(&vmid_lock);
	int vmid = bitmap_first(vmids, VMIDS);
	if (vmid >= 0) {
		bitmap_clear(vmids, vmid);
	}
	lck_mtx_unlock(&vmid_lock);
	if (vmid < 0) {
		return HV_NO_RESOURCES;
	}

	LIST_INIT(&vm->regions);
	vm->ipa_end = end;
	vm->vttbr = (uint64_t)vmid << 48;
	vm->root = (uint64_t *)table_alloc();
	vm->leaf = (vm_offset_t *)table_alloc();     /* not a table of the processor, but just as large */
	if (vm->root == NULL || vm->leaf == NULL) {
		hv_space_destroy(vm);
		return HV_NO_RESOURCES;
	}
	vm->vttbr |= kvtophys((vm_offset_t)vm->root);
	/* Room for parts that are mapped anew while older ones are still held. */
	vm->memory = vm_map_create_options(pmap_create_options(current_task()->ledger, 0, PMAP_CREATE_64BIT),
	    S2_PAGE_SIZE, 4ULL << HV_IPA_BITS, VM_MAP_CREATE_DEFAULT);
	return HV_SUCCESS;
}

static uint32_t
chunk_count(struct hv_region *region)
{
	return (uint32_t)((region->size + CHUNK_SIZE - 1) / CHUNK_SIZE);
}

static void
hold_free(struct hv_hold *hold)
{
	ubc_upl_commit(hold->upl);
	os_atomic_sub(&held_pages, hold->count, relaxed);
	kfree_type(struct hv_hold, hold);
}

/* No TLB has any of its pages any more. */
static void
region_free(hv_vm_t *vm, struct hv_region *region)
{
	struct hv_hold *hold;

	LIST_REMOVE(region, link);
	for (uint32_t i = 0; region->chunks != NULL && i < chunk_count(region); i++) {
		while ((hold = SLIST_FIRST(&region->chunks[i])) != NULL) {
			SLIST_REMOVE_HEAD(&region->chunks[i], link);
			hold_free(hold);
		}
	}
	(void)mach_vm_deallocate(vm->memory, region->here, region->size);
	os_atomic_sub(&mapped_bytes, region->size, relaxed);
	if (region->chunks != NULL) {
		kfree_type(struct hv_chunk, chunk_count(region), region->chunks);
	}
	if (region->mapped != NULL) {
		kfree_data(region->mapped, BITMAP_SIZE(region->size >> S2_PAGE_SHIFT));
	}
	kfree_type(struct hv_region, region);
}

/* No processor of this machine can run any more. */
void
hv_space_destroy(hv_vm_t *vm)
{
	struct hv_region *region, *next;

	if (vm->root != NULL) {
		bzero(vm->root, S2_PAGE_SIZE);
		flush(vm);
		for (uint32_t i = 0; vm->leaf != NULL && i < S2_ENTRIES; i++) {
			for (uint32_t j = 0; vm->leaf[i] != 0 && j < S2_ENTRIES; j++) {
				uint64_t entry = ((volatile uint64_t *)vm->leaf[i])[j];
				if (IS_VALID(entry)) {
					check_entry(entry, -1);
				}
			}
		}
	}
	LIST_FOREACH_SAFE(region, &vm->regions, link, next) {
		region_free(vm, region);
	}
	if (vm->memory != NULL) {
		vm_map_deallocate(vm->memory);
	}
	if (vm->leaf != NULL) {
		for (uint32_t i = 0; i < S2_ENTRIES; i++) {
			if (vm->leaf[i] != 0) {
				kmem_free(kernel_map, vm->leaf[i], S2_PAGE_SIZE);
			}
		}
		kmem_free(kernel_map, (vm_offset_t)vm->leaf, S2_PAGE_SIZE);
	}
	if (vm->root != NULL) {
		kmem_free(kernel_map, (vm_offset_t)vm->root, S2_PAGE_SIZE);
	}
	lck_mtx_lock(&vmid_lock);
	bitmap_set(vmids, vmid_of(vm));
	lck_mtx_unlock(&vmid_lock);
}

/* The entry for a page of the guest. NULL: there is no table, and "make" is not set or there is no memory for it. */
static volatile uint64_t *
entry_at(hv_vm_t *vm, uint64_t ipa, bool make)
{
	uint32_t i = (uint32_t)(ipa >> S2_LEAF_SHIFT);

	if (vm->leaf[i] == 0) {
		vm_offset_t table = make ? table_alloc() : 0;
		if (table == 0) {
			return NULL;
		}
		vm->leaf[i] = table;
		__builtin_arm_dsb(DSB_ISHST);        /* the empty table before the entry that points to it */
		os_atomic_store(&vm->root[i], kvtophys(table) | S2_TABLE, relaxed);
	}
	return (volatile uint64_t *)vm->leaf[i] + ((ipa >> S2_PAGE_SHIFT) & (S2_ENTRIES - 1));
}

static uint64_t
rights(hv_memory_flags_t flags)
{
	return ((flags & HV_MEMORY_READ) ? S2_READ : 0) | ((flags & HV_MEMORY_WRITE) ? S2_WRITE : 0) |
	       ((flags & HV_MEMORY_EXEC) ? 0 : S2_NO_EXECUTE);
}

static hv_return_t
check(hv_vm_t *vm, const hv_vm_map_item_t *item, bool with_uva)
{
	uint64_t end;

	if (item->space != HV_VM_SPACE_DEFAULT) {
		return HV_UNSUPPORTED;
	}
	if (((item->ipa | item->size | (with_uva ? item->uva : 0)) & S2_PAGE_MASK) || (item->flags & ~7ULL) ||
	    os_add_overflow(item->ipa, item->size, &end) || end > vm->ipa_end ||
	    (with_uva && os_add_overflow(item->uva, item->size, &end))) {
		return HV_BAD_ARGUMENT;
	}
	return HV_SUCCESS;
}

/* Goes through those pages of the range ipa to end that this region has in the guest; "at" is to start with ipa. */
static volatile uint64_t *
next_entry(hv_vm_t *vm, struct hv_region *region, uint64_t *at, uint64_t end)
{
	end = MIN(end, region->ipa + region->size);
	for (*at = MAX(*at, region->ipa); *at < end; *at += S2_PAGE_SIZE) {
		if (bitmap_test(region->mapped, (uint)((*at - region->ipa) >> S2_PAGE_SHIFT))) {
			return entry_at(vm, *at, false);
		}
	}
	return NULL;
}

/* Takes a range away from the guest, and gives back the pages of which nothing is left. */
static void
unmap_locked(hv_vm_t *vm, uint64_t ipa, uint64_t size)
{
	struct hv_region *region, *next;
	struct hv_hold *hold, *next_hold;
	volatile uint64_t *entry;
	bool had_page = false;

	LIST_FOREACH(region, &vm->regions, link) {
		for (uint64_t at = ipa; (entry = next_entry(vm, region, &at, ipa + size)) != NULL; at += S2_PAGE_SIZE) {
			uint32_t page = (uint32_t)((at - region->ipa) >> S2_PAGE_SHIFT);
			if (IS_VALID(*entry)) {
				had_page = true;
				SLIST_FOREACH(hold, &region->chunks[page / CHUNK_PAGES], link) {
					hold->in_use &= ~(1U << (page % CHUNK_PAGES));
				}
			}
			uint64_t before = *entry;
			*entry = 0;
			if (IS_VALID(before)) {
				check_entry(before, -1);
			}
			bitmap_clear(region->mapped, page);
			region->pages--;
		}
	}
	if (had_page) {
		flush(vm);
	}
	LIST_FOREACH_SAFE(region, &vm->regions, link, next) {
		if (region->pages == 0) {
			region_free(vm, region);
			continue;
		}
		if (!had_page || region->ipa >= ipa + size || region->ipa + region->size <= ipa) {
			continue;
		}
		uint64_t from = MAX(ipa, region->ipa) - region->ipa, to = MIN(ipa + size, region->ipa + region->size) - region->ipa;
		for (uint64_t i = from / CHUNK_SIZE; i <= (to - 1) / CHUNK_SIZE; i++) {
			SLIST_FOREACH_SAFE(hold, &region->chunks[i], link, next_hold) {
				if (hold->in_use == 0) {
					SLIST_REMOVE(&region->chunks[i], hold, hv_hold, link);
					hold_free(hold);
				}
			}
		}
	}
}

/*
 * What counts is not how the program has protected the memory right now, but the most that it could ever allow itself: as
 * with Apple, that has to be reading and writing, whatever the guest gets. So "protect" can give the guest every right
 * later.
 */
hv_return_t
hv_space_map(hv_vm_t *vm, const hv_vm_map_item_t *item)
{
	hv_return_t ret = check(vm, item, true);

	if (ret != HV_SUCCESS) {
		return ret;
	}
	if (item->size == 0) {
		return HV_ERROR;
	}
	if (os_atomic_add(&mapped_bytes, item->size, relaxed) > mapped_bytes_limit) {
		os_atomic_sub(&mapped_bytes, item->size, relaxed);
		return HV_NO_RESOURCES;
	}
	vm_prot_ut current = VM_PROT_NONE, maximum = VM_PROT_READ | VM_PROT_WRITE;
	mach_vm_offset_ut here = 0;
	kern_return_t kr = mach_vm_remap_new_kernel(vm->memory, &here, item->size, 0,
	    VM_MAP_KERNEL_FLAGS_ANYWHERE(), current_map(), item->uva, FALSE, &current, &maximum,
	    VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		os_atomic_sub(&mapped_bytes, item->size, relaxed);
		return kr == KERN_NO_SPACE || kr == KERN_RESOURCE_SHORTAGE ? HV_NO_RESOURCES : HV_ERROR;
	}
	if (mach_vm_protect(vm->memory, here, item->size, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
		(void)mach_vm_deallocate(vm->memory, here, item->size);
		os_atomic_sub(&mapped_bytes, item->size, relaxed);
		return HV_ERROR;
	}

	struct hv_region *region = kalloc_type(struct hv_region, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	region->here = here;
	region->ipa = item->ipa;
	region->size = item->size;
	/* These two grow with the size, which the program chooses: they may fail. */
	region->mapped = kalloc_data(BITMAP_SIZE(item->size >> S2_PAGE_SHIFT), Z_WAITOK | Z_ZERO);
	region->chunks = kalloc_type(struct hv_chunk, chunk_count(region), Z_WAITOK | Z_ZERO);
	if (region->mapped == NULL || region->chunks == NULL) {
		ret = HV_NO_RESOURCES;
	}

	lck_mtx_lock(vm->mtx);
	/* All of it has to be free, and the tables have to be there. */
	for (uint64_t offset = 0; ret == HV_SUCCESS && offset < item->size; offset += S2_PAGE_SIZE) {
		volatile uint64_t *entry = entry_at(vm, item->ipa + offset, true);
		if (entry == NULL) {
			ret = HV_NO_RESOURCES;
		} else if (*entry != 0) {
			ret = HV_ERROR;
		}
	}
	LIST_INSERT_HEAD(&vm->regions, region, link);
	if (ret != HV_SUCCESS) {
		region_free(vm, region);
	} else {
		for (uint64_t offset = 0; offset < item->size; offset += S2_PAGE_SIZE) {
			*entry_at(vm, item->ipa + offset, false) = S2_MAPPED | rights(item->flags);
			bitmap_set(region->mapped, (uint)(offset >> S2_PAGE_SHIFT));
			region->pages++;
		}
	}
	lck_mtx_unlock(vm->mtx);
	return ret;
}

/* Out of the caches: a guest that runs without its MMU reads and writes past them. */
static void
clean_page(uint64_t entry)
{
	if (hv_clean) {
		FlushPoC_DcacheRegion((vm_offset_t)phystokv(entry & S2_ADDRESS), S2_PAGE_SIZE);
	}
}

/* Holds the pages from "first" on, up to the end of the chunk. Less, if the program's memory is made of pieces. */
static struct hv_hold *
hold_pages(hv_vm_t *vm, struct hv_region *region, uint64_t chunk, uint32_t first)
{
	uint64_t offset = chunk * CHUNK_SIZE + first * S2_PAGE_SIZE;
	upl_size_t size = (upl_size_t)(MIN((chunk + 1) * CHUNK_SIZE, region->size) - offset);
	upl_control_flags_t control = UPL_SET_INTERNAL | UPL_SET_IO_WIRE;
	unsigned int count = 0;
	upl_t upl = UPL_NULL;

	kern_return_t kr = vm_map_create_upl(vm->memory, region->here + offset, &size, &upl, NULL, &count, &control,
	    VM_KERN_MEMORY_HV);
	if (kr != KERN_SUCCESS || upl == UPL_NULL) {
		return NULL;
	}
	struct hv_hold *hold = kalloc_type(struct hv_hold, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	hold->upl = upl;
	hold->first = first;
	hold->count = (uint32_t)(size >> S2_PAGE_SHIFT);
	os_atomic_add(&held_pages, hold->count, relaxed);
	return hold;
}

/*
 * The guest has touched a page that has no valid entry. HV_SUCCESS: now it has one. HV_ERROR: the page is not the guest's
 * or cannot be read, so the fault is the program's business.
 */
hv_return_t
hv_space_fault(hv_vm_t *vm, uint64_t ipa)
{
	hv_return_t ret = HV_ERROR;
	struct hv_region *region;

	if (ipa >= vm->ipa_end) {
		return HV_ERROR;
	}
	lck_mtx_lock(vm->mtx);
	volatile uint64_t *entry = entry_at(vm, ipa, false);
	if (entry == NULL || *entry == 0) {
		goto done;
	}
	if (IS_VALID(*entry)) {                      /* another processor was faster */
		ret = HV_SUCCESS;
		goto done;
	}
	LIST_FOREACH(region, &vm->regions, link) {
		if (ipa >= region->ipa && ipa < region->ipa + region->size &&
		    bitmap_test(region->mapped, (uint)((ipa - region->ipa) >> S2_PAGE_SHIFT))) {
			break;
		}
	}
	assert(region != NULL);
	if (os_atomic_load(&held_pages, relaxed) + CHUNK_PAGES > held_pages_limit) {
		ret = HV_NO_RESOURCES;
		goto done;
	}

	uint64_t chunk = (ipa - region->ipa) / CHUNK_SIZE;
	uint32_t wanted = (uint32_t)(((ipa - region->ipa) >> S2_PAGE_SHIFT) % CHUNK_PAGES);
	/* If some of the chunk is there already, or it is made of pieces, only from the wanted page on. */
	uint32_t first = SLIST_EMPTY(&region->chunks[chunk]) ? 0 : wanted;
	struct hv_hold *hold = hold_pages(vm, region, chunk, first);
	if (first != wanted && (hold == NULL || hold->first + hold->count <= wanted)) {
		if (hold != NULL) {
			hold_free(hold);
		}
		hold = hold_pages(vm, region, chunk, wanted);
	}
	if (hold == NULL) {
		goto done;
	}

	upl_page_info_t *pages = UPL_GET_INTERNAL_PAGE_LIST(hold->upl);
	uint64_t base = region->ipa + chunk * CHUNK_SIZE;
	bool code = false;
	for (uint32_t i = hold->first; i < hold->first + hold->count; i++) {
		if (!bitmap_test(region->mapped, (uint)(chunk * CHUNK_PAGES + i))) {
			continue;                    /* unmapped since, or another region's by now */
		}
		entry = entry_at(vm, base + i * S2_PAGE_SIZE, false);
		ppnum_t page = upl_phys_page(pages, (int)(i - hold->first));
		if (IS_VALID(*entry) || page == 0) {
			continue;
		}
		if (ptoa(page) < vm_first_phys || ptoa(page) >= vm_last_phys) {
			continue;                    /* a device that the program has mapped, or memory that is not the kernel's: not for guests */
		}
		uint64_t valid = ptoa(page) | S2_PAGE | S2_WRITEBACK | S2_INNER | S2_ACCESSED | S2_MAPPED | (*entry & S2_RIGHTS);
		clean_page(valid);
		code |= !(valid & S2_NO_EXECUTE);
		hold->in_use |= 1U << i;
		check_entry(valid, 1);
		*entry = valid;
		if (i == wanted) {
			ret = HV_SUCCESS;
		}
	}
	if (code) {
		InvalidatePoU_Icache();
	}
	__builtin_arm_dsb(DSB_ISHST);
	__builtin_arm_isb(ISB_SY);
	if (hold->in_use == 0) {
		hold_free(hold);
	} else {
		SLIST_INSERT_HEAD(&region->chunks[chunk], hold, link);
	}
done:
	lck_mtx_unlock(vm->mtx);
	return ret;
}

hv_return_t
hv_space_unmap(hv_vm_t *vm, const hv_vm_map_item_t *item)
{
	hv_return_t ret = check(vm, item, false);

	if (ret == HV_SUCCESS) {
		lck_mtx_lock(vm->mtx);
		unmap_locked(vm, item->ipa, item->size);
		lck_mtx_unlock(vm->mtx);
	}
	return ret;
}

hv_return_t
hv_space_protect(hv_vm_t *vm, const hv_vm_map_item_t *item)
{
	hv_return_t ret = check(vm, item, false);
	struct hv_region *region;
	uint64_t found = 0;

	if (ret != HV_SUCCESS) {
		return ret;
	}
	lck_mtx_lock(vm->mtx);
	/* All of it has to be mapped. */
	for (int pass = 0; pass < 2 && ret == HV_SUCCESS; pass++) { /* count, then change */
		LIST_FOREACH(region, &vm->regions, link) {
			volatile uint64_t *entry;
			uint64_t end = item->ipa + item->size;
			for (uint64_t at = item->ipa; (entry = next_entry(vm, region, &at, end)) != NULL; at += S2_PAGE_SIZE) {
				if (pass == 1) {
					*entry = (*entry & ~S2_RIGHTS) | rights(item->flags);
				} else {
					found += S2_PAGE_SIZE;
				}
			}
		}
		if (ret == HV_SUCCESS && pass == 0 && found != item->size) {
			ret = HV_ERROR;
		}
	}
	if (ret == HV_SUCCESS) {
		flush(vm);
	}
	lck_mtx_unlock(vm->mtx);
	return ret;
}

/*
 * A guest that runs without its MMU reads and writes past the caches; Apple's processors can force it through them
 * (HCR_EL2.FWB), this one cannot. hv_space_fault() has written back each page when it came. This is for a processor that
 * the program starts anew without its MMU, after it may have written to pages that are there already: a restart.
 */
void
hv_space_clean(hv_vm_t *vm)
{
	lck_mtx_lock(vm->mtx);
	for (uint32_t i = 0; i < S2_ENTRIES; i++) {
		for (uint32_t j = 0; vm->leaf[i] != 0 && j < S2_ENTRIES; j++) {
			uint64_t entry = ((volatile uint64_t *)vm->leaf[i])[j];
			if (IS_VALID(entry)) {
				clean_page(entry);
			}
		}
	}
	InvalidatePoU_Icache();
	lck_mtx_unlock(vm->mtx);
}
