// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host checks for ErhaiVKeyboard packet encoding, keycode mapping, and layouts.
#include "../VKeyLayout.h"
#include "../ErhaiVirtualKeyboardReport.h"
#include <assert.h>
#include <stdio.h>

static void testPackets(void) {
    uint8_t keyboard[ERHAI_KEYBOARD_SIZE];
    const uint8_t keys[6] = {VHID_A, VHID_TAB, 0, 0, 0, 0};
    const uint8_t expected[] = {1, 2, 0, 0x04, 0x2b, 0, 0, 0, 0};
    erhai_keyboard_report(VKEY_MOD_LSHIFT, keys, keyboard);
    assert(memcmp(keyboard, expected, sizeof expected) == 0);
    const uint8_t clear[6] = {0};
    erhai_keyboard_report(0, clear, keyboard);
    assert(keyboard[0] == 1);
    for (size_t i = 1; i < sizeof keyboard; ++i) assert(keyboard[i] == 0);
    uint8_t consumer[ERHAI_CONSUMER_SIZE];
    erhai_consumer_report(0x02e9, consumer);
    assert(consumer[0] == 2 && consumer[1] == 0xe9 && consumer[2] == 2);
    erhai_consumer_report(0, consumer);
    assert(consumer[0] == 2 && consumer[1] == 0 && consumer[2] == 0);
}

static void testScreenshotKeys(void) {
    // Inactive sessions also hear the hardware buttons. Only the unlocked console can type the shortcut.
    assert(vkey_button_action(false, false, false, true) == VKeyButtonsIgnore);
    assert(vkey_button_action(false, true, false, false) == VKeyButtonsIgnore);
    assert(vkey_button_action(false, false, true, true) == VKeyButtonsIgnore);
    assert(vkey_button_action(true, false, false, false) == VKeyButtonsIgnore);
    assert(vkey_button_action(true, true, false, false) == VKeyButtonsShow);
    assert(vkey_button_action(true, true, false, true) == VKeyButtonsShow);
    assert(vkey_button_action(true, false, true, true) == VKeyButtonsShow);
    assert(vkey_button_action(true, false, false, true) == VKeyButtonsScreenshot);

    uint8_t reports[4][ERHAI_KEYBOARD_SIZE];
    const uint8_t expected[4][9] = {{1, 0x0a}, {1, 0x0a, 0, 0x20}, {1, 0x0a}, {1}};
    erhai_screenshot_reports(reports);
    assert(sizeof reports == sizeof expected && memcmp(reports, expected, sizeof expected) == 0);
}

static void testLayouts(void) {
    VKeyLayout l;
    const VKeyMode modes[3] = {VKeyModeDocked, VKeyModeFloating, VKeyModeSplit};
    const VKeyLayer layers[3] = {VKeyLayerABC, VKeyLayer123, VKeyLayerSym};
    const VKeyShortcutPage pages[3] = {VKeyShortcutEdit, VKeyShortcutTerm, VKeyShortcutFn};

    for (int m = 0; m < 3; ++m) {
        int sides = modes[m] == VKeyModeSplit ? 2 : 1;
        float w = modes[m] == VKeyModeDocked ? 1200.0f : modes[m] == VKeyModeFloating ? 600.0f : 400.0f;
        float h = 280.0f;
        for (int s = 0; s < sides; ++s) {
            for (int ly = 0; ly < 3; ++ly) {
                for (int pg = 0; pg < 3; ++pg) {
                    vkey_build_layout(modes[m], s, layers[ly], pages[pg],
                                      w, h, 8.0f, 6.0f, 5.0f, 5.0f, &l);
                    assert(l.count > 10 && l.count <= VKEY_MAX_KEYS);
                    assert(l.rowCount == 5);
                    for (size_t i = 0; i < l.count; ++i) {
                        const VKeyItem *it = &l.items[i];
                        assert(it->w > 5.0f && it->h > 5.0f);
                        assert(it->x >= 0.0f && it->x + it->w <= w + 0.5f);
                        assert(it->y >= 0.0f && it->y + it->h <= h + 0.5f);
                        int hit = vkey_hit_test(&l, it->x + it->w * 0.5f, it->y + it->h * 0.5f);
                        assert(hit == (int)i);
                    }
                }
            }
        }
    }

    // Every mode/layer must expose an actionable Tab key.
    for (int m = 0; m < 3; ++m) {
        int sides = modes[m] == VKeyModeSplit ? 2 : 1;
        float w = modes[m] == VKeyModeDocked ? 1200.0f : modes[m] == VKeyModeFloating ? 600.0f : 400.0f;
        for (int ly = 0; ly < 3; ++ly) {
            int found = 0;
            for (int s = 0; s < sides; ++s) {
                vkey_build_layout(modes[m], s, layers[ly], VKeyShortcutEdit,
                                  w, 280.0f, 8.0f, 6.0f, 5.0f, 5.0f, &l);
                for (size_t i = 0; i < l.count; ++i) {
                    const VKeySpec *sp = &l.items[i].spec;
                    if ((sp->kind == VKeyKindAction || sp->kind == VKeyKindShortcut) &&
                        sp->hid == VHID_TAB) {
                        assert(sp->kind == VKeyKindAction && sp->sfSymbol != NULL);
                        found++;
                    }
                }
            }
            assert(found >= 1);
        }
    }
}

int main(void) {
    testPackets();
    testScreenshotKeys();
    testLayouts();
    puts("vkeyboard packets and layouts PASS");
    return 0;
}
