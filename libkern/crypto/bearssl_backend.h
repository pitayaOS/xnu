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
#ifndef _LIBKERN_BEARSSL_BACKEND_H_
#define _LIBKERN_BEARSSL_BACKEND_H_

#if !CONFIG_CRYPTO_BEARSSL
#error "BearSSL adapters require CONFIG_CRYPTO_BEARSSL"
#endif
#if CONFIG_KEC_FIPS
#error "BearSSL and the corecrypto KEC are mutually exclusive providers"
#endif
/*
 * With CRYPTO (IPSEC needs it) the digests and random numbers still come from here, so that they are there before any
 * kernel extension. AES, GCM and ChaCha20-Poly1305 come from corecrypto.kext, which registers them (register_crypto.c)
 * before BSD starts.
 */
#if !defined(CRYPTO_SHA2)
#error "The BearSSL provider requires CRYPTO_SHA2"
#endif

#include <bearssl_hash.h>
#include <bearssl_rand.h>

/* HMAC-DRBG limits; BearSSL does not enforce them. */
#define BEARSSL_DRBG_MAX_REQUEST ((size_t)65536)
#define BEARSSL_DRBG_RESEED_INTERVAL (UINT64_C(1) << 48)

struct bearssl_drbg {
	br_hmac_drbg_context context;
	uint64_t requests;
};

#endif /* _LIBKERN_BEARSSL_BACKEND_H_ */
