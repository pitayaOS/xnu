/* Changed for the Raspberry Pi 5 by Alex Garcia, December 2026; see CREDITS.md. */
#include <libkern/libkern.h>
#include <libkern/section_keywords.h>
#include <libkern/amfi/amfi.h>
#include <kern/macos27.h>

SECURITY_READ_ONLY_LATE(const amfi_t*) amfi = NULL;
SECURITY_READ_ONLY_LATE(const CEKernelAPI_t*) libCoreEntitlements = NULL;
SECURITY_READ_ONLY_LATE(bool) macos27 = false;

/* The interface of macOS 26 in the form of macOS 27, which has queryWithLength in the middle. */
static SECURITY_READ_ONLY_LATE(amfi_t) amfi_of_26;
#define AMFI_SAME offsetof(amfi_t, TrustCache.queryWithLength)
static_assert(offsetof(amfi_t, OSEntitlements) == AMFI_SAME + sizeof(queryWithLength_t));

void
amfi_interface_register(const amfi_t *mfi)
{
	if (amfi) {
		panic("AppleMobileFileIntegrity interface already set");
	}
	if (mfi->TrustCache.version > 5) {
		panic("AppleMobileFileIntegrity's interface is newer than macOS 27.3: version %u", mfi->TrustCache.version);
	}
	if (mfi->TrustCache.version == 5) {
		macos27 = true;
		amfi = mfi;
		return;
	}
	memcpy(&amfi_of_26, mfi, AMFI_SAME);
	/* All that follows, not OSEntitlements alone. */
	memcpy((uint8_t *)&amfi_of_26 + offsetof(amfi_t, OSEntitlements), (const uint8_t *)mfi + AMFI_SAME, sizeof(amfi_t) - offsetof(amfi_t, OSEntitlements));
	amfi = &amfi_of_26;
}

void
amfi_core_entitlements_register(const CEKernelAPI_t *implementation)
{
	if (libCoreEntitlements) {
		panic("libCoreEntitlements interface already set");
	}
	libCoreEntitlements = implementation;
}
