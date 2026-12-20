// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline bool erhai_osk_streq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

#define ERHAI_VKEYBOARD_PRODUCT "ErhaiVKeyboard"

static inline bool erhai_osk_is_virtual_keyboard(const char *product) {
    return erhai_osk_streq(product, ERHAI_VKEYBOARD_PRODUCT);
}

// USB HID Usage Tables 1.4: Generic Desktop Page (0x01), Keyboard (0x06).
#define ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define ERHAI_OSK_HID_USAGE_GD_KEYBOARD 0x06u

// Classify an IOHIDDevice as an external physical keyboard. The tablet's own HID services publish Built-In
// (the pogo cover's keyboard is tracked through ErhaiKeyboard's erhai-keyboard-attached instead), software
// keyboards must not hide the on-screen keyboard, and composite non-keyboard HID devices (such as BLE
// styluses, mice, gamepads, or consumer remotes whose PrimaryUsage is not Generic Desktop / Keyboard) must
// not suppress OSK merely because they expose a secondary keyboard shortcut collection in DeviceUsagePairs.
static inline bool erhai_osk_is_external_keyboard(bool builtIn,
                                                  uint32_t vendorId,
                                                  uint32_t productId,
                                                  const char *transport,
                                                  uint32_t primaryUsagePage,
                                                  uint32_t primaryUsage) {
    if (builtIn) return false;
    if (primaryUsagePage != ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP ||
        primaryUsage != ERHAI_OSK_HID_USAGE_GD_KEYBOARD) {
        return false;
    }
    // The same cover paired over Bluetooth uses a non-Serial transport and counts.
    if (vendorId == 0x22d9u && productId == 0x3869u && erhai_osk_streq(transport, "Serial")) return false;
    return !erhai_osk_streq(transport, "Virtual");
}

// Virtual keyboards from this project are never physical keyboards, even if a
// property such as Transport is missing or reports a non-Virtual string.
static inline bool erhai_osk_is_external_keyboard_ex(bool builtIn,
                                                     const char *product,
                                                     uint32_t vendorId,
                                                     uint32_t productId,
                                                     const char *transport,
                                                     uint32_t primaryUsagePage,
                                                     uint32_t primaryUsage) {
    if (erhai_osk_is_virtual_keyboard(product)) return false;
    return erhai_osk_is_external_keyboard(builtIn, vendorId, productId, transport,
                                          primaryUsagePage, primaryUsage);
}

#ifdef __cplusplus
}
#endif
