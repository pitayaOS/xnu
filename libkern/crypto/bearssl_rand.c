/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * First version: Tanuj Ravi Rao, September 2026, https://github.com/tansanrao/xnu; see CREDITS.md.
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
#include <sys/types.h>
#include <libkern/crypto/rand.h>
#include <sys/random.h>
#include <corecrypto/cc.h>
#include <kern/debug.h>
#include <string.h>
#include "bearssl_backend.h"

_Static_assert(sizeof(struct bearssl_drbg) <= CRYPTO_RANDOM_MAX_CTX_SIZE,
    "BearSSL kmem context exceeds the libkern ABI");

int
cc_rand_generate(void *out, size_t outlen)
{
	if (!crypto_init) {
		return -1;
	}
	uint8_t *bytes = out;
	while (outlen != 0) {
		unsigned int count = (unsigned int)(outlen > UINT32_MAX ? UINT32_MAX : outlen);
		read_random(bytes, count);
		bytes += count;
		outlen -= count;
	}
	return 0;
}

int
random_buf(void *buf, size_t buflen)
{
	return cc_rand_generate(buf, buflen);
}

size_t
crypto_random_kmem_ctx_size(void)
{
	return sizeof(struct bearssl_drbg);
}

void
crypto_random_kmem_init(crypto_random_ctx_t ctx)
{
	struct bearssl_drbg *drbg = ctx;
	uint8_t seed[32];
	read_random(seed, sizeof(seed));
	memset(drbg, 0, sizeof(*drbg));
	br_hmac_drbg_init(&drbg->context, &br_sha256_vtable, seed, sizeof(seed));
	cc_clear(sizeof(seed), seed);
}

/* Must not take locks. kmem owns one context per CPU and serializes its use. */
void
crypto_random_generate(crypto_random_ctx_t ctx, void *out, size_t length)
{
	struct bearssl_drbg *drbg = ctx;
	uint8_t *bytes = out;
	while (length != 0) {
		size_t count = length > BEARSSL_DRBG_MAX_REQUEST ? BEARSSL_DRBG_MAX_REQUEST : length;
		if (drbg->requests == BEARSSL_DRBG_RESEED_INTERVAL) {
			panic("BearSSL kmem DRBG exhausted its request limit");
		}
		br_hmac_drbg_generate(&drbg->context, bytes, count);
		drbg->requests++;
		bytes += count;
		length -= count;
	}
}

void
crypto_random_uniform(crypto_random_ctx_t ctx, uint64_t bound, uint64_t *out)
{
	if (bound == 0) {
		panic("crypto_random_uniform requires a nonzero bound");
	}
	uint64_t threshold = -bound % bound;
	uint64_t value;
	do {
		crypto_random_generate(ctx, &value, sizeof(value));
	} while (value < threshold);
	*out = value % bound;
}
