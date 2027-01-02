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
/* FileVault's password asked for in text, see bsd/kern/text_unlock.c */
#ifndef _KERN_TEXT_UNLOCK_H_
#define _KERN_TEXT_UNLOCK_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stddef.h>

struct mount;

__BEGIN_DECLS

extern _Atomic bool text_unlock_waits;

void text_unlock_mounted(struct mount *mp);
void text_unlock_begin(void);

char *IOCopyTextUnlockJob(size_t *length, const char **wrong);  /* IOKitBSDInit.cpp; for kfree_data() */

__END_DECLS

#endif /* _KERN_TEXT_UNLOCK_H_ */
