// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../backend/draw_trace.h"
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
    // Longest textured, blended run without ordered reads, summed across tiles. Both indices
    // are in execution order, starting at zero. The run index includes flushes.
    static constexpr uint8_t texturedBlend = 6;
    uint32_t groups = 0, hot = 0, peakTile = 0;
    uint64_t hotTicks = 0, peakTicks = 0;
    uint64_t prefix = 0, probed = 0;                  // sum over tiles, independent of the winner
    // Same row budget as the per-draw trace in backend/record.cc. Flushes consume no slots here.
    static constexpr uint32_t blendLimit = 32;
    uint64_t blendTicks[blendLimit] = {};

    std::span<const uint64_t> blends() const {
        return {blendTicks, groups <= blendLimit ? groups : 0u};
    }

    bool decode(uint64_t begin, uint64_t end, const uint64_t *marks, uint32_t count, uint32_t tiles, bool detailed,
                std::span<const uint8_t> kinds = {}, uint32_t split = UINT32_MAX) {
        const bool extra = split != UINT32_MAX;
        if (extra && (split >= kinds.size() || kinds[split] != texturedBlend)) return false;
        const uint64_t step = 3 + kinds.size() + extra;
        if (detailed ? (!tiles || count != 1 + step * tiles) : (count != 2 || !kinds.empty())) return false;
        for (auto k : kinds) if (k > 8) return false;
        if (marks[0] < begin || marks[count - 1] > end) return false;
        for (uint32_t i = 1; i < count; ++i)
            if (marks[i] < marks[i - 1]) return false;
        *this = {};
        setup = marks[0] - begin;
        tail = end - marks[count - 1];
        if (detailed) {
            for (uint32_t i = 1; i < count; i += step) {
                prepare += marks[i] - marks[i - 1];
                if (!kinds.empty()) lead += marks[i + 1] - marks[i];
                const uint32_t j = i + 1 + kinds.size() + extra;
                body += marks[j] - marks[i];
                tileEnd += marks[j + 1] - marks[j];
            }
            for (uint32_t i = 0; i < kinds.size(); ++i) {
                const auto k = kinds[i];
                entries += k == 8;
                uint64_t sum = 0, peak = 0;
                uint32_t tile = 0;
                for (uint32_t t = 0; t < tiles; ++t) {
                    const auto j = 2 + i + t * step + (i > split);
                    const uint64_t ticks = marks[j + 1 + (i == split)] - marks[j];
                    if (i == split) prefix += marks[j + 1] - marks[j];
                    sum += ticks;
                    if (ticks > peak) {
                        peak = ticks;
                        tile = t;
                    }
                }
                run[k] += sum;
                if (i == split) probed = sum;
                if (k != texturedBlend) continue;
                if (groups < blendLimit) blendTicks[groups] = sum;
                if (!groups || sum > hotTicks) {
                    hot = i;
                    hotTicks = sum;
                    peakTile = tile;
                    peakTicks = peak;
                }
                ++groups;
            }
        } else {
            body = marks[1] - marks[0];
        }
        return true;
    }
};

// A logical run can span several imports even when every draw uses the same pipeline.
struct BlendBindings {
    uint32_t pipeline = 0, backed = 0;
    uint64_t maxBacking = 0;

    explicit BlendBindings(std::span<const DrawItem> items) {
        if (items.empty()) return;
        pipeline = items.front().pipeline;
        for (const auto &item : items) {
            if (pipeline != item.pipeline) pipeline = 0;
            backed += item.backing != 0;
            if (item.backing > maxBacking) maxBacking = item.backing;
        }
    }
};

// Hazard entries without recorded writes. Equal summaries can describe different sets of imports.
struct FrameImports {
    uint32_t count = 0;
    uint64_t serialXor = 0, newest = 0, bytes = 0;

    void add(uint64_t serial, uint64_t size, bool written) {
        if (!serial || written) return;
        ++count;
        serialXor ^= serial;
        if (serial > newest) {
            newest = serial;
            bytes = size;
        }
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

// Unions over directly bound fragment texture planes. Bits 0..2 describe current backing without
// a known earlier store, 3..5 with one. Copy includes a copy of a binding's second plane.
struct FragmentBindings {
    enum : uint32_t { Ordinary = 1, PlainSurface = 2, CompressedSurface = 4, Copy = 64, Coded = 128, Written = 256 };
    uint64_t prior = 0;
    uint32_t sources = 0;

    void add(uint64_t stores, bool surface, bool compressed, bool copy, bool coded, bool written) {
        const uint32_t backing = !surface ? Ordinary : compressed ? CompressedSurface : PlainSurface;
        sources |= backing << (stores ? 3 : 0);
        if (copy) sources |= Copy;
        if (coded) sources |= Coded;
        if (written) sources |= Written;
        prior |= stores;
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
