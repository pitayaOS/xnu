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
 * Functions that the kernel extensions of macOS 27 ask for and this XNU does not have. Apple has not published their source,
 * only some of their names are in its headers. One that this kernel cannot do says "not supported", "not found" or "no".
 */
#include <string.h>
#include <os/log.h>
#include <kern/macos27.h>
#include <kern/task.h>
#include <mach/kern_return.h>
#include <libkern/libkern.h>
#include <net/kpi_interface.h>
#include <sys/code_signing.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/proc_private.h>
#include <sys/trust_caches.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>

/* A code directory's hash of any length. Those of this kernel have CS_CDHASH_LEN bytes. */
typedef struct {
	uint8_t data[64];
	size_t  size;
} cdhash27_t;

#define ONCE(...) do { static bool said; if (!os_atomic_xchg(&said, true, relaxed)) { printf("macos27: " __VA_ARGS__); } } while (0)

const uint8_t *csblob_get_cdhash_with_length(struct cs_blob *blob, uint8_t *length);
const uint8_t *
csblob_get_cdhash_with_length(struct cs_blob *blob, uint8_t *length)
{
	if (length != NULL) {
		*length = CS_CDHASH_LEN;
	}
	return csblob_get_cdhash(blob);
}

kern_return_t query_trust_cache_with_length(TCQueryType_t type, const uint8_t *cdhash, size_t length, TrustCacheQueryToken_t *token);
kern_return_t
query_trust_cache_with_length(TCQueryType_t type, const uint8_t *cdhash, size_t length, TrustCacheQueryToken_t *token)
{
	if (length != kTCEntryHashSize) {
		ONCE("a hash of %zu bytes was looked up in the trust caches: not found\n", length);
		return KERN_NOT_FOUND;
	}
	return query_trust_cache(type, cdhash, token);
}

void set_compilation_service_cdhash_with_length(const cdhash27_t *cdhash);
void
set_compilation_service_cdhash_with_length(const cdhash27_t *cdhash)
{
	if (cdhash->size == CS_CDHASH_LEN) {
		set_compilation_service_cdhash(cdhash->data);
	}
}

bool match_compilation_service_cdhash_with_length(const cdhash27_t *cdhash);
bool
match_compilation_service_cdhash_with_length(const cdhash27_t *cdhash)
{
	return cdhash->size == CS_CDHASH_LEN && match_compilation_service_cdhash(cdhash->data);
}

void unrestrict_local_signing_cdhash_with_length(const cdhash27_t *cdhash);
void
unrestrict_local_signing_cdhash_with_length(const cdhash27_t *cdhash)
{
	if (cdhash->size == CS_CDHASH_LEN) {
		unrestrict_local_signing_cdhash(cdhash->data);
	}
}

const char *vnodeop_desc_name(const struct vnodeop_desc *desc);
const char *
vnodeop_desc_name(const struct vnodeop_desc *desc)
{
	return desc != NULL ? desc->vdesc_name : NULL;
}

boolean_t vfs_context_ignores_content_protection(vfs_context_t ctx);
boolean_t
vfs_context_ignores_content_protection(vfs_context_t ctx)
{
	const proc_t p = vfs_context_proc(ctx);

	return p != PROC_NULL && proc_ignores_content_protection(p);
}

/* No process can ask this kernel for the strict kind. */
boolean_t vfs_context_is_strict_content_protection(vfs_context_t ctx);
boolean_t
vfs_context_is_strict_content_protection(__unused vfs_context_t ctx)
{
	return FALSE;
}

/* It concerns data that is not on the disk yet, and what exactly it promises is not known. */
int cluster_update_range_with_callback(vnode_t vp, off_t offset, off_t length, off_t size,
    int (*callback)(vnode_t, off_t, off_t, off_t, off_t, off_t, void *), void *arg);
int
cluster_update_range_with_callback(__unused vnode_t vp, __unused off_t offset, __unused off_t length, __unused off_t size,
    __unused int (*callback)(vnode_t, off_t, off_t, off_t, off_t, off_t, void *), __unused void *arg)
{
	ONCE("cluster_update_range_with_callback: not supported\n");
	return ENOTSUP;
}

/* 0: the process runs without a sanitizer, or, as here, nobody has recorded one. */
int task_get_sanitizer_config(task_t task);
int
task_get_sanitizer_config(__unused task_t task)
{
	return 0;
}

bool os_log_coprocessor_with_handle(os_log_t log, void *buffer, uint64_t length, os_log_type_t type, const char *uuid,
    uint64_t timestamp, uint32_t offset, bool stream);
bool
os_log_coprocessor_with_handle(__unused os_log_t log, void *buffer, uint64_t length, os_log_type_t type, const char *uuid,
    uint64_t timestamp, uint32_t offset, bool stream)
{
	return os_log_coprocessor(buffer, length, type, uuid, timestamp, offset, stream);
}

bool os_metric_coprocessor(os_log_t log, const void *metadata, const void *data, const void *label, const void *dimensions,
    const char *uuid, uint64_t timestamp, uint32_t offset, bool stream);
bool
os_metric_coprocessor(__unused os_log_t log, __unused const void *metadata, __unused const void *data, __unused const void *label,
    __unused const void *dimensions, __unused const char *uuid, __unused uint64_t timestamp, __unused uint32_t offset, __unused bool stream)
{
	return false;
}

/* It cannot say no. Packets go the usual way. */
void ifnet_enable_synchronous_input(ifnet_t interface);
void
ifnet_enable_synchronous_input(__unused ifnet_t interface)
{
	ONCE("ifnet_enable_synchronous_input: ignored\n");
}

/* This kernel verifies images by img4_interface and calls nothing in the new interface of Image4. */
#define IMAGE4_NOT_SUPPORTED 8

void image4_v2_interface_register(const void *interface);
void
image4_v2_interface_register(__unused const void *interface)
{
}

int image4_v2_set_nonce_digest(int type, const uint8_t *digest, size_t length);
int
image4_v2_set_nonce_digest(int type, __unused const uint8_t *digest, __unused size_t length)
{
	printf("macos27: image4_v2_set_nonce_digest(%d): not supported\n", type);
	return IMAGE4_NOT_SUPPORTED;
}

int image4_v2_roll_nonce(int type);
int
image4_v2_roll_nonce(int type)
{
	printf("macos27: image4_v2_roll_nonce(%d): not supported\n", type);
	return IMAGE4_NOT_SUPPORTED;
}

int image4_v2_load_diavlo_root_ca(const uint8_t *manifest, size_t manifest_length, const uint8_t *payload, size_t payload_length);
int
image4_v2_load_diavlo_root_ca(__unused const uint8_t *manifest, __unused size_t manifest_length, __unused const uint8_t *payload, __unused size_t payload_length)
{
	printf("macos27: image4_v2_load_diavlo_root_ca: not supported\n");
	return IMAGE4_NOT_SUPPORTED;
}

int image4_v2_load_local_policy(const uint8_t *manifest, size_t length);
int
image4_v2_load_local_policy(__unused const uint8_t *manifest, __unused size_t length)
{
	printf("macos27: image4_v2_load_local_policy: not supported\n");
	return IMAGE4_NOT_SUPPORTED;
}
