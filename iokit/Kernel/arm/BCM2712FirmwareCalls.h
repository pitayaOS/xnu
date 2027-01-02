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
 * Firmware property messages allowed through the platform expert's "bcm2712-firmware" call.
 *
 * WARNING: property messages can also program OTP and write PMIC registers, and alter a board
 * permanently. The list stops driver bugs, not a malicious kext, which can map the mailbox itself.
 */
#ifndef _BCM2712_FIRMWARE_CALLS_H
#define _BCM2712_FIRMWARE_CALLS_H

#include <stdint.h>

namespace PiFirmware {

/* An `allowed` that ends in a space takes one more word of [A-Za-z0-9_]. */
static inline bool
firmwareTextIs(const char *text, uint32_t room, const char *allowed)
{
	uint32_t i = 0;
	while (i < room && allowed[i] != 0 && text[i] == allowed[i]) {
		i++;
	}
	if (i >= room || allowed[i] != 0) {
		return false;
	}
	if (i == 0 || allowed[i - 1] != ' ') {
		return text[i] == 0;
	}
	const uint32_t word = i;
	while (i < room && ((text[i] >= 'a' && text[i] <= 'z') || (text[i] >= 'A' && text[i] <= 'Z') ||
	    (text[i] >= '0' && text[i] <= '9') || text[i] == '_')) {
		i++;
	}
	return i > word && i < room && text[i] == 0;
}

/*
 * A/B update of the bootloader's EEPROM. The firmware writes the half it did not start from. A
 * packet is an address, a length and 256 KB of data. Packets read anywhere in the chip, but write
 * at an offset in that half. The chip's contents can include network addresses: never log them.
 */
static constexpr uint32_t kPacketRead = 0x00030096, kPacketWrite = 0x00038096;
static constexpr uint32_t kPacketBytes = 256 * 1024, kPacketWords = 2 + kPacketBytes / 4;
static constexpr uint32_t kChipBytes = 2 * 1024 * 1024, kHalfBytes = 988 * 1024;

static inline bool
isBootloaderTag(uint32_t tag)
{
	return (tag & ~0x8000u) >= 0x00030096 && (tag & ~0x8000u) <= 0x00030099;
}

static inline bool
packetFits(const uint32_t *words, uint32_t end)
{
	return words[1] != 0 && words[1] <= kPacketBytes && words[0] <= end - words[1];
}

static inline uint32_t
firmwareWordsMax(uint32_t tag)
{
	return tag == kPacketRead || tag == kPacketWrite ? kPacketWords : 58;
}

/* The EDID can hold the monitor's serial number. Never log the words or the reply. */
static constexpr uint32_t kMonitorTag = 0x00030023;

/* `writes`: the caller means to change the bootloader's EEPROM. */
static inline bool
firmwareCallAllowed(uint32_t tag, const uint32_t *words, uint32_t count, bool writes)
{
	if (isBootloaderTag(tag) && (tag & 0x8000) != 0 && !writes) {
		return false;
	}
	switch (tag) {
	case kPacketRead:
		return count == kPacketWords && packetFits(words, kChipBytes);
	case kPacketWrite:
		return count == kPacketWords && packetFits(words, kHalfBytes);
	case 0x00030097:                                        /* update: status, error, chip reachable, halves in use */
		return count == 4;
	case 0x00038097:                                        /* update: cancel, write (early firmware), erase */
		return count == 1 && words[0] <= 2;
	case 0x00030098:                                        /* committed and valid half, a SHA-256 of each */
		return count == 18;
	case 0x00038098:                                        /* mark valid: 0 this half, 1 the other; its SHA-256 */
		return count == 9 && words[0] <= 1;
	case 0x00030099:                                        /* half, committed, tryboot; half and committed at the start */
		return count == 5;
	case 0x00038099:                                        /* 1: commit this half or the other; 2: tryboot off or on */
		return count == 2 && (words[0] == 1 || words[0] == 2) && words[1] <= 1;
	case 0x00030064:                                        /* flags for the next start */
		return count == 1;
	case 0x00038064:                                        /* bit 0, tryboot: it reads tryboot.txt, once */
		return count == 1 && words[0] <= 1;
	case 0x00010002:                                        /* the board's revision */
		return count == 1;
	case 0x00030002:
	case 0x00030004:
	case 0x00030007:
	case 0x00030047:
	case 0x00030006:                                        /* clock rate: now, max, min, measured; temperature */
		return count >= 2;
	case 0x00030001:                                        /* clock state */
		return count == 2;
	case kMonitorTag:                                       /* EDID: block, display; reply: block, status, 128 bytes */
		return count == 34 && words[0] < 4 && words[1] < 8;
	case 0x00038001:                                        /* clock on or off: GPU (5); video decoder (11) only on */
		return count == 2 && ((words[0] == 5 && words[1] <= 1) || (words[0] == 11 && words[1] == 1));
	case 0x00038002:                                        /* set clock rate: ARM, core, GPU; HDMI 120-600 MHz; video decoder 500 or 910 MHz */
		return count == 3 && ((words[0] >= 3 && words[0] <= 5) ||
		       (words[0] == 13 && words[1] >= 120000000 && words[1] <= 600000000) ||
		       (words[0] == 11 && (words[1] == 500000000 || words[1] == 910000000)));
	case 0x00030080: {                                      /* gencmd string, all read-only */
		static const char *const allowed[] = {
			"measure_temp", "get_throttled", "version", "get_config usb_max_current_enable", "bootloader_config", "bootloader_version",
			"get_config arm_freq", "get_config v3d_freq", "get_config over_voltage_delta", "get_config temp_limit", "get_config force_turbo",
			"measure_clock ", "measure_volts ", "pmic_read_adc ",
		};
		for (uint32_t i = 0; count > 1 && i < sizeof(allowed) / sizeof(allowed[0]); i++) {
			if (firmwareTextIs((const char *)(words + 1), 4 * (count - 1), allowed[i])) {
				return true;
			}
		}
		return false;
	}
	default:
		return false;
	}
}

} // namespace PiFirmware

#endif /* _BCM2712_FIRMWARE_CALLS_H */
