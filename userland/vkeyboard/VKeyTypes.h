// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared types and USB HID usage codes
// for ErhaiVKeyboard. Pure C/C++ so host tests can include this directly.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// USB HID modifier bitmap (byte 0 of boot keyboard report).
#define VKEY_MOD_LCTRL  (1u << 0)
#define VKEY_MOD_LSHIFT (1u << 1)
#define VKEY_MOD_LALT   (1u << 2)
#define VKEY_MOD_LGUI   (1u << 3)
#define VKEY_MOD_RCTRL  (1u << 4)
#define VKEY_MOD_RSHIFT (1u << 5)
#define VKEY_MOD_RALT   (1u << 6)
#define VKEY_MOD_RGUI   (1u << 7)

// USB HID Usage Page 0x07 (Keyboard/Keypad) codes.
enum {
    VHID_NONE = 0x00,
    VHID_A = 0x04, VHID_B, VHID_C, VHID_D, VHID_E, VHID_F, VHID_G, VHID_H,
    VHID_I, VHID_J, VHID_K, VHID_L, VHID_M, VHID_N, VHID_O, VHID_P,
    VHID_Q, VHID_R, VHID_S, VHID_T, VHID_U, VHID_V, VHID_W, VHID_X,
    VHID_Y, VHID_Z,
    VHID_1 = 0x1e, VHID_2, VHID_3, VHID_4, VHID_5, VHID_6, VHID_7, VHID_8,
    VHID_9, VHID_0,
    VHID_RETURN = 0x28,
    VHID_ESC = 0x29,
    VHID_BACKSPACE = 0x2a,
    VHID_TAB = 0x2b,
    VHID_SPACE = 0x2c,
    VHID_MINUS = 0x2d,      // - _
    VHID_EQUAL = 0x2e,      // = +
    VHID_LBRACKET = 0x2f,   // [ {
    VHID_RBRACKET = 0x30,   // ] }
    VHID_BACKSLASH = 0x31,  // \ |
    VHID_SEMICOLON = 0x33,  // ; :
    VHID_QUOTE = 0x34,      // ' "
    VHID_GRAVE = 0x35,      // ` ~
    VHID_COMMA = 0x36,      // , <
    VHID_DOT = 0x37,        // . >
    VHID_SLASH = 0x38,      // / ?
    VHID_CAPSLOCK = 0x39,
    VHID_F1 = 0x3a, VHID_F2, VHID_F3, VHID_F4, VHID_F5, VHID_F6,
    VHID_F7, VHID_F8, VHID_F9, VHID_F10, VHID_F11, VHID_F12,
    VHID_HOME = 0x4a,
    VHID_PGUP = 0x4b,
    VHID_DELETE = 0x4c,
    VHID_END = 0x4d,
    VHID_PGDN = 0x4e,
    VHID_RIGHT = 0x4f,
    VHID_LEFT = 0x50,
    VHID_DOWN = 0x51,
    VHID_UP = 0x52,
};

// USB HID Consumer Page (0x0C) usages.
enum {
    VCON_BRI_UP = 0x006f,
    VCON_BRI_DN = 0x0070,
    VCON_NEXT = 0x00b5,
    VCON_PREV = 0x00b6,
    VCON_PLAY = 0x00cd,
    VCON_MUTE = 0x00e2,
    VCON_VOL_UP = 0x00e9,
    VCON_VOL_DN = 0x00ea,
};

typedef enum {
    VKeyModeDocked = 0,
    VKeyModeFloating = 1,
    VKeyModeSplit = 2,
} VKeyMode;

typedef enum {
    VKeyLayerABC = 0,
    VKeyLayer123 = 1,
    VKeyLayerSym = 2,
} VKeyLayer;

typedef enum {
    VKeyThemeAuto = 0,
    VKeyThemeLight = 1,
    VKeyThemeDark = 2,
} VKeyTheme;

typedef enum {
    VKeyShortcutEdit = 0,
    VKeyShortcutTerm = 1,
    VKeyShortcutFn = 2,
} VKeyShortcutPage;

typedef enum {
    VKeyShiftOff = 0,
    VKeyShiftOnce = 1,    // one-shot shift for next key
    VKeyShiftLocked = 2,  // caps-lock style (uppercases letters only)
} VKeyShiftState;

static inline bool vkey_is_letter(uint8_t hid) {
    return hid >= VHID_A && hid <= VHID_Z;
}

typedef enum {
    VKeyButtonsIgnore,
    VKeyButtonsShow,
    VKeyButtonsScreenshot,
} VKeyButtonAction;

// Every login session hears the same ErhaiButtons notification.
static inline VKeyButtonAction vkey_button_action(bool onConsole, bool loginWindow, bool locked, bool loginDone) {
    if (!onConsole) return VKeyButtonsIgnore;
    if (loginWindow || locked) return VKeyButtonsShow;
    return loginDone ? VKeyButtonsScreenshot : VKeyButtonsIgnore;
}

typedef enum {
    VKeyKindChar = 0,      // normal letter/symbol key (optional hid + mods + flick)
    VKeyKindAction = 1,    // non-character action key (Return, Backspace, Tab, Esc, Arrows)
    VKeyKindSpace = 2,     // spacebar (supports long-press 2D trackpad cursor)
    VKeyKindModifier = 3,  // Shift, Ctrl, Opt, Cmd (one-shot latch or hold chord)
    VKeyKindCaps = 4,      // Caps Lock toggle
    VKeyKindLayer = 5,     // switch layer (tag = target VKeyLayer)
    VKeyKindGlobe = 6,     // switch input source
    VKeyKindShortcut = 7,  // top shortcut bar button (mods + hid, or consumer)
    VKeyKindPage = 8,      // switch shortcut bar page (tag = target VKeyShortcutPage)
    VKeyKindMode = 9,      // cycle Docked / Floating / Split
    VKeyKindDismiss = 10,  // hide keyboard
    VKeyKindSpacer = 11,   // invisible layout gap
} VKeyKind;

typedef struct {
    const char *label;       // primary label (fallback when sfSymbol is NULL)
    const char *shiftLabel;  // optional uppercase/shifted label
    const char *flickLabel;  // optional secondary label shown top-right (swipe up)
    const char *sfSymbol;    // optional SF Symbol name (preferred over label, no emoji)
    VKeyKind kind;
    uint8_t hid;             // USB HID usage (0x07)
    uint8_t mods;            // extra modifier bits for chord keys (e.g. Shift for '!')
    uint8_t flickHid;        // USB HID usage on swipe-up
    uint8_t flickMods;       // modifier bits on swipe-up
    uint16_t consumer;       // Consumer usage (0x0C) if nonzero
    uint8_t tag;             // target layer/page or modifier bit
    bool repeatable;         // repeat when held (backspace, arrows, space)
    float weight;            // relative width within row
} VKeySpec;

#ifdef __cplusplus
}
#endif
