// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <unordered_map>

// One bit per cell of an 8 x 8 grid over the render target. Scissors bound where fragments may land.
// The encoder clamps each rectangle to the target before it gets here.
struct ScissorCoverage {
    uint64_t cells = 0;
    uint32_t fullDraws = 0;

    template <typename Rect>
    void draw(const Rect *rects, uint32_t count, uint32_t width, uint32_t height) {
        if (!width || !height) return;
        bool full = false;
        for (uint32_t i = 0; i < count; ++i) {
            const auto &r = rects[i];
            if (!r.extent.width || !r.extent.height) continue;
            if (r.extent.width == width && r.extent.height == height) {
                full = true;
                cells = UINT64_MAX;
                break;
            }
            const uint64_t x = r.offset.x, y = r.offset.y;
            const unsigned left = x * 8 / width, top = y * 8 / height;
            const unsigned right = ((x + r.extent.width) * 8 - 1) / width;
            const unsigned bottom = ((y + r.extent.height) * 8 - 1) / height;
            const uint64_t row = (uint64_t(2) << right) - (uint64_t(1) << left);
            for (unsigned j = top; j <= bottom; ++j) cells |= row << (8 * j);
        }
        fullDraws += full;
    }
    void merge(const ScissorCoverage &part) {
        cells |= part.cells;
        fullDraws += part.fullDraws;
    }
};

// Keys are local to one command buffer. Its hazard tracker keeps the memory objects alive.
// A bit means an earlier color store to the same memory, including aliases and superseded stores.
class FrameStores {
    std::unordered_map<const void *, uint64_t> _stores;

public:
    static uint64_t stageBit(uint64_t ordinal) { return ordinal < 64 ? uint64_t(1) << ordinal : 0; }

    uint64_t prior(const void *memory) const {
        auto it = _stores.find(memory);
        return it == _stores.end() ? 0 : it->second;
    }

    void record(uint64_t ordinal, const void *stored, const void *resolved) {
        const uint64_t bit = stageBit(ordinal);
        if (!bit) return;
        if (stored) _stores[stored] |= bit;
        if (resolved) _stores[resolved] |= bit;
    }
};
