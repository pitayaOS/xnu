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
#include <stddef.h>
#include <libkern/crypto/sha1.h>
#include <libkern/crypto/md5.h>
#include <libkern/crypto/sha2.h>
#include <corecrypto/cc.h>
#include <string.h>
#include "bearssl_backend.h"
#if defined(__arm64__)
#include <arm_neon.h>
#include <kern/startup.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <arm64/proc_reg.h>
#define SHA256_IN_HARDWARE 1
#endif

#if SHA256_IN_HARDWARE
/* Exception entry saves all vector registers, from kernel mode too (SPILL_REGISTERS). */
__attribute__((target("sha2")))
static void
sha256_blocks(uint32_t state[8], const uint8_t *data, size_t blocks)
{
	static const uint32_t k[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
	};
	uint32x4_t abcd = vld1q_u32(state), efgh = vld1q_u32(state + 4);

	for (; blocks != 0; blocks--, data += 64) {
		const uint32x4_t abcd_before = abcd, efgh_before = efgh;
		uint32x4_t w[4];
		for (int i = 0; i < 4; i++) {
			w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16 * i)));
		}
		for (int i = 0; i < 16; i++) {
			const uint32x4_t wk = vaddq_u32(w[i & 3], vld1q_u32(k + 4 * i)), abcd_now = abcd;
			abcd = vsha256hq_u32(abcd, efgh, wk);
			efgh = vsha256h2q_u32(efgh, abcd_now, wk);
			if (i < 12) {                                   /* message schedule */
				w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3], w[(i + 1) & 3]), w[(i + 2) & 3], w[(i + 3) & 3]);
			}
		}
		abcd = vaddq_u32(abcd, abcd_before);
		efgh = vaddq_u32(efgh, efgh_before);
	}
	vst1q_u32(state, abcd);
	vst1q_u32(state + 4, efgh);
}

static SECURITY_READ_ONLY_LATE(int) sha256_hardware = 0;

static void
sha256_update(br_sha256_context *bear, const uint8_t *data, size_t len)
{
	const size_t begun = (size_t)bear->count & 63, whole = begun != 0 ? 64 - begun : 0;

	if (sha256_hardware && len >= whole + 64) {
		br_sha256_update(bear, data, whole);
		const size_t blocks = (len - whole) / 64;
		sha256_blocks(bear->val, data + whole, blocks);
		bear->count += 64 * (uint64_t)blocks;
		data += whole + 64 * blocks;
		len -= whole + 64 * blocks;
	}
	br_sha256_update(bear, data, len);
}

__startup_func
static void
sha256_choose(void)
{
	uint32_t asked = 0;
	uint8_t data[64 * 5 + 1];
	const uint64_t has = (__builtin_arm_rsr64("ID_AA64ISAR0_EL1") & ID_AA64ISAR0_EL1_SHA2_MASK) >> ID_AA64ISAR0_EL1_SHA2_OFFSET;

	(void)PE_parse_boot_argn("hwhash", &asked, sizeof(asked));
	if (asked != 1 || has == 0) {
		printf("page hash: portable code (%s)\n", asked != 1 ? "no hwhash=1" : "the processor has no instructions for it");
		return;
	}
	for (size_t i = 0; i < sizeof(data); i++) {
		data[i] = (uint8_t)(i * 167 + 13);
	}
	for (size_t blocks = 1; blocks <= 5; blocks++) {        /* data + 1: unaligned input */
		br_sha256_context bear;
		uint32_t state[8];
		br_sha256_init(&bear);
		memcpy(state, bear.val, sizeof(state));
		br_sha256_update(&bear, data + 1, 64 * blocks);
		sha256_blocks(state, data + 1, blocks);
		if (memcmp(state, bear.val, sizeof(state)) != 0) {
			printf("page hash: portable code (the processor's instructions gave another answer)\n");
			return;
		}
	}
	sha256_hardware = 1;
	printf("page hash: the processor's own instructions\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND, sha256_choose);     /* after the locks of printf() */
#else
#define sha256_update br_sha256_update
#endif

/* SHA1_CTX keeps its legacy layout; the count is in bytes. */
static void
sha1_import(br_sha1_context *bear, const SHA1_CTX *ctx)
{
	br_sha1_init(bear);
	memcpy(bear->val, ctx->h.b32, sizeof(bear->val));
	bear->count = ctx->c.b64[0];
	memcpy(bear->buf, ctx->m.b8, sizeof(bear->buf));
}

static void
sha1_export(SHA1_CTX *ctx, const br_sha1_context *bear)
{
	memcpy(ctx->h.b32, bear->val, sizeof(bear->val));
	ctx->c.b64[0] = bear->count;
	memcpy(ctx->m.b8, bear->buf, sizeof(bear->buf));
}

void
SHA1Init(SHA1_CTX *ctx)
{
	br_sha1_context bear = {0};
	br_sha1_init(&bear);
	memset(ctx, 0, sizeof(*ctx));
	sha1_export(ctx, &bear);
	cc_clear(sizeof(bear), &bear);
}

void
SHA1Update(SHA1_CTX *ctx, const void *data, size_t len)
{
	br_sha1_context bear;
	sha1_import(&bear, ctx);
	br_sha1_update(&bear, data, len);
	sha1_export(ctx, &bear);
	cc_clear(sizeof(bear), &bear);
}

void
SHA1Final(void *digest, SHA1_CTX *ctx)
{
	br_sha1_context bear;
	sha1_import(&bear, ctx);
	br_sha1_out(&bear, digest);
	cc_clear(sizeof(bear), &bear);
}

void SHA1Final_r(SHA1_CTX *ctx, void *digest);
void
SHA1Final_r(SHA1_CTX *ctx, void *digest)
{
	SHA1Final(digest, ctx);
}

/*
 * The SHA-2 contexts are opaque storage in XNU's public ABI. Do not change their size or alignment,
 * or cast them to a BearSSL context.
 */
#define BEARSSL_SHA2(bits, update) \
	_Static_assert(sizeof(br_sha##bits##_context) <= sizeof(SHA##bits##_CTX), \
	    "BearSSL SHA context exceeds the XNU ABI"); \
	void SHA##bits##_Init(SHA##bits##_CTX *ctx) \
	{ \
		br_sha##bits##_context bear = {0}; \
		br_sha##bits##_init(&bear); \
		memset(ctx, 0, sizeof(*ctx)); \
		memcpy(ctx, &bear, sizeof(bear)); \
		cc_clear(sizeof(bear), &bear); \
	} \
	void SHA##bits##_Update(SHA##bits##_CTX *ctx, const void *data, size_t len) \
	{ \
		br_sha##bits##_context bear; \
		memcpy(&bear, ctx, sizeof(bear)); \
		update(&bear, data, len); \
		memcpy(ctx, &bear, sizeof(bear)); \
		cc_clear(sizeof(bear), &bear); \
	} \
	void SHA##bits##_Final(void *digest, SHA##bits##_CTX *ctx) \
	{ \
		br_sha##bits##_context bear; \
		memcpy(&bear, ctx, sizeof(bear)); \
		br_sha##bits##_out(&bear, digest); \
		cc_clear(sizeof(bear), &bear); \
	}

BEARSSL_SHA2(256, sha256_update)
BEARSSL_SHA2(384, br_sha384_update)
BEARSSL_SHA2(512, br_sha512_update)

#undef BEARSSL_SHA2

/* HFS volume UUIDs use the legacy MD5 ABI (count is bytes, high word first). */
static void
md5_import(br_md5_context *bear, const MD5_CTX *ctx)
{
	br_md5_init(bear);
	memcpy(bear->val, ctx->state, sizeof(bear->val));
	bear->count = ((uint64_t)ctx->count[0] << 32) | ctx->count[1];
	memcpy(bear->buf, ctx->buffer, sizeof(bear->buf));
}

static void
md5_export(MD5_CTX *ctx, const br_md5_context *bear)
{
	memcpy(ctx->state, bear->val, sizeof(bear->val));
	ctx->count[0] = (uint32_t)(bear->count >> 32);
	ctx->count[1] = (uint32_t)bear->count;
	memcpy(ctx->buffer, bear->buf, sizeof(bear->buf));
}

void
MD5Init(MD5_CTX *ctx)
{
	br_md5_context bear = {0};
	br_md5_init(&bear);
	memset(ctx, 0, sizeof(*ctx));
	md5_export(ctx, &bear);
	cc_clear(sizeof(bear), &bear);
}

void
MD5Update(MD5_CTX *ctx, const void *data, unsigned int len)
{
	br_md5_context bear;
	md5_import(&bear, ctx);
	br_md5_update(&bear, data, len);
	md5_export(ctx, &bear);
	cc_clear(sizeof(bear), &bear);
}

void
MD5Final(unsigned char digest[MD5_DIGEST_LENGTH], MD5_CTX *ctx)
{
	br_md5_context bear;
	md5_import(&bear, ctx);
	br_md5_out(&bear, digest);
	cc_clear(sizeof(bear), &bear);
}
