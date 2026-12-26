/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * Written by Alex Garcia, December 2026. Register offsets and bits: NetBSD's
 * sys/dev/ic/rng200reg.h and OpenBSD's sys/dev/fdt/bcm2711_rng.c.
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
#ifndef _BCM2712_RNG_H_
#define _BCM2712_RNG_H_

#include <stdbool.h>
#include <stdint.h>

/* Byte offsets of the 32-bit registers. */
#define BCM2712_RNG_REG_CONTROL		0x00u
#define BCM2712_RNG_REG_HEALTH		0x18u
#define BCM2712_RNG_REG_WORD		0x20u
#define BCM2712_RNG_REG_LEVEL		0x24u

#define BCM2712_RNG_CONTROL_ENABLE_MASK	0x00001fffu
#define BCM2712_RNG_CONTROL_ENABLED	0x00000001u

#define BCM2712_RNG_HEALTH_NIST_FAIL	0x00000020u
#define BCM2712_RNG_HEALTH_MASTER_FAIL	0x80000000u
#define BCM2712_RNG_HEALTH_FAIL_MASK	\
	(BCM2712_RNG_HEALTH_NIST_FAIL | BCM2712_RNG_HEALTH_MASTER_FAIL)

#define BCM2712_RNG_LEVEL_MASK		0x000000ffu

#define BCM2712_RNG_BLOCK_WORDS		4u

enum bcm2712_rng_result {
	BCM2712_RNG_READY,
	BCM2712_RNG_NOT_READY,
	BCM2712_RNG_FAILED,
};

typedef uint32_t (*bcm2712_rng_reg_read_t)(void *ctx, uint32_t offset);
typedef void (*bcm2712_rng_reg_write_t)(void *ctx, uint32_t offset, uint32_t value);

/* The caller serializes all calls that take the same state. */
struct bcm2712_rng {
	bcm2712_rng_reg_read_t reg_read;
	bcm2712_rng_reg_write_t reg_write;
	void *ctx;
	uint32_t words[BCM2712_RNG_BLOCK_WORDS];
	/* All zero until the first delivery; a zero block is never delivered. */
	uint32_t last[BCM2712_RNG_BLOCK_WORDS];
	uint32_t nwords;
	bool failed;
};

static inline void
bcm2712_rng_wipe(volatile uint32_t *words)
{
	for (uint32_t i = 0; i < BCM2712_RNG_BLOCK_WORDS; i++) {
		words[i] = 0;
	}
}

static inline void
bcm2712_rng_init(struct bcm2712_rng *rng, bcm2712_rng_reg_read_t reg_read,
    bcm2712_rng_reg_write_t reg_write, void *ctx)
{
	rng->reg_read = reg_read;
	rng->reg_write = reg_write;
	rng->ctx = ctx;
	bcm2712_rng_wipe(rng->words);
	bcm2712_rng_wipe(rng->last);
	rng->nwords = 0;
	rng->failed = false;
}

static inline bool
bcm2712_rng_health_ok(const struct bcm2712_rng *rng)
{
	uint32_t health = rng->reg_read(rng->ctx, BCM2712_RNG_REG_HEALTH);

	return (health & BCM2712_RNG_HEALTH_FAIL_MASK) == 0;
}

static inline bool
bcm2712_rng_healthy(const struct bcm2712_rng *rng)
{
	uint32_t control = rng->reg_read(rng->ctx, BCM2712_RNG_REG_CONTROL);

	if ((control & BCM2712_RNG_CONTROL_ENABLE_MASK) != BCM2712_RNG_CONTROL_ENABLED) {
		return false;
	}
	return bcm2712_rng_health_ok(rng);
}

static inline void
bcm2712_rng_stop(struct bcm2712_rng *rng)
{
	uint32_t control = rng->reg_read(rng->ctx, BCM2712_RNG_REG_CONTROL);

	control &= ~BCM2712_RNG_CONTROL_ENABLE_MASK;
	rng->reg_write(rng->ctx, BCM2712_RNG_REG_CONTROL, control);
}

static inline enum bcm2712_rng_result
bcm2712_rng_fail(struct bcm2712_rng *rng)
{
	rng->failed = true;
	bcm2712_rng_stop(rng);
	bcm2712_rng_wipe(rng->words);
	bcm2712_rng_wipe(rng->last);
	rng->nwords = 0;
	return BCM2712_RNG_FAILED;
}

static inline enum bcm2712_rng_result
bcm2712_rng_read(struct bcm2712_rng *rng, uint32_t out[BCM2712_RNG_BLOCK_WORDS])
{
	uint32_t ored = 0;
	uint32_t anded = UINT32_MAX;
	uint32_t changed = 0;

	if (rng->failed) {
		return BCM2712_RNG_FAILED;
	}

	while (rng->nwords < BCM2712_RNG_BLOCK_WORDS) {
		if (!bcm2712_rng_health_ok(rng)) {
			return bcm2712_rng_fail(rng);
		}
		if ((rng->reg_read(rng->ctx, BCM2712_RNG_REG_LEVEL) & BCM2712_RNG_LEVEL_MASK) == 0) {
			return BCM2712_RNG_NOT_READY;
		}
		/* Reading this register removes the word from the FIFO. */
		rng->words[rng->nwords] = rng->reg_read(rng->ctx, BCM2712_RNG_REG_WORD);
		rng->nwords++;
	}

	if (!bcm2712_rng_health_ok(rng)) {
		return bcm2712_rng_fail(rng);
	}

	for (uint32_t i = 0; i < BCM2712_RNG_BLOCK_WORDS; i++) {
		ored |= rng->words[i];
		anded &= rng->words[i];
		changed |= rng->words[i] ^ rng->last[i];
	}
	if (ored == 0 || anded == UINT32_MAX || changed == 0) {
		return bcm2712_rng_fail(rng);
	}

	for (uint32_t i = 0; i < BCM2712_RNG_BLOCK_WORDS; i++) {
		rng->last[i] = rng->words[i];
		out[i] = rng->words[i];
	}
	bcm2712_rng_wipe(rng->words);
	rng->nwords = 0;
	return BCM2712_RNG_READY;
}

#endif /* _BCM2712_RNG_H_ */
