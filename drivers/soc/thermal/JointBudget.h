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
// Shared backstop, independent of the predictive allocator. Same reference
// points as Budget, but one failed channel cannot mask a hot neighbour.
struct Guard {
    unsigned steps = 0, source = 0, upper = 0;
    uint64_t changed = 0, firstHot = 0;
    void update(const Sensors &s, unsigned invalid, uint64_t now, bool charging, bool sustained, bool currentKnown) {
        constexpr int trip[Count] = {60000,60000,60000,80000,80000,57000,60000,42000,50000,50000};
        unsigned hot = 0, severe = 0, warm = 0, nearUpper = 0, chargeHold = 0;
        for (unsigned i = 0; i < Count; ++i) {
            const unsigned bit = 1u << i;
            if (invalid & bit) continue;
            const int margin = s.value[i].mc - trip[i];
            if (margin >= -4000) chargeHold |= bit;
            if (margin >= -2000) warm |= bit;
            if (margin >= 0) hot |= bit;
            if (margin >= 3000) nearUpper |= bit;
            if (margin >= 5000) severe |= bit;
        }
        // Under net charge use the existing 2 C recovery band as an
        // earlier warning on the battery, connectors and pump MOS.
        const unsigned path = (1u<<Pack)|(1u<<Usb)|(1u<<BatteryPlug)|(1u<<Mos);
        if (charging && currentKnown) hot |= warm & path;
        // Unknown current cannot initiate an early trip or narrow its recovery band.
        if (charging || !currentKnown) warm |= chargeHold & path;
        source = hot | (source & (invalid | warm));
        upper = severe | (upper & (invalid | nearUpper));
        if (!source) firstHot = 0;
        else if (!firstHot || now < firstHot) firstHot = now;
        // Let sustained work finish a short board-only excursion. A hot
        // power path or the upper band never waits for load confirmation.
        const bool hold = sustained && !steps && !upper && !(source & (path|(1u<<Pmk)|(1u<<Pm))) &&
                          now-firstHot < 1000;
        const unsigned want = upper ? 2 : source && !hold ? 1 : 0;
        if (want > steps) { steps = want; changed = now; }
        else if (want < steps && now >= changed && now-changed >= 1000) {
            --steps;
            changed = now;
        }
    }
};
constexpr unsigned gpuThreshold = 700;
// The sample and poll clocks are asynchronous. Require enough measured
// time to cover the demand threshold even if every measured cycle was busy.
inline unsigned gpuDuty(uint64_t times, uint64_t elapsedMs) {
    const uint64_t span = times >> 32, busy = uint32_t(times);
    if (!elapsedMs || elapsedMs > 350 || span < elapsedMs * gpuThreshold ||
        span > 350000 || busy > span) return 0;
    // A partially covered poll cannot establish demand in the missing time.
    // For overlapping measurements keep the full measured denominator.
    const uint64_t pollUs = elapsedMs * 1000;
    return unsigned(busy * 1000 / (span > pollUs ? span : pollUs));
}
// Count only consecutive polls with unchanged fast-channel requests.
// A lower readback alone does not identify a thermal or electrical limit.
struct Delivery {
    uint64_t changes = 0, stable = 0, below = 0;
    unsigned target = 0, streak = 0;
    unsigned confirmed(unsigned occupancy, unsigned requested, uint64_t writes) const {
        return occupancy >= 950 && target && requested == target && changes == writes ? streak : 0;
    }
    void sample(unsigned requested, unsigned actual, uint64_t captured, uint64_t writes) {
        if (captured != writes) actual = 0;
        if (requested && actual && requested == target && writes == changes) {
            ++stable;
            if (uint64_t(actual)*10 < uint64_t(requested)*9) {
                ++below;
                if (streak < 3) ++streak;
            } else streak = 0;
        } else streak = 0;
        target = actual ? requested : 0;
        changes = writes;
    }
};
struct Budget {
    Reading anchor[Count]{};
    int rise[Count]{}, trend = 0;
    unsigned pressure = 0, cpuSteps = 0, gpuSteps = 0, cpuRun = 0, gpuRun = 0;
    unsigned perfRun = 0, perfSteps = 0;
    unsigned mixed = 0;
    bool deferred[2]{};
    uint64_t mixedSince = 0;
    uint64_t lastMs = 0, changeMs = 0;
    void update(const Sensors &s, uint64_t now, unsigned cpu, unsigned gpu, bool miss, unsigned perf = 0,
                unsigned perfGap = 0, unsigned primeGap = 0) {
        if (now <= lastMs || now - lastMs > 350) *this = {};
        lastMs = now;
        // The ADC rotates channels. A poll of an unchanged reading is not
        // a new baseline. Project the measured rate over the existing 5 s horizon.
        constexpr unsigned horizon = 5000;
        for (unsigned i = 0; i < Count; ++i) {
            const Reading v = s.value[i];
            auto &a = anchor[i];
            if (!a.stamp || v.stamp < a.stamp) {
                a = v;
                rise[i] = 0;
            } else if (v.stamp - a.stamp >= horizon) {
                const uint64_t delta = uint64_t(higher(0, v.mc-a.mc))*horizon / (v.stamp-a.stamp);
                rise[i] = delta > 2000 ? 2000 : int(delta);
                a = v;
            }
        }
        // Project channels before taking maxima so a warm, steady sensor
        // cannot hide a rising neighbour. Keep the half-weight for Skin.
        auto peak = [&](bool forecast, int &rail, int &battery) {
            auto t = [&](Input i) { return s.value[i].mc + (forecast ? rise[i] : 0); };
            const int local = higher(t(Gpio2), higher(t(Subboard), t(Xo)));
            const int board = higher((3*t(Skin)+t(Gpio2)+t(Subboard)+t(Xo))/6 - 50000,
                                     higher(t(Skin)-57000, local-60000));
            rail = higher(higher(t(Pmk), t(Pm))-80000, t(Mos)-60000);
            battery = higher(t(Pack)-42000, higher(t(Usb), t(BatteryPlug))-50000);
            return higher(board, higher(rail, battery));
        };
        int rail, battery;
        const int actual = peak(false, rail, battery);
        const int predicted = peak(true, rail, battery);
        trend = predicted-actual;
        // At most one step per second, with 2 C hysteresis. The hardware limits
        // and existing Skin/TSENS paths operate independently of this budget.
        if (!changeMs || now-changeMs >= 1000) {
            unsigned old = pressure;
            if (pressure < 2 && predicted >= int(pressure)*5000) ++pressure;
            else if (pressure && predicted < int(pressure-1)*5000-2000) --pressure;
            if (pressure != old) changeMs = now;
        }
        cpuRun = cpu >= 800 ? (cpuRun < 3 ? cpuRun+1 : 3) : 0;
        gpuRun = gpu >= gpuThreshold ? (gpuRun < 3 ? gpuRun+1 : 3) : 0;
        perfRun = perf >= 800 ? (perfRun < 3 ? perfRun+1 : 3) : 0;
        const unsigned previous[] = {perfSteps, cpuSteps};
        cpuSteps = gpuSteps = perfSteps = 0;
        const bool shared = pressure == 2 && gpuRun == 3 && (cpuRun == 3 || perfRun == 3);
        if (!shared) mixed = 0;
        else if (mixed < 3) ++mixed;
        if (mixed == 1) mixedSince = now;
        deferred[0] = deferred[1] = false;
        // Only charge the six-core domain after its own sustained run.
        if (pressure && perfRun == 3)
            perfSteps = pressure - unsigned(gpuRun < 3);
        const bool cpuBusy = cpuRun == 3 || perfRun == 3;
        if (!pressure || (!cpuBusy && gpuRun < 3)) return;
        // Reserve the last OPP for sustained work or a missed display deadline.
        // Each side may only narrow its own existing ceiling.
        const bool favorGpu = gpuRun == 3 && (!cpuBusy || miss);
        const bool favorCpu = cpuRun == 3 && gpuRun < 3;
        if (cpuRun == 3 || gpuRun == 3) cpuSteps = pressure - unsigned(favorCpu);
        gpuSteps = pressure - unsigned(favorGpu);
        // Keep an existing one-step cap for up to two polls on a board-only
        // transition. Never undo a tighter cap or defer a power constraint.
        if (shared && mixed < 3 && now-mixedSince < 200 && !miss &&
            rail < 0 && battery < 0) {
            deferred[0] = perfSteps == 2 && previous[0] == 1 && perfGap >= 2;
            deferred[1] = cpuSteps == 2 && previous[1] == 1 && primeGap >= 2;
            if (deferred[0]) perfSteps = 1;
            if (deferred[1]) cpuSteps = 1;
        }
    }
};
}
