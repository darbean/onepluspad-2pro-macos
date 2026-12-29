// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>
#include "VKeyTypes.h"

enum { ERHAI_KEYBOARD_REPORT = 1, ERHAI_CONSUMER_REPORT = 2,
       ERHAI_KEYBOARD_SIZE = 9, ERHAI_CONSUMER_SIZE = 3 };

// USB HID Usage Tables: Generic Desktop Keyboard and Consumer Control.
static const uint8_t erhai_keyboard_descriptor[] = {
    0x05, 1, 0x09, 6, 0xa1, 1, 0x85, ERHAI_KEYBOARD_REPORT,
    0x05, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1,
    0x75, 1, 0x95, 8, 0x81, 2,
    0x75, 8, 0x95, 1, 0x81, 1,
    0x19, 0, 0x29, 0xff, 0x15, 0, 0x26, 0xff, 0,
    0x75, 8, 0x95, 6, 0x81, 0, 0xc0,
    0x05, 0x0c, 0x09, 1, 0xa1, 1, 0x85, ERHAI_CONSUMER_REPORT,
    0x19, 0, 0x2a, 0xff, 3, 0x15, 0, 0x26, 0xff, 3,
    0x75, 16, 0x95, 1, 0x81, 0, 0xc0,
};

static inline void erhai_keyboard_report(uint8_t mods, const uint8_t keys[6],
                                         uint8_t out[ERHAI_KEYBOARD_SIZE]) {
    out[0] = ERHAI_KEYBOARD_REPORT;
    out[1] = mods;
    out[2] = 0;
    memcpy(out + 3, keys, 6);
}

// Send the macOS shortcut in key order, including both releases.
static inline void erhai_screenshot_reports(uint8_t out[4][ERHAI_KEYBOARD_SIZE]) {
    const uint8_t none[6] = {0}, three[6] = {VHID_3};
    const uint8_t mods = VKEY_MOD_LSHIFT | VKEY_MOD_LGUI;
    erhai_keyboard_report(mods, none, out[0]);
    erhai_keyboard_report(mods, three, out[1]);
    erhai_keyboard_report(mods, none, out[2]);
    erhai_keyboard_report(0, none, out[3]);
}

static inline void erhai_consumer_report(uint16_t usage, uint8_t out[ERHAI_CONSUMER_SIZE]) {
    out[0] = ERHAI_CONSUMER_REPORT;
    out[1] = (uint8_t)usage;
    out[2] = (uint8_t)(usage >> 8);
}
