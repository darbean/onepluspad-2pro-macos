// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <span>
#include <unordered_map>

// GPU ticks. Coarse samples put the entire loop in body. Detailed GMEM samples split each emitted tile
// into preparation, the draw IB (including loads), and the rest of the tile (including stores and waits).
struct RenderPhases {
    uint64_t setup = 0, prepare = 0, body = 0, tileEnd = 0, tail = 0;

    // Before the first run are loads, clears and initial state. Bits 0/1/2 indicate attachment read,
    // texture binding and blending. Bucket 8 includes all flushes on entry after a timestamp's idle wait.
    uint64_t lead = 0, run[9] = {};
    uint32_t entries = 0;

    bool decode(uint64_t begin, uint64_t end, const uint64_t *marks, uint32_t count, uint32_t tiles, bool detailed,
                std::span<const uint8_t> kinds = {}) {
        const uint64_t step = 3 + kinds.size();
        if (detailed ? (!tiles || count != 1 + step * tiles) : (count != 2 || !kinds.empty())) return false;
        for (auto k : kinds) if (k > 8) return false;
        if (marks[0] < begin || marks[count - 1] > end) return false;
        for (uint32_t i = 1; i < count; ++i)
            if (marks[i] < marks[i - 1]) return false;
        *this = {};
        setup = marks[0] - begin;
        tail = end - marks[count - 1];
        if (detailed) {
            for (auto k : kinds) entries += k == 8;
            for (uint32_t i = 1; i < count; i += step) {
                prepare += marks[i] - marks[i - 1];
                if (!kinds.empty()) lead += marks[i + 1] - marks[i];
                uint32_t j = i + 1;
                for (auto k : kinds) {
                    run[k] += marks[j + 1] - marks[j];
                    ++j;
                }
                body += marks[j] - marks[i];
                tileEnd += marks[j + 1] - marks[j];
            }
        } else {
            body = marks[1] - marks[0];
        }
        return true;
    }
};

// One bit per cell of an 8 x 8 grid over the render target. Scissors bound where fragments may land.
// The encoder clamps each rectangle to the target before it gets here.
struct ScissorCoverage {
    uint64_t cells = 0;
    // Sum rectangles, counting overlap between viewports or draws. Categories can overlap too.
    uint64_t pixels = 0, fetchPixels = 0, blendPixels = 0, texturePixels = 0;
    uint32_t fullDraws = 0, fullFetch = 0, fullBlend = 0, fullTexture = 0;

    template <typename Rect>
    void draw(const Rect *rects, uint32_t count, uint32_t width, uint32_t height,
              bool fetch = false, bool blend = false, bool texture = false) {
        if (!width || !height) return;
        bool full = false;
        uint64_t area = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const auto &r = rects[i];
            if (!r.extent.width || !r.extent.height) continue;
            area += uint64_t(r.extent.width) * r.extent.height;
            if (r.extent.width == width && r.extent.height == height) {
                full = true;
                cells = UINT64_MAX;
            }
            if (cells == UINT64_MAX) continue;
            const uint64_t x = r.offset.x, y = r.offset.y;
            const unsigned left = x * 8 / width, top = y * 8 / height;
            const unsigned right = ((x + r.extent.width) * 8 - 1) / width;
            const unsigned bottom = ((y + r.extent.height) * 8 - 1) / height;
            const uint64_t row = (uint64_t(2) << right) - (uint64_t(1) << left);
            for (unsigned j = top; j <= bottom; ++j) cells |= row << (8 * j);
        }
        fullDraws += full;
        fullFetch += full && fetch;
        fullBlend += full && blend;
        fullTexture += full && texture;
        pixels += area;
        if (fetch) fetchPixels += area;
        if (blend) blendPixels += area;
        if (texture) texturePixels += area;
    }
    void merge(const ScissorCoverage &part) {
        cells |= part.cells;
        fullDraws += part.fullDraws;
        fullFetch += part.fullFetch;
        fullBlend += part.fullBlend;
        fullTexture += part.fullTexture;
        pixels += part.pixels;
        fetchPixels += part.fetchPixels;
        blendPixels += part.blendPixels;
        texturePixels += part.texturePixels;
    }
};

// Both sets can include writes, overlap one another, and omit buffer arguments.
struct FragmentSources {
    uint64_t textureFrom = 0, declaredFrom = 0;
    void merge(const FragmentSources &part) {
        textureFrom |= part.textureFrom;
        declaredFrom |= part.declaredFrom;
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
