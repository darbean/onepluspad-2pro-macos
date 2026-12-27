// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <span>

// Direct fragment bindings only. The largest plane and union of filters do not imply a pairing.
struct DrawItem {
    uint64_t pixels, prior;
    uint64_t backing;                                // process-local import lifetime, zero if unknown
    uint32_t seed;                                   // at binding, meaningful only with backing
    uint32_t pipeline, planes, width, height, format, filters, sources, blends;
    uint32_t views, full, x, y, w, h, topology, flags, count, instances;

    void plane(uint32_t cols, uint32_t rows, uint32_t pixelFormat) {
        if (planes++ && uint64_t(cols) * rows <= uint64_t(width) * height) return;
        width = cols;
        height = rows;
        format = pixelFormat;
    }

    // Prefer a single interior cut before the trailing repeated texture shape.
    // This says nothing about whether the images have the same contents.
    static uint32_t boundary(std::span<const DrawItem> items) {
        if (items.size() < 3) return 0;
        const auto &last = items.back();
        if (last.planes != 1 || !last.pipeline || !last.width || !last.height) return 0;
        size_t start = items.size() - 1;
        while (start) {
            const auto &d = items[start - 1];
            if (d.planes != 1 || d.pipeline != last.pipeline || d.format != last.format ||
                d.width != last.width || d.height != last.height) break;
            --start;
        }
        return start + 1 < items.size() ? uint32_t(start) : 0;
    }
};
