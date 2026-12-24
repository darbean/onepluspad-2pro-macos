// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace sm8750thermal::joint {
// Thermal margins relative to trial reference points, never surface temperatures.
// The array order starts with adc::probes, followed by the existing channels.
enum Input : unsigned { Gpio2, Subboard, Mos, Pmk, Pm, Skin, Xo, Pack, Usb, BatteryPlug, Count };
struct Reading { int mc = 0; uint64_t stamp = 0; };
struct Sensors {
    Reading value[Count]{};
    unsigned invalid(uint64_t now) const {
        unsigned mask = 0;
        for (unsigned i = 0; i < Count; ++i) {
            const auto &v = value[i];
            const unsigned ttl = i < Skin ? 7000 : i == Pack ? 10000 : 1800;
            const int upper = i == Pmk || i == Pm ? 125000 : i == Pack ? 70000 : 105000;
            if (!v.stamp || now < v.stamp || now - v.stamp > ttl || v.mc < 1000 || v.mc > upper)
                mask |= 1u << i;
        }
        return mask;
    }
};
inline int higher(int a, int b) { return a > b ? a : b; }
struct Budget {
    int board = 0, rail = 0, battery = 0, trend = 0, anchor = 0;
    unsigned pressure = 0, cpuSteps = 0, gpuSteps = 0, cpuRun = 0, gpuRun = 0;
    uint64_t anchorMs = 0, lastMs = 0, changeMs = 0;
    void update(const Sensors &s, uint64_t now, unsigned cpu, unsigned gpu, bool miss) {
        if (now <= lastMs || now - lastMs > 350) *this = {};
        lastMs = now;
        auto t = [&](Input i) { return s.value[i].mc; };
        // Give Skin half the weight. A local hot spot cannot be averaged away.
        const int local = higher(t(Gpio2), higher(t(Subboard), t(Xo)));
        board = higher((3*t(Skin)+t(Gpio2)+t(Subboard)+t(Xo))/6 - 50000,
                       higher(t(Skin)-57000, local-60000));
        rail = higher(higher(t(Pmk), t(Pm))-80000, t(Mos)-60000);
        battery = higher(t(Pack)-42000, higher(t(Usb), t(BatteryPlug))-50000);
        const int peak = higher(board, higher(rail, battery));
        // Compare complete rotations. Project at most 2 C into the next five seconds.
        if (!anchorMs || now-anchorMs >= 5000) {
            trend = anchorMs && peak > anchor ? peak-anchor : 0;
            if (trend > 2000) trend = 2000;
            anchor = peak;
            anchorMs = now;
        }
        const int predicted = peak + trend;
        // At most one step per second, with 2 C hysteresis. The hardware limits
        // and existing Skin/TSENS paths operate independently of this budget.
        if (!changeMs || now-changeMs >= 1000) {
            unsigned old = pressure;
            if (pressure < 2 && predicted >= int(pressure)*5000) ++pressure;
            else if (pressure && predicted < int(pressure-1)*5000-2000) --pressure;
            if (pressure != old) changeMs = now;
        }
        cpuRun = cpu >= 800 ? (cpuRun < 3 ? cpuRun+1 : 3) : 0;
        gpuRun = gpu >= 700 ? (gpuRun < 3 ? gpuRun+1 : 3) : 0;
        cpuSteps = gpuSteps = 0;
        if (!pressure || (cpuRun < 3 && gpuRun < 3)) return;
        // Reserve the last OPP for sustained work or a missed display deadline.
        // Each side may only narrow its own existing ceiling.
        const bool favorGpu = gpuRun == 3 && (cpuRun < 3 || miss);
        const bool favorCpu = cpuRun == 3 && gpuRun < 3 && !miss;
        cpuSteps = pressure - unsigned(favorCpu);
        gpuSteps = pressure - unsigned(favorGpu || miss);
    }
};
}
