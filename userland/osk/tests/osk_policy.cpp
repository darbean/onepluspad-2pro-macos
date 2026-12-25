// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for erhai-osk replacement policy and HID keyboard classification.
#include "../OskPolicy.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static void testDeviceClassification() {
    // Non-keyboard HID devices and boundary usages are ignored.
    assert(!erhai_osk_is_external_keyboard(false, 0x046d, 0xc52b, "USB", 1u, 2u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 0u, 0u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 0u, 6u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 0u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 7u));   // Keypad (not Keyboard)
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 2u, 6u));   // Non-Generic-Desktop page
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 6u, 1u));   // Swapped page/usage

    // The tablet's own HID services (cover, buttons, USB debug HID, touch screen, stylus) publish Built-In.
    assert(!erhai_osk_is_external_keyboard(true, 0x22d9, 0x3869, "Serial", 1u, 6u));
    assert(!erhai_osk_is_external_keyboard(true, 0x1af4, 0x5055, "USB", 1u, 6u));
    assert(!erhai_osk_is_external_keyboard(true, 0x1234, 0x5678, "SPI", 1u, 6u));
    // Pogo cover over Serial is excluded even without Built-In.
    assert(!erhai_osk_is_external_keyboard(false, 0x22d9, 0x3869, "Serial", 1u, 6u));
    // Built-In wins over transport and vendor.
    assert(!erhai_osk_is_external_keyboard(true, 0x05ac, 0x029c, "Bluetooth", 1u, 6u));
    // Software/virtual keyboards never suppress the on-screen keyboard.
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "Virtual", 1u, 6u));

    // Non-keyboard PrimaryUsage values (e.g. BLE styluses, mice, pointers, gamepads,
    // consumer remotes, and digitizers) are rejected by the primary-usage gate.
    assert(!erhai_osk_is_external_keyboard(false, 0x22d9, 0x386a, "Bluetooth Low Energy", 1u, 2u));  // OnePlus Pencil Pro
    assert(!erhai_osk_is_external_keyboard(false, 0x046d, 0xb034, "Bluetooth Low Energy", 1u, 2u));  // BLE Mouse
    assert(!erhai_osk_is_external_keyboard(false, 0x046d, 0xb034, "Bluetooth Low Energy", 1u, 1u));  // Pointer
    assert(!erhai_osk_is_external_keyboard(false, 0x054c, 0x0ce6, "Bluetooth", 1u, 5u));             // Gamepad
    assert(!erhai_osk_is_external_keyboard(false, 0x0000, 0x0000, "Bluetooth Low Energy", 12u, 1u)); // Consumer Control
    assert(!erhai_osk_is_external_keyboard(false, 0x056a, 0x037a, "USB", 13u, 2u));                  // Digitizer / Pen

    // Real external USB and Bluetooth keyboards with primary usage (1, 6) count, whatever their vendor.
    assert(erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x3434, 0x0404, "Bluetooth Low Energy", 1u, 6u));   // BLE keyboard
    assert(erhai_osk_is_external_keyboard(false, 0x046d, 0xb35b, "BluetoothLowEnergy", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x1af4, 0x0001, "USB", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x05ac, 0x029c, "Bluetooth", 1u, 6u));
    // Detached cover over Bluetooth counts when PrimaryUsage is (1, 6).
    assert(erhai_osk_is_external_keyboard(false, 0x22d9, 0x3869, "Bluetooth", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x22d9, 0x3869, "BluetoothLowEnergy", 1u, 6u));
}

static void testVirtualKeyboardClassification() {
    assert(erhai_osk_is_virtual_keyboard(ERHAI_VKEYBOARD_PRODUCT));
    assert(!erhai_osk_is_virtual_keyboard("Other keyboard"));
    // Even if a property such as Transport is missing or misleading, the
    // project's virtual keyboard must not be mistaken for a physical keyboard.
    assert(!erhai_osk_is_external_keyboard_ex(false, ERHAI_VKEYBOARD_PRODUCT, 0, 0, "USB", 1u, 6u));
    assert(!erhai_osk_is_external_keyboard_ex(false, ERHAI_VKEYBOARD_PRODUCT, 0, 0, "", 1u, 6u));
    assert(erhai_osk_is_external_keyboard_ex(false, "USB Keyboard", 0x05ac, 0x024f, "USB", 1u, 6u));
}

int main() {
    testDeviceClassification();
    testVirtualKeyboardClassification();
    std::puts("osk policy PASS");
    return 0;
}
