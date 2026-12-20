// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "DpuScale.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <utility>

using namespace sm8750dpu::scale;

struct Hw {
    std::map<unsigned long long, unsigned> r;
    unsigned rd(unsigned long long p) { return r[p]; }
    void wr(unsigned long long p, unsigned v) { r[p] = v; }
};

int main()
{
    // Whole-pixel pipe starts (p * 848 * source / 3392) at 150%, 175%, 225% and 250%; 200% is not scaled.
    const unsigned firsts[][3] = {{1130, 2261, 3391}, {969, 1938, 2907}, {754, 1508, 2262}, {678, 1357, 2035}};
    unsigned mode = 0;
    for (auto dims : {std::pair<unsigned, unsigned>{4522, 3200}, {3876, 2742},
                      {3392, 2400}, {3016, 2134}, {2714, 1920}}) {
        Axis pipe[4];
        for (unsigned p = 0; p < 4; ++p) {
            Axis &a = pipe[p];
            assert(axis(dims.first, 3392, p * 848, 848, a));
            if (p && dims.first != 3392)
                assert(a.first == firsts[mode][p - 1]);
        }
        // Each pipe fetches exactly the source up to where the next pipe (or the source) begins, which the
        // scaler stretches over its 848 outputs: no source pixel is fetched by two pipes. Its step spans the
        // range short by less than one unit per output pixel.
        for (unsigned p = 0; p < 4; ++p) {
            const unsigned end = p < 3 ? pipe[p + 1].first : dims.first;
            assert(pipe[p].first + pipe[p].count == end);
            const unsigned long long reach = 848ull * pipe[p].step;
            assert(reach <= static_cast<unsigned long long>(pipe[p].count) << 21);
            assert((static_cast<unsigned long long>(pipe[p].count) << 21) - reach < 848);
        }
        if (dims.first != 3392)
            ++mode;
        Axis y;
        assert(axis(dims.second, 2400, 0, 2400, y));
        assert(y.first == 0 && y.count == dims.second);
    }

    Hw h;
    const unsigned long long b = 0x1000;
    h.r[b + 0xa00] = kQseed4Version;
    h.r[b] = (2400u << 16) | 848;
    h.r[b + 8] = 1696;
    h.r[b + 12] = h.r[b];
    for (auto r : kRegs)
        if (!h.r.count(b + r))
            h.r[b + r] = 0;
    auto original = h.r;
    Saved s;
    assert(capture(h, b, s, 3392, 2400));
    assert(supported(s, 4522, 3200, 3392, 2400));
    program(h, b, s, 4522, 3200, 3392, 2400, 0, 0);
    assert(h.rd(b + 0xa04) == kOpModeSeparableOpaque);
    for (unsigned i = 0; i < kSepLutWords; ++i)
        assert(h.rd(b + 0xb00 + 4 * i) == kSepLut[2][i]);
    assert(h.rd(b + 0xa4c) == 1);
    assert(h.rd(b + 8) == 2261);
    assert(h.rd(b) == ((3200u << 16) | 1130) && h.rd(b + 0xa40) == h.rd(b));
    for (unsigned r = 0xa90; r <= 0xa9c; r += 4)
        assert(h.rd(b + r) == 0);
    assert(h.rd(b + 0xc) == original[b + 0xc]);
    restore(h, b, s);
    for (const auto &[reg, value] : h.r) {
        const bool lut = (reg >= b + 0xb00 && reg < b + 0xb00 + 4 * kSepLutWords) || reg == b + 0xa4c;
        assert(original.count(reg) ? value == original.at(reg) : lut);
    }

    // The stock filter for each step: 150% (both axes 4/3) the third table, 175% (8/7) linear interpolation,
    // the upscaling 225% and 250% the sharpest; the table edges as libqseed3 draws them.
    Axis x150, y150, x175, y175, x225, y225, x250, y250;
    assert(axis(4522, 3392, 0, 848, x150) && axis(3200, 2400, 0, 2400, y150) && lutRow(x150.step, y150.step) == 2);
    assert(axis(3876, 3392, 0, 848, x175) && axis(2742, 2400, 0, 2400, y175) && lutRow(x175.step, y175.step) == 1);
    assert(axis(3016, 3392, 0, 848, x225) && axis(2134, 2400, 0, 2400, y225) && lutRow(x225.step, y225.step) == 0);
    assert(axis(2714, 3392, 0, 848, x250) && axis(1920, 2400, 0, 2400, y250) && lutRow(x250.step, y250.step) == 0);
    const unsigned edges[][2] = {{kUnitStep, 0}, {kUnitStep + 1, 1}, {kUnitStep * 5 / 4, 2}, {kUnitStep * 2 - 1, 4},
                                 {kUnitStep * 2, 5}, {kUnitStep * 4 - 1, 8}, {kUnitStep * 4, 9}, {kMaxPhaseStep, 9}};
    for (auto e : edges)
        assert(lutRow(e[0], kUnitStep) == e[1] && lutRow(kUnitStep, e[0]) == e[1]);
    // Every phase of every table sums to 256, and the second table is linear interpolation in 1/64 steps.
    for (unsigned t = 0; t < kSepLuts; ++t)
        for (unsigned i = 0; i < kSepLutWords; ++i) {
            const uint32_t w = kSepLut[t][i];
            assert(((w >> 24) + ((w >> 16) & 0xff) + ((w >> 8) & 0xff) + (w & 0xff)) % 256 == 0);
            if (t == 1)
                assert(w == (((256u - 4 * i) & 0xff) << 16 | (4 * i) << 8));
        }

    std::puts("stock filter tables: sum to 256, linear second table, chosen per step as libqseed3 does");

    Axis bad;
    assert(!axis(0, 3392, 0, 848, bad));
    assert(!axis(4522, 3392, 3000, 848, bad));
    h.r[b + 0xa00] = 0x1002;
    assert(!capture(h, b, s, 3392, 2400));
    std::puts("five scales: exact whole-pixel pipe fetches, zero initial phase, source bounds, register restoration and unsupported hardware guards passed");
}
