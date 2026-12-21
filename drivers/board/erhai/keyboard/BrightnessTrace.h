// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "PogoProtocol.h"

namespace erhaiwire {
// Same cadence as the UART worker's counts(). Independent of the optional one-frame experiment.
constexpr unsigned statsIntervalMs = 1000;

struct BrightnessTrace {
    struct Edge {
        uint64_t down, up;
        void observe(const uint8_t *pair, uint64_t now, bool acceptDown) {
            // linux-sm8750 658c139, oneplus-pogo-keyboard.c:208,387-407.
            const bool pressed = little16(pair) == 0x70 || little16(pair + 2) == 0x70;
            if (pressed && acceptDown && !down) down = now;
            if (!pressed && down && !up) up = now;
        }
    };
    // The first online consumer frame includes empty reports.
    // Never infer a release from a missing second frame.
    struct Candidate {
        enum Phase : unsigned { unseen, other, pending, empty, nonempty };
        Phase phase;
        bool blocked;
        uint64_t elapsed;
        void observe(const uint8_t *pair, uint64_t sinceSync) {
            const auto a = little16(pair), b = little16(pair + 2);
            if (phase == unseen) {
                elapsed = sinceSync;
                phase = ((a == 0x70 && !b) || (!a && b == 0x70)) ? pending : other;
            } else if (phase == pending) {
                phase = (a || b) ? nonempty : empty;
            }
        }
        // Opt-in experiment. Never swallow a repeat, release or chord.
        bool filter(const uint8_t *pair, uint64_t sinceSync, bool enabled, bool idle) {
            const bool first = phase == unseen;
            observe(pair, sinceSync);
            if (!first || !enabled || !idle || phase != pending || elapsed >= 150) return false;
            blocked = true;
            return true;
        }
    } candidate;
    Edge raw, hid;
    uint64_t sync;
    unsigned keyboard, media, failures;

    bool collecting(uint64_t now) const {
        return !sync || now - sync < statsIntervalMs;
    }
    void receive(unsigned cmd, const uint8_t *data, unsigned size, uint64_t now) {
        const bool active = collecting(now);
        if (active && cmd == 1 && size >= 8) ++keyboard;
        if (cmd == 2 && size >= 4) {
            if (active) ++media;
            raw.observe(data, now, active);
        }
    }
    void delivered(const uint8_t (&report)[5], uint64_t now, bool success) {
        if (report[0] != 6) return;
        if (success) hid.observe(report + 1, now, collecting(now));
        else if (collecting(now) || (hid.down && !hid.up)) ++failures;
    }
};
}
