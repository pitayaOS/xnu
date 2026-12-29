/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * First version: Tanuj Ravi Rao, September 2026, https://github.com/tansanrao/xnu.
 * Changed by Alex Garcia, December 2026; see CREDITS.md.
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
#include <arm64/bcm2712_entropy.h>
#include <pexpert/arm64/bcm2712_rng.h>
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/debug.h>
#include <corecrypto/cc.h>
#include <os/atomic_private.h>
#include <kern/misc_protos.h>
#include <libsa/string.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
LCK_GRP_DECLARE(rng_group, "bcm2712-entropy");
LCK_MTX_DECLARE(rng_lock, &rng_group);
static struct bcm2712_rng rng;
static _Atomic bool ready;
static uint8_t pending[64];
static unsigned used;
static uint64_t next_read, interval, empty_since;
static uint64_t batches;

uint64_t bcm2712_entropy_batches(void)
{
    lck_mtx_lock(&rng_lock);
    uint64_t value = batches;
    lck_mtx_unlock(&rng_lock);
    return value;
}

static uint32_t rng_read(void *cookie, unsigned offset)
{
    __asm__ volatile("dmb sy" ::: "memory");
    uint32_t value = *(volatile uint32_t *)((uintptr_t)cookie + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return value;
}
static void rng_write(void *cookie, unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)((uintptr_t)cookie + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void bcm2712_entropy_start(void)
{
    vm_offset_t base = ml_io_map(0x107d208000ULL, 0x28);
    if (!base) {
        printf("BCM2712 RNG200: not mapped, not used\n");
        return;
    }
    bcm2712_rng_init(&rng, rng_read, rng_write, (void *)base);
    /* Preserve loader initialization and latched health faults; never reset here. */
    if (!bcm2712_rng_healthy(&rng)) {
        printf("BCM2712 RNG200: not running or not healthy, not used\n");
        return;
    }
    clock_interval_to_absolutetime_interval(1, NSEC_PER_SEC, &interval);
    os_atomic_store(&ready, true, release);
    printf("BCM2712 entropy: RNG200 runtime source ready\n");
}

/* Called with rng_lock held. The kernel goes on with the loader's seed and interrupt timing. */
static void rng_give_up(const char *why)
{
    cc_clear(sizeof(pending), pending);
    used = 0;
    os_atomic_store(&ready, false, release);
    printf("BCM2712 RNG200: %s, not used any more\n", why);
}

int bcm2712_entropy_read(uint8_t seed[64])
{
    if (!os_atomic_load(&ready, acquire) || !lck_mtx_try_lock(&rng_lock)) return 0;
    uint64_t now = mach_absolute_time();
    if (now < next_read) { lck_mtx_unlock(&rng_lock); return 0; }
    uint32_t block[4] = {0};
    while (used < sizeof(pending)) {
        enum bcm2712_rng_result result = bcm2712_rng_read(&rng, block);
        if (result == BCM2712_RNG_FAILED) {
            cc_clear(sizeof(block), block);
            rng_give_up("health test failed");
            lck_mtx_unlock(&rng_lock);
            return 0;
        }
        if (result == BCM2712_RNG_NOT_READY) break;
        memcpy(pending + used, block, sizeof(block));
        used += sizeof(block);
    }
    int complete = used == sizeof(pending);
    if (complete) {
        memcpy(seed, pending, sizeof(pending));
        cc_clear(sizeof(pending), pending);
        used = 0;
        next_read = now + interval;
        batches++;
        empty_since = 0;
    }
    if (!complete) {
        if (!empty_since) empty_since = now;
        else if (now - empty_since > 5 * interval) {
            cc_clear(sizeof(block), block);
            bcm2712_rng_stop(&rng);
            rng_give_up("no data for 5 s");
            lck_mtx_unlock(&rng_lock);
            return 0;
        }
    }
    cc_clear(sizeof(block), block);
    lck_mtx_unlock(&rng_lock);
    return complete;
}
