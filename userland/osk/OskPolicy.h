// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stddef.h>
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

// USB HID Usage Tables 1.4: Generic Desktop Page (0x01), Keyboard (0x06); Keyboard Page (0x07), "a" (0x04).
#define ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define ERHAI_OSK_HID_USAGE_GD_MOUSE 0x02u
#define ERHAI_OSK_HID_USAGE_GD_KEYBOARD 0x06u
#define ERHAI_OSK_HID_PAGE_KEYBOARD 0x07u
#define ERHAI_OSK_HID_PAGE_LED 0x08u
#define ERHAI_OSK_HID_USAGE_A 0x04u

// Whether a report descriptor (HID 1.11, 6.2.2) is that of a keyboard one types on: it has an input for the letter "a". A pen's
// button is sent as a key of a keyboard that has no other. A mouse whose buttons can send any key (Logitech's M585) has a whole
// keyboard beside its pointer, but not the lock lights of a real one.
static inline bool erhai_osk_types_letters(const uint8_t *d, size_t length) {
    uint32_t page = 0, first = 0, usage = 0;
    bool letter = false, letters = false, lights = false, mouse = false;
    for (size_t i = 0; i < length;) {
        const uint8_t item = d[i++];
        const size_t size = (item & 3u) == 3u ? 4u : item & 3u;
        if (size > length - i) return false;
        uint32_t value = 0;
        for (size_t k = 0; k < size; ++k) value |= (uint32_t)d[i + k] << 8 * k;
        i += size;
        switch (item & 0xfcu) {
            case 0x04: page = value; continue;
            case 0x08: usage = value; letter |= value == ERHAI_OSK_HID_USAGE_A; continue;
            case 0x18: first = value; continue;
            case 0x28: letter |= first <= ERHAI_OSK_HID_USAGE_A && value >= ERHAI_OSK_HID_USAGE_A; continue;
            case 0x80: letters |= letter && page == ERHAI_OSK_HID_PAGE_KEYBOARD; break;
            case 0x90: lights |= page == ERHAI_OSK_HID_PAGE_LED; break;
            case 0xa0: mouse |= page == ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP && usage == ERHAI_OSK_HID_USAGE_GD_MOUSE; break;
            case 0xb0: case 0xc0: break;
            default: continue;
        }
        letter = false;   // a main item ends the local ones
        first = usage = 0;
    }
    return letters && (lights || !mouse);
}

// Classify an IOHIDDevice as an external physical keyboard. The tablet's own HID services publish Built-In, software
// keyboards must not hide the on-screen keyboard, and composite non-keyboard HID devices (such as BLE
// styluses, mice, gamepads, or consumer remotes whose PrimaryUsage is not Generic Desktop / Keyboard) must
// not suppress OSK merely because they expose a secondary keyboard shortcut collection in DeviceUsagePairs.
static inline bool erhai_osk_is_external_keyboard(bool builtIn,
                                                  uint32_t vendorId,
                                                  uint32_t productId,
                                                  const char *transport,
                                                  uint32_t primaryUsagePage,
                                                  uint32_t primaryUsage,
                                                  bool typesLetters) {
    if (builtIn || !typesLetters) return false;
    if (primaryUsagePage != ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP ||
        primaryUsage != ERHAI_OSK_HID_USAGE_GD_KEYBOARD) {
        return false;
    }
    // ErhaiKeyboard says whether the cover is in use, attached or over Bluetooth.
    if (vendorId == 0x22d9u && productId == 0x3869u) return false;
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
                                                     uint32_t primaryUsage, bool typesLetters) {
    if (erhai_osk_is_virtual_keyboard(product)) return false;
    return erhai_osk_is_external_keyboard(builtIn, vendorId, productId, transport,
                                          primaryUsagePage, primaryUsage, typesLetters);
}

#ifdef __cplusplus
}
#endif
