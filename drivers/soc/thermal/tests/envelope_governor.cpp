// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Governor.h"
#include "JointBudget.h"
#include "ThermalEnvelope.h"

#include <chrono>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace sm8750thermal;
using namespace sm8750thermal::envelope;

constexpr uint32_t kPerfOpps[16] = {
    384000,  556800,  748800,  960000,  1152000, 1363200, 1555200, 1785600,
    1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800,
};
constexpr uint32_t kPrimeOpps[16] = {
    1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
    2745600, 2841600, 3072000, 3321600, 3532800, 3801600, 4089600, 4320000,
};

scmi::Domain makeDomain(const uint32_t (&table)[16])
{
    scmi::Domain d{};
    d.count = 16;
    d.canSet = true;
    for (unsigned i = 0; i < 16; ++i) {
        d.levels[i].khz = table[i];
        d.levels[i].key = i;
        d.levels[i].latencyUs = 30;
    }
    return d;
}

// What erhai_gpu_levels_khz returns for this board's bin 2, and with the top at 342 MHz (no ACD).
constexpr uint32_t kBin2[14] = {160000, 222000, 342000, 389000, 443000, 525000, 607000,
                                660000, 734000, 832000, 900000, 967000, 1050000, 1100000};
constexpr unsigned kBin2NoAcd = 3;

// Zones with this board's level counts: 16 CPU levels per cluster, 14 GPU levels.
Zones boardZones()
{
    Zones z;
    z.setMaxState(kCpu0, 15);
    z.setMaxState(kCpu1, 15);
    z.setMaxState(kGpu, 13);
    return z;
}

// Every passive zone of a CPU cluster at one temperature.
void sampleCluster(Zones &z, unsigned cluster, int milliC, uint64_t ms)
{
    for (unsigned s = 1; s <= erhai::tsens[cluster].passiveLast; ++s) z.sample(z.tsens[cluster][s], milliC, ms);
}

void testCpuFullSpeedBelowPassiveTrip()
{
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    Zones z = boardZones();
    uint64_t ms = 0;
    // Ten minutes from 25 C up to 117.9 C, then ten at 100 C, sampled every 100 ms as the driver does.
    for (int t = 25000; t <= 117900; t += 10, ms += 100) sampleCluster(z, 1, t, ms);
    for (unsigned i = 0; i < 6000; ++i, ms += 100) sampleCluster(z, 1, 100000, ms);
    CHECK(z.cdev[kCpu1].state == 0 && z.cdev[kCpu0].state == 0);
    CHECK(prime.levels[cpuCeilingLevel(prime, z.cdev[kCpu1].state)].khz == 4320000u);
    CHECK(z.stage() == Stage::Nominal);
    CHECK(iopmThermalWarningLevel(z.stage()) == 0u);
    CHECK(cpuSpeedLimitPercent(prime.levels[15].khz, prime.levels[15].khz) == 100u);
}

void testCpuStepsAtPassiveTrip()
{
    Zones z = boardZones();
    Zone &zone = z.tsens[0][3];
    uint64_t ms = 0;
    for (; ms < 1000; ms += 100) z.sample(zone, 117000, ms);
    CHECK(z.cdev[kCpu0].state == 0);
    // Crossing 118 C is the sensor's threshold interrupt: one step at once.
    int t = 118000;
    CHECK(z.sample(zone, t, ms) && z.cdev[kCpu0].state == 1);
    // Still rising: a step at every 250 ms of passive polling (sampled by the 100 ms poll), none in between.
    const uint64_t start = ms;
    unsigned steps = 1;
    for (ms += 100; ms <= start + 2000; ms += 100) {
        t += 50;
        const bool evaluated = z.sample(zone, t, ms);
        if (evaluated) ++steps;
        CHECK(z.cdev[kCpu0].state == steps);
    }
    CHECK(steps == 1 + 8);   // 2 s of polling at 250 ms
    CHECK(z.cdev[kCpu1].state == 0 && z.cdev[kGpu].state == 0);
    CHECK(z.stage() == Stage::Fair);
    // A steady temperature above the trip holds the state.
    for (unsigned i = 0; i < 50; ++i, ms += 100) z.sample(zone, t, ms);
    CHECK(z.cdev[kCpu0].state == steps);
    // Cooling inside the hysteresis band (110-118 C): a step back up at every poll, never past the first state.
    unsigned prev = steps;
    for (t = 117000; t >= 110500; t -= 100, ms += 100) {
        z.sample(zone, t, ms);
        CHECK(z.cdev[kCpu0].state <= prev && prev - z.cdev[kCpu0].state <= 1 && z.cdev[kCpu0].state >= 1);
        prev = z.cdev[kCpu0].state;
    }
    CHECK(prev == 1);
    // Below 110 C and falling: the trip is left and the cluster runs at its fastest level.
    z.sample(zone, 109900, ms);
    CHECK(z.cdev[kCpu0].state == 0 && z.stage() == Stage::Nominal);
    // Within the band again, below the trip: nothing happens until 118 C.
    for (unsigned i = 0; i < 50; ++i, ms += 100) z.sample(zone, 115000 + int(i), ms);
    CHECK(z.cdev[kCpu0].state == 0);
}

void testCpuZonesShareTheCluster()
{
    Zones z = boardZones();
    uint64_t ms = 0;
    z.sample(z.tsens[1][1], 119000, ms);
    z.sample(z.tsens[1][2], 118000, ms);
    // Each zone steps from the cluster's current state (step_wise reads the cooling device's state).
    CHECK(z.cdev[kCpu1].state == 2);
    ms += 300;
    z.sample(z.tsens[1][1], 119500, ms);
    CHECK(z.cdev[kCpu1].state == 3);
    // One zone leaves its trip; the cluster keeps the deepest state another zone holds.
    z.sample(z.tsens[1][2], 109000, ms);
    CHECK(z.cdev[kCpu1].state == 3);
    // The slowest level with a passive trip still reached is the end of the hardware's steps.
    for (unsigned i = 0; i < 100; ++i) {
        ms += 300;
        z.sample(z.tsens[1][1], 120000 + int(i), ms);
    }
    CHECK(z.cdev[kCpu1].state == 15 && z.cdev[kCpu0].state == 0);
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    CHECK(cpuCeilingLevel(prime, z.cdev[kCpu1].state) == 0u);
    CHECK(cpuSpeedLimitPercent(prime.levels[0].khz, prime.levels[15].khz) == 24u);
    CHECK(z.stage() == Stage::Serious);   // also the 120 C hot trip
}

void testGpuStepsAtPassiveTrip()
{
    Zones z = boardZones();
    Zone &zone = z.tsens[2][4];
    uint64_t ms = 0;
    for (; ms < 600000; ms += 100) z.sample(zone, 104900, ms);
    CHECK(z.cdev[kGpu].state == 0 && gpuCeilingKhz(kBin2, 14, 0) == 0);
    // At 105 C and rising: a level at every TSENS read (the stock 4 ms period is shorter than the read).
    int t = 105000;
    for (unsigned i = 1; i <= 5; ++i, ms += 100, t += 100) {
        z.sample(zone, t, ms);
        CHECK(z.cdev[kGpu].state == i);
    }
    CHECK(gpuCeilingKhz(kBin2, 14, 1) == 1050000u && gpuCeilingKhz(kBin2, 14, 5) == 734000u && gpuCeilingKhz(kBin2, 14, 13) == 160000u);
    CHECK(z.cdev[kCpu0].state == 0 && z.cdev[kCpu1].state == 0);
    // A sensor without a reading leaves the zone as it is.
    const unsigned held = z.cdev[kGpu].state;
    CHECK(held == 5);
    // Dropping inside the band (100-105 C): back up a level per read, not past the first.
    for (t = 104000; t >= 100500; t -= 500, ms += 100) z.sample(zone, t, ms);
    CHECK(z.cdev[kGpu].state == 1);
    z.sample(zone, 99900, ms);
    CHECK(z.cdev[kGpu].state == 0 && z.stage() == Stage::Nominal);
    // The GPU zones carry no hot trip; the CPU's 105 C does nothing.
    sampleCluster(z, 0, 110000, ms);
    CHECK(z.cdev[kCpu0].state == 0);
}

void testGpuLevels()
{
    CHECK(gpuCeilingKhz(kBin2, kBin2NoAcd, 1) == 222000u && gpuCeilingKhz(kBin2, kBin2NoAcd, 2) == 160000u);
    CHECK(gpuCeilingKhz(kBin2, kBin2NoAcd, 9) == 160000u && gpuCeilingKhz(kBin2, 0, 3) == 0);
    Zones z = boardZones();
    for (unsigned i = 0; i < 20; ++i) z.sample(z.tsens[2][1], 106000 + int(i), 100 * i);
    CHECK(z.cdev[kGpu].state == 13);
    z.setMaxState(kGpu, kBin2NoAcd - 1);
    CHECK(z.cdev[kGpu].state == 2);
}

void testXoTrips()
{
    Zones z = boardZones();
    uint64_t ms = 0;
    // The XO thermistor is read every second.
    for (; ms < 60000; ms += 1000) z.sample(z.xo, 87900, ms);
    CHECK(z.cdev[kCpu0].state == 0 && z.cdev[kGpu].state == 0);
    z.sample(z.xo, 88000, ms);
    // 88 C: both clusters a level down, the GPU to at least cooling state 5 (734 MHz on this bin).
    CHECK(z.cdev[kCpu0].state == 1 && z.cdev[kCpu1].state == 1 && z.cdev[kGpu].state == 5);
    CHECK(gpuCeilingKhz(kBin2, 14, z.cdev[kGpu].state) == 734000u);
    // Rising: the next step comes with the 5 s passive poll.
    int t = 88000;
    for (unsigned i = 0; i < 4; ++i) {
        ms += 1000;
        z.sample(z.xo, t += 100, ms);
        CHECK(z.cdev[kCpu0].state == 1);
    }
    ms += 1000;
    z.sample(z.xo, t += 100, ms);
    CHECK(z.cdev[kCpu0].state == 2 && z.cdev[kCpu1].state == 2 && z.cdev[kGpu].state == 6);
    // 90 C is a crossing: evaluated at once, both trips step from the same state.
    ms += 1000;
    z.sample(z.xo, 90000, ms);
    CHECK(z.cdev[kCpu0].state == 3 && z.cdev[kGpu].state == 7);
    CHECK(z.stage() == Stage::Fair);
    ms += 1000;
    z.sample(z.xo, 100000, ms);
    CHECK(z.stage() == Stage::Serious);
    // Below 80 C and falling: both trips are left (88 - 8, 90 - 10).
    ms += 1000;
    z.sample(z.xo, 80000, ms);
    CHECK(z.cdev[kCpu0].state >= 1);
    ms += 1000;
    z.sample(z.xo, 79900, ms);
    CHECK(z.cdev[kCpu0].state == 0 && z.cdev[kCpu1].state == 0 && z.cdev[kGpu].state == 0);
    CHECK(z.stage() == Stage::Nominal);
}

void testHotTripsReport()
{
    Zones z = boardZones();
    z.sample(z.tsens[3][2], 119900, 0);
    CHECK(z.stage() == Stage::Nominal);
    z.sample(z.tsens[3][2], 120000, 100);
    CHECK(z.stage() == Stage::Serious && z.cdev[kCpu0].state == 0);
    z.sample(z.tsens[3][2], 115100, 200);
    CHECK(z.stage() == Stage::Serious);
    z.sample(z.tsens[3][2], 114900, 300);
    CHECK(z.stage() == Stage::Nominal);

    CHECK(iopmThermalWarningLevel(Stage::Nominal) == 0u);
    CHECK(iopmThermalWarningLevel(Stage::Fair) == 5u && iopmThermalWarningLevel(Stage::Serious) == 5u);
    CHECK(iopmThermalWarningLevel(Stage::Critical) == 10u);
    // Warning (100) and Trap (110) start ThermalTrap's sleep and screen trap: never sent.
    for (Stage s : {Stage::Nominal, Stage::Fair, Stage::Serious, Stage::Critical})
        CHECK(iopmThermalWarningLevel(s) < 100u);
}

// Each branch of Linux's get_target_state (gov_step_wise.c), on a 16-level device.
void testStepWiseRules()
{
    Instance fresh, lowered;
    lowered.lower = 5;
    CHECK(stepWiseTarget(fresh, 0, 15, Trend::raising, true) == 1);
    CHECK(stepWiseTarget(fresh, 0, 15, Trend::stable, true) == 1);
    CHECK(stepWiseTarget(lowered, 0, 15, Trend::raising, true) == 5);
    CHECK(stepWiseTarget(fresh, 15, 15, Trend::raising, true) == 15);
    CHECK(stepWiseTarget(fresh, 3, 15, Trend::raising, false) == kNoTarget);
    Instance on;
    on.initialized = true;
    on.target = 4;
    CHECK(stepWiseTarget(on, 4, 15, Trend::raising, true) == 5);
    CHECK(stepWiseTarget(on, 15, 15, Trend::raising, true) == 15);
    CHECK(stepWiseTarget(on, 4, 15, Trend::dropping, true) == 3);
    CHECK(stepWiseTarget(on, 1, 15, Trend::dropping, true) == 1);
    CHECK(stepWiseTarget(on, 0, 15, Trend::dropping, true) == 1);
    CHECK(stepWiseTarget(on, 7, 15, Trend::stable, true) == 4);
    CHECK(stepWiseTarget(on, 4, 15, Trend::dropping, false) == kNoTarget);
    CHECK(stepWiseTarget(on, 4, 15, Trend::raising, false) == 4);
    CHECK(stepWiseTarget(on, 4, 15, Trend::stable, false) == 4);
    lowered.initialized = true;
    CHECK(stepWiseTarget(lowered, 6, 15, Trend::dropping, true) == 6);
    CHECK(stepWiseTarget(lowered, 9, 15, Trend::dropping, true) == 8);
    // A lower bound past the device's levels is its last level.
    CHECK(stepWiseTarget(lowered, 0, 2, Trend::raising, true) == 2);
    CHECK(stepWiseTarget(fresh, 0, 0, Trend::raising, true) == 0);
}

// The zones and their bindings, as the trees describe them.
void testZoneBindings()
{
    const Zones z;
    CHECK(z.tsens[0][0].hasHot && !z.tsens[0][0].passiveCount);        // aoss0
    CHECK(z.tsens[0][1].passiveCount == 1 && z.tsens[0][1].instances[0][0].cdev == kCpu0);
    CHECK(z.tsens[0][12].passiveCount == 1 && z.tsens[0][12].hasHot);
    CHECK(z.tsens[0][12].instances[0][1].cdev == kCdevs);
    CHECK(z.tsens[0][13].hasHot && !z.tsens[0][13].passiveCount);      // cpuss-0-0
    CHECK(z.tsens[1][1].passiveCount == 1 && z.tsens[1][1].instances[0][0].cdev == kCpu1);
    CHECK(z.tsens[1][4].passiveCount == 1 && z.tsens[1][5].passiveCount == 0);
    CHECK(z.tsens[0][1].passive[0].milliC == 118000 && z.tsens[0][1].passive[0].hystMilliC == 8000);
    CHECK(z.tsens[0][1].pollMs == 250 && z.tsens[1][4].pollMs == 250);
    CHECK(!z.tsens[2][1].hasHot && !z.tsens[2][8].hasHot);              // gpuss0, gpuss7
    CHECK(z.tsens[2][1].instances[0][0].cdev == kGpu && z.tsens[2][8].instances[0][0].cdev == kGpu);
    CHECK(z.tsens[2][1].passive[0].milliC == 105000 && z.tsens[2][1].passive[0].hystMilliC == 5000);
    CHECK(z.tsens[2][9].hasHot && !z.tsens[2][9].passiveCount);         // modem0
    CHECK(z.tsens[3][8].hasHot && !z.tsens[3][8].passiveCount);
    CHECK(z.tsens[0][1].hot.milliC == 120000 && z.tsens[0][1].hot.hystMilliC == 5000);
    CHECK(z.xo.passiveCount == 2 && z.xo.pollMs == 5000);
    CHECK(z.xo.instances[0][0].cdev == kCpu0 && z.xo.instances[0][1].cdev == kCpu1);
    CHECK(z.xo.instances[0][2].cdev == kGpu && z.xo.instances[0][2].lower == 5);
    CHECK(z.xo.instances[1][2].cdev == kCdevs);
    CHECK(z.xo.hasHot && z.xo.hot.milliC == 100000 && z.xo.hot.hystMilliC == 0);
}

// Cooling state n is the n-th level below the top (devfreq and cpufreq cooling).
void testCoolingStateLevels()
{
    const uint32_t bin[14] = {1100000, 1050000, 967000, 900000, 832000, 734000, 660000,
                              607000, 525000, 443000, 389000, 342000, 222000, 160000};
    CHECK(gpuCeilingKhz(kBin2, 14, 0) == 0);
    for (unsigned s = 1; s < 14; ++s) CHECK(gpuCeilingKhz(kBin2, 14, s) == bin[s]);
    CHECK(gpuCeilingKhz(kBin2, 14, 20) == 160000u);
    CHECK(gpuCeilingKhz(kBin2 + 1, 13, 0) == 0 && gpuCeilingKhz(kBin2 + 1, 13, 12) == 222000u);
    CHECK(gpuCeilingKhz(kBin2, 13, 1) == 967000u);

    const scmi::Domain perf = makeDomain(kPerfOpps);
    CHECK(cpuCeilingLevel(perf, 0) == 15u && cpuCeilingLevel(perf, 1) == 14u);
    CHECK(cpuCeilingLevel(perf, 15) == 0u && cpuCeilingLevel(perf, 40) == 0u);
    CHECK(cpuCeilingLevel(scmi::Domain{}, 3) == 0u);
    CHECK(cpuSpeedLimitPercent(3532800u, 3532800u) == 100u);
    CHECK(cpuSpeedLimitPercent(perf.levels[14].khz, perf.levels[15].khz) == 94u);
    CHECK(cpuSpeedLimitPercent(384000u, 3532800u) == 11u);
    CHECK(cpuSpeedLimitPercent(1u, 3532800u) == 1u && cpuSpeedLimitPercent(5u, 0u) == 100u);
}

// A zone that has not been read, or a sensor that stops reading, changes nothing.
void testMissingReadings()
{
    Zones z = boardZones();
    CHECK(z.stage() == Stage::Nominal && !z.tsens[0][1].seen);
    z.sample(z.tsens[0][1], 119000, 0);
    CHECK(z.cdev[kCpu0].state == 1);
    for (uint64_t ms = 100; ms < 10000; ms += 100) z.sample(z.tsens[0][2], 60000, ms);
    CHECK(z.cdev[kCpu0].state == 1 && z.tsens[0][1].passiveState[0].reached);
    z.sample(z.tsens[0][1], 119500, 10000);
    CHECK(z.cdev[kCpu0].state == 2);
}

void testGpuVoteFailures()
{
    GpuVote slot;
    bool online = false;
    unsigned checks = 0, votes = 0, requiredKhz = 0;
    auto vote = [&](unsigned) { ++votes; return online; };
    auto parkIfAbove = [&](unsigned required) {
        ++checks;
        requiredKhz = required;
    };
    slot.update(525000, 0, vote, parkIfAbove);
    CHECK(votes == 1 && !checks && !slot.acceptedKhz);
    slot.update(160000, 160000, vote, parkIfAbove);
    CHECK(votes == 2 && checks == 1 && requiredKhz == 160000 && !slot.acceptedKhz);
    online = true;  // GPU service starts after the emergency park found no live DCVS.
    slot.update(160000, 160000, vote, parkIfAbove);
    CHECK(slot.acceptedKhz == 160000 && votes == 3);
    online = false;
    slot.update(734000, 734000, vote, parkIfAbove);
    CHECK(checks == 2 && slot.acceptedKhz == 160000 && requiredKhz == 734000);
    slot.update(0, 0, vote, parkIfAbove);
    CHECK(slot.acceptedKhz == 160000);
    online = true;
    slot.update(0, 0, vote, parkIfAbove);
    slot.update(0, 0, vote, parkIfAbove);
    CHECK(votes == 6 && checks == 2 && !slot.acceptedKhz);
    online = false;
    slot.update(734000, 734000, vote, parkIfAbove);
    CHECK(checks == 3 && requiredKhz == 734000);
}

void testMultiThreadContinuityAndSubordinateInteractiveFloor()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    constexpr uint64_t kUs = 192ULL;

    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 4 short pipeline threads (WindowServer, Metal encoder, IPC worker, driver workloop) rotating on CPU 0
    // every 400 us with zero idle time. Each individual thread only runs 25% of wall time (~0.25 PELT),
    // which previously dropped core.slot on every contextSwitch and starved CPU->GPU submission!
    governor::ThreadLoad pipeline[4]{};
    uint64_t now = 1000ULL * kUs;
    uint32_t curKhz = perf.levels[4].khz;   // start low (1.15 GHz)
    tr.contextSwitch(0, now, nullptr, &pipeline[0], curKhz, maxKhz);
    for (unsigned step = 1; step <= 400; ++step) {
        now += 400ULL * kUs;   // 400 us slice -> 160 ms total continuous 4-thread handoff
        governor::ThreadLoad *off = &pipeline[(step - 1) % 4];
        governor::ThreadLoad *on = &pipeline[step % 4];
        tr.contextSwitch(0, now, off, on, curKhz, maxKhz);
        const uint32_t req = tr.domainDemandKhz(1ULL << 0, now, curKhz, maxKhz);
        curKhz = perf.levels[scmi::slowestAtLeast(perf, req)].khz;
    }
    // Individual thread PELT is ~25%, yet per-CPU runqueue continuity drives the domain to 100% max OPP!
    CHECK(pipeline[0].util < (governor::kUtilOne * 40) / 100);
    CHECK(curKhz == maxKhz);

    // Interactive burst floor test on CPU 1: two short threads briefly hand off (total busy < 1.2 ms),
    // activating the ~1.69 GHz interactive floor even before PELT builds high utilization.
    governor::ThreadLoad uiA{}, uiB{};
    // Pre-age both threads so their individual PELT utilization is near zero (< 5%).
    uiA.stamp = 100ULL * kUs;
    uiA.util = governor::kUtilOne / 32;
    uiA.fiUtil = governor::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = governor::kUtilOne / 32;
    uiB.fiUtil = governor::kUtilOne / 32;

    uint64_t t1 = 500000ULL * kUs;
    const uint32_t lowCur = perf.levels[0].khz;   // 384 MHz
    tr.contextSwitch(1, t1, nullptr, &uiA, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, &uiB, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiB, &uiA, lowCur, maxKhz);

    CHECK(tr.coreInteractiveFloorKhz(1, t1) == governor::kInteractiveFloorKhz);
    const uint32_t boostedReq = tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz);
    CHECK(boostedReq >= governor::kInteractiveFloorKhz);

    // Thermal ceiling strictly dominates interactive floor!
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 1152000u) == 1152000u);
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 384000u) == 384000u);
    CHECK(governor::effectiveTargetKhz(960000u, 2400000u, governor::kInteractiveFloorKhz) == 960000u);
    CHECK(governor::effectiveTargetKhz(2400000u, 748800u, governor::kInteractiveFloorKhz) ==
          governor::kInteractiveFloorKhz);

    // Enter idle and let 300 ms pass: interactive floor decays to 0 and Perf drops back to 384 MHz minimum OPP!
    t1 += 100ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, nullptr, lowCur, maxKhz);
    const uint64_t idleLater = t1 + 300000ULL * kUs;
    CHECK(tr.coreInteractiveFloorKhz(1, idleLater) == 0u);
    const uint32_t idleReq = tr.domainDemandKhz(1ULL << 1, idleLater, lowCur, maxKhz);
    CHECK(scmi::slowestAtLeast(perf, idleReq) == 0u);
    CHECK(perf.levels[scmi::slowestAtLeast(perf, idleReq)].khz == 384000u);
}

// Low Power Mode: the lower of its ceiling and the user's cap*_khz, rounded down to each domain's levels; a saturated core and
// the input boost both stay under it; off, the user's cap alone (0: the top level).
void testLowPowerCap()
{
    using governor::effectiveCapKhz;
    using governor::kLowPowerCapKhz;
    CHECK(effectiveCapKhz(0, true) == kLowPowerCapKhz);
    CHECK(effectiveCapKhz(3072000, true) == kLowPowerCapKhz);
    CHECK(effectiveCapKhz(1785600, true) == 1785600u);
    CHECK(effectiveCapKhz(0, false) == 0u);
    CHECK(effectiveCapKhz(3072000, false) == 3072000u);

    const scmi::Domain perf = makeDomain(kPerfOpps), prime = makeDomain(kPrimeOpps);
    const unsigned perfCap = scmi::fastestAtMost(perf, effectiveCapKhz(0, true));
    const unsigned primeCap = scmi::fastestAtMost(prime, effectiveCapKhz(0, true));
    CHECK(perf.levels[perfCap].khz == 2400000u && prime.levels[primeCap].khz == 2246400u);
    CHECK(scmi::fastestAtMost(prime, effectiveCapKhz(1785600, true)) == 3u);

    constexpr uint64_t kUs = 192ULL;
    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    governor::ThreadLoad busy{};
    uint64_t now = 1000ULL * kUs;
    tr.contextSwitch(6, now, nullptr, &busy, kPrimeOpps[0], kPrimeOpps[15]);
    now += 200000ULL * kUs;
    CHECK(tr.liveKhz(6, now, kPrimeOpps[0], kPrimeOpps[15]) == kPrimeOpps[15]);
    CHECK(tr.domainDemandKhz(1ULL << 6, now, kPrimeOpps[0], kPrimeOpps[15], prime.levels[primeCap].khz, 1) == 2246400u);

    tr.boostInput(now, 200000ULL * kUs);
    CHECK(tr.domainDemandKhz(1ULL << 0, now, kPerfOpps[0], kPerfOpps[15], perf.levels[perfCap].khz, 0) == 2400000u);
    governor::SchedutilDomain ds;
    ds.maxLevel = primeCap;
    CHECK(ds.clampLevel(scmi::slowestAtLeast(prime, governor::inputBoostTargetKhz(1))) == primeCap);
    ds.maxLevel = 15;
    CHECK(prime.levels[ds.clampLevel(scmi::slowestAtLeast(prime, governor::inputBoostTargetKhz(1)))].khz == 2438400u);
}

void testUninterruptedQuantumRise()
{
    const auto domain = makeDomain(kPerfOpps);
    governor::Tracker tracker;
    tracker.halfLife = 32000;
    governor::SchedutilDomain policy;
    policy.rateLimitAbs = governor::rateLimitUs(domain);
    policy.maxLevel = domain.count - 1;
    uint32_t reg = domain.levels[0].key;
    scmi::FastChannel channel{&reg};

    // An established worker just below the existing 80% target resumes at the lowest OPP.
    constexpr uint64_t dispatch = 1000000;
    governor::ThreadLoad worker{dispatch, governor::kUtilOne * 25 / 32, governor::kUtilOne / 16, 0, 0};
    tracker.contextSwitch(0, dispatch, nullptr, &worker, kPerfOpps[0], kPerfOpps[15]);
    const auto target = [&](uint64_t now) {
        return scmi::slowestAtLeast(domain, tracker.domainDemandKhz(1, now, kPerfOpps[0], kPerfOpps[15]));
    };
    CHECK(target(dispatch) == 0u);
    CHECK(target(dispatch + 500) == 0u);  // A short wake does not cross an OPP.

    // XNU's normal AMP timeslice is 10 ms (sched_amp.c initial_quantum_size, sched_prim.c).
    const uint64_t quantum = dispatch + 10000;
    const unsigned requested = target(quantum);
    uint64_t now = quantum;
    const auto clock = [&] { return now; };
    const auto rise = [&](unsigned level) {
        return policy.commitFast(channel, domain, level, clock, governor::FastRequest::RiseOnly);
    };
    CHECK(requested == 1u);
    CHECK(rise(requested) == 1 && reg == domain.levels[1].key);
    CHECK(tracker.coreInteractiveFloorKhz(0, quantum) == 0u);
    now += policy.rateLimitAbs - 1;
    CHECK(rise(2) < 0);

    // The preceding candidate is stale by the time this writer owns the shared domain.
    ++now;
    CHECK(policy.commitFast(channel, domain, 3, clock) == 3);
    now += policy.rateLimitAbs - 1;
    CHECK(policy.commitFast(channel, domain, 2, clock) < 0);
    ++now;
    CHECK(rise(requested) < 0);
    policy.maxLevel = 2;
    CHECK(rise(4) < 0);

    // Symmetric hardware rate limit permits lowering once rateLimitAbs elapses, while Clamp is immediate.
    CHECK(policy.commitFast(channel, domain, 2, clock) == 2 && reg == domain.levels[2].key);
    now += policy.rateLimitAbs - 1;
    CHECK(policy.commitFast(channel, domain, 1, clock) < 0);
    policy.maxLevel = 1;
    CHECK(policy.commitFast(channel, domain, 1, clock, governor::FastRequest::Clamp) == 1 && reg == domain.levels[1].key);
}

void testDelayedSecondDomainWrite()
{
    const auto dom = makeDomain(kPrimeOpps);
    governor::SchedutilDomain policy[2]{};
    for (auto &ds : policy) {
        ds.rateLimitAbs = 100;
        ds.maxLevel = dom.count - 1;
    }
    uint32_t reg[2]{};
    const scmi::FastChannel fc0{&reg[0]}, fc1{&reg[1]};
    constexpr uint64_t pollSample = 1000;
    CHECK(policy[0].commitFast(fc0, dom, 1, [] { return pollSample; }) == 1);

    // Both domains share the load sample, but domain 0's telemetry delays domain 1.
    // Its write is issued at 1300 and completes at 1310, after the register changes.
    CHECK(policy[1].commitFast(fc1, dom, 2, [&] { return reg[1] == dom.levels[2].key ? 1310 : 1300; }) == 2);
    CHECK(policy[1].lastUpdate == 1310);
    uint64_t now = 1311;
    const auto clock = [&] { return now; };
    const auto rise = [&] { return policy[1].commitFast(fc1, dom, 3, clock, governor::FastRequest::RiseOnly); };
    CHECK(rise() < 0 && reg[1] == dom.levels[2].key);
    now = 1409;
    CHECK(rise() < 0 && policy[1].lastUpdate == 1310);
    ++now;
    CHECK(rise() == 3 && reg[1] == dom.levels[3].key && policy[1].lastUpdate == 1410);

    ++now;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, governor::FastRequest::SetUnknown) < 0);
    policy[1].maxLevel = 1;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, governor::FastRequest::Clamp) == 1);
    CHECK(reg[1] == dom.levels[1].key && policy[1].lastUpdate == now);
    now += 100;
    CHECK(policy[1].commitFast({}, dom, 0, clock) < 0 && policy[1].lastUpdate == 1411);
}

void testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    const uint32_t minKhz = perf.levels[0].khz;
    constexpr uint64_t kUs = 192ULL;

    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 1. Trigger 1.69 GHz interactive floor with continuous UI handoff, then enter idle immediately:
    //    coreInteractiveFloorKhz must drop to 0 on the thread->idle switch without waiting 16-300 ms.
    governor::ThreadLoad uiA{}, uiB{};
    uiA.stamp = 100ULL * kUs;
    uiA.util = governor::kUtilOne / 32;
    uiA.fiUtil = governor::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = governor::kUtilOne / 32;
    uiB.fiUtil = governor::kUtilOne / 32;

    uint64_t now = 100000ULL * kUs;
    tr.contextSwitch(0, now, nullptr, &uiA, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiA, &uiB, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiB, &uiA, minKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == governor::kInteractiveFloorKhz);

    now += 50ULL * kUs;
    tr.contextSwitch(0, now, &uiA, nullptr, governor::kInteractiveFloorKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == 0u);
    CHECK(scmi::slowestAtLeast(perf, tr.domainDemandKhz(0x3FULL, now, governor::kInteractiveFloorKhz, maxKhz)) == 0u);

    // 2. Periodic background daemon wakeups (2.5 ms idle, brief 150 us double-thread work, idle) across 6 cores
    //    must not latch the cluster at 1.69 GHz across sleep gaps.
    governor::ThreadLoad bgA{}, bgB{};
    bgA.stamp = now;
    bgA.util = governor::kUtilOne / 64;
    bgA.fiUtil = governor::kUtilOne / 64;
    bgB.stamp = now;
    bgB.util = governor::kUtilOne / 64;
    bgB.fiUtil = governor::kUtilOne / 64;

    uint64_t t = now + 5000ULL * kUs;
    for (unsigned round = 0; round < 12; ++round) {
        const unsigned cpu = round % 6u;
        tr.contextSwitch(cpu, t, nullptr, &bgA, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgA, &bgB, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgB, nullptr, minKhz, maxKhz);
        CHECK(tr.domainInteractiveFloorKhz(0x3FULL, t) == 0u);
        t += 3000ULL * kUs;
    }
}

void testJointBudget()
{
    joint::Sensors s{};
    for (auto &v : s.value) v = {30000, 10000};
    CHECK(!s.invalid(10000));
    for (unsigned i = 0; i < joint::Count; ++i) {
        s.value[i].stamp = 1;
        CHECK(s.invalid(10000) == (1u << i));
        s.value[i] = {30000, 10000};
    }
    CHECK(s.invalid(9999) == (1u << joint::Count)-1);
    joint::Budget b{};
    s.value[joint::Pack].mc = 43000;
    b.update(s, 10000, 1000, 0, false);
    b.update(s, 10100, 1000, 0, false);
    CHECK(b.pressure == 1 && !b.cpuSteps && !b.gpuSteps);
    b.update(s, 10200, 1000, 0, false);
    CHECK(!b.cpuSteps && b.gpuSteps == 1);
    for (unsigned ms : {10300u, 10400u, 10500u}) b.update(s, ms, 1000, 800, false);
    CHECK(b.cpuSteps == 1 && b.gpuSteps == 1);
    b.update(s, 10600, 1000, 800, true);
    CHECK(b.cpuSteps == 1 && !b.gpuSteps);
    b.update(s, 10700, 0, 0, false);
    CHECK(!b.cpuSteps && !b.gpuSteps);
    s.value[joint::Pack].mc = 30000;
    b.update(s, 11100, 0, 1000, false);
    CHECK(!b.pressure && b.gpuRun == 1);
    for (unsigned ms = 11200; ms <= 16100; ms += 100) {
        s.value[joint::Pm].mc = 79000;
        b.update(s, ms, 0, 1000, false);
    }
    CHECK(b.trend == 2000 && b.pressure == 1 && b.cpuSteps == 1 && !b.gpuSteps);
    s.value[joint::Pm].mc = 86000;
    for (unsigned ms = 16200; ms <= 17100; ms += 100) b.update(s, ms, 0, 1000, false);
    CHECK(b.pressure == 2 && b.cpuSteps == 2 && b.gpuSteps == 1);
}

void testSkinFeedback()
{
    // ab5d574 cpu1-levels-khz differs from the generic kPrimeOpps fixture.
    constexpr uint32_t devicePrime[16] = {
        1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
        2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000,
    };
    const auto domain = makeDomain(devicePrime);
    governor::SkinFeedback perf{}, prime{};
    governor::PrimeSample busy{}, light{}, work{};
    busy.wall = governor::kSlotOne;
    light.input = governor::kInputBoostFloorPrimeKhz;
    light.interactive = governor::kInteractiveFloorKhz;
    light.load = kPrimeOpps[15]; // A jump alone must not count.
    work.work = uint64_t(kPrimeOpps[15]) * governor::kSlotOne;
    for (unsigned ms : {100u, 200u}) {
        CHECK(!perf.update(true, ms, busy, kPerfOpps[15], true, 65000, 0));
        CHECK(!prime.update(true, ms, work, kPrimeOpps[15], true, 65000, 1));
    }
    CHECK(!perf.update(true, 300, light, kPerfOpps[15], true, 65000, 0));
    CHECK(!prime.update(true, 300, work, kPrimeOpps[15], true, 59999, 1));
    const auto warm = prime.update(true, 400, work, kPrimeOpps[15], true, 60000, 1);
    CHECK(warm == 3283200 && scmi::fastestAtMost(domain, warm) == 10);
    const auto hot = prime.update(true, 500, work, kPrimeOpps[15], true, 65000, 1);
    CHECK(hot == 3072000 && scmi::fastestAtMost(domain, hot) == 9);
    CHECK(prime.update(true, 600, light, kPrimeOpps[15], false, 0, 1) == 3072000);
    CHECK(!prime.samples);
    CHECK(prime.update(true, 700, light, kPrimeOpps[15], true, 62001, 1) == 3072000);
    CHECK(prime.update(true, 800, light, kPrimeOpps[15], true, 62000, 1) == 3283200);
    CHECK(!prime.update(true, 900, light, kPrimeOpps[15], true, 57000, 1));
    CHECK(!perf.update(true, 400, busy, kPerfOpps[15], true, 65000, 0));
    CHECK(!perf.update(true, 700, busy, kPerfOpps[15], true, 65000, 0));
    CHECK(!perf.update(true, 800, busy, kPerfOpps[15], true, 65000, 0));
    CHECK(!perf.update(true, 900, busy, kPerfOpps[15], false, 65000, 0));
    CHECK(perf.update(true, 1000, busy, kPerfOpps[15], true, 60000, 0) == 2918400);
    CHECK(perf.update(true, 1100, busy, kPerfOpps[15], true, 65000, 0) == 2745600);
    CHECK(!perf.update(false, 1200, busy, kPerfOpps[15], true, 65000, 0));
    CHECK(!perf.samples && !perf.band);
}

void testPrimeProfiles()
{
    governor::Tracker tr{};
    tr.halfLife = 32000;
    governor::PrimePolicy policy{};
    governor::PrimeSample sample{};
    CHECK(policy.jointTarget(800, 1, 0, sample) == 920);
    sample.input = 1;
    CHECK(policy.jointTarget(800, 1, 0, sample) == 800);
    sample.wall = governor::kSlotOne;
    CHECK(policy.jointTarget(880, 3, sample.wall, sample) == 800);
    CHECK(policy.jointTarget(880, 1, sample.wall, sample) == 880);
    CHECK(policy.jointTarget(880, 3, 0, sample) == 880);
    CHECK(policy.jointTarget(880, 0, sample.wall, sample) == 880);
    const uint32_t max = kPrimeOpps[15];
    const uint64_t mask = 1ULL << 6;
    for (uint32_t wall = 0; wall <= 1024; ++wall) {
        const uint64_t now = 1000ULL * (wall + 1);
        tr.cores[6].slot = (now << 12) | wall;
        tr.cores[6].fiSlot = (now << 12) | (wall / 2);
        const auto base = tr.domainDemandKhz(mask, now, max, max, max, 1);
        CHECK(policy.demand(tr, mask, now, max, max, max, 3) == base);
        const auto balanced = policy.demand(tr, mask, now, max, max, max, 1);
        const auto economy = policy.demand(tr, mask, now, max, max, max, 2);
        CHECK(economy <= balanced && balanced <= base);
        if (wall == 700) CHECK(economy < balanced && balanced < base);
        if (wall == 1024) CHECK(economy == max);
        CHECK(policy.demand(tr, mask, now, max, max, max, 4) <= base);
    }
    const uint64_t t = 2000000;
    tr.boostInput(t, 200000);
    for (int mode = 1; mode <= 4; ++mode) {
        CHECK(policy.demand(tr, mask, t, max, max, 2246400, mode) == 2246400);
        CHECK(policy.demand(tr, mask, t, max, max, max, mode) == 2438400);
    }
    int control = 4;
    const int old = control;
    policy.select(control, 0);
    const int fresh = policy.select(control, 4);
    CHECK(!policy.matches(fresh));
    CHECK(policy.demand(tr, mask, t, max, max, max, fresh, &control) == 2438400);
    CHECK(policy.matches(fresh) && policy.samples == 1);
    CHECK(policy.demand(tr, mask, t, max, max, max, old, &control) == 2438400);
    CHECK(policy.matches(fresh) && policy.samples == 1);
    CHECK(policy.enter());
    CHECK(policy.demand(tr, mask, t, max, max, 1000000, 4) == 1000000);
    policy.leave();

    governor::Tracker compute{};
    compute.halfLife = 32000;
    compute.cores[6].slot = (t << 12) | 1024;
    compute.boostInput(t, 100);
    governor::PrimeSample observed{};
    CHECK(compute.domainDemandKhz(mask, t, 1017600, max, max, 1, &observed) == max);
    CHECK(observed.workCpu == 6 && observed.wallCpu == 6 && observed.computeKhz() == 1272000);
    compute.cores[7].fiSlot = (t << 12) | 768;
    governor::PrimeSample split{};
    compute.domainDemandKhz(mask | (1ULL << 7), t, 1017600, max, max, 1, &split);
    CHECK(split.workCpu == 7 && split.wallCpu == 6);
    CHECK(observed.input == 2438400 && observed.load == max);

    governor::PrimeFeedback feedback{};
    CHECK(feedback.target(1000, 1000, 0) == 920);
    unsigned active = 0, longest = 0, run = 0;
    for (uint64_t i = 2; i <= 10001; ++i) {
        const auto now = i * 1000;
        feedback.target(now, 1000, i % 64 < 32 ? 1024 : 0);
        run = now < feedback.until ? run + 1 : 0;
        if (run) ++active;
        if (run > longest) longest = run;
        CHECK(feedback.credit <= 48000);
    }
    CHECK(active > 0 && active <= 48 + 1200 && longest <= 16);
    for (uint64_t i = 10002; i <= 11002; ++i) feedback.target(i * 1000, 1000, 1024);
    CHECK(feedback.until == 0 && feedback.target(11003000, 1000, 1024) == 800);
    CHECK(feedback.target(12003000, 1000, 0) == 920);

    auto table = makeDomain(kPrimeOpps);
    table.count = 13;
    auto small = table;
    small.count = 2;
    governor::PrimeCeiling limit{};
    CHECK(limit.update(true, 100, true, 750, table, 0) == 12);
    CHECK(limit.update(true, 200, false, 750, table, 0) == 12);
    CHECK(limit.update(true, 300, true, 750, table, 0) == 12);
    CHECK(limit.update(true, 400, true, 750, table, 0) == 11);
    CHECK(limit.update(true, 500, false, 900, table, 0) == 10);
    CHECK(limit.update(true, 600, false, 821, table, 0) == 10);
    CHECK(limit.update(true, 700, false, 820, table, 0) == 10);
    CHECK(limit.update(true, 800, false, -2049, table, 0) == 10);
    for (unsigned ms = 900; ms < 1900; ms += 100)
        CHECK(limit.update(true, ms, false, 820, table, 0) == 10);
    for (unsigned ms = 1900; ms < 2900; ms += 100)
        CHECK(limit.update(true, ms, false, 820, table, 0) == 11);
    CHECK(limit.update(true, 2900, false, 820, table, 0) == 12);
    CHECK(limit.update(true, 3000, true, 960, small, 0) == 0);
    CHECK(limit.release.held == 1);
    CHECK(limit.update(true, 3400, true, 750, table, 0) == 11);
    CHECK(limit.update(false, 3410, false, 750, table, 0) == 12);
    CHECK(limit.update(true, 3420, true, 750, table, 0) == 12);
    CHECK(limit.update(true, 3500, true, 750, table, 0) == 11);
    CHECK(limit.update(false, 3600, true, 980, table, 0) == 12);

    CHECK(limit.update(true, 3700, true, 790, table, max) == 12);
    CHECK(limit.update(true, 3800, true, 790, table, max) == 12);
    CHECK(limit.update(true, 3900, true, 900, table, max) == 12);
    CHECK(limit.update(true, 4000, true, 950, table, max) == 12);
    CHECK(limit.update(true, 4100, true, 950, table, max) == 8);
    CHECK(limit.update(true, 4200, false, 1000, table, max) == 7);
    CHECK(limit.update(true, 4300, false, 920, table, max) == 7);
    CHECK(limit.update(false, 4400, false, 790, table, 0) == 12);
    CHECK(limit.update(true, 4500, false, 949, table, max) == 12);
    CHECK(limit.update(true, 4600, false, 949, table, table.levels[10].khz) == 10);
    CHECK(limit.update(true, 4700, false, 999, table, max) == 8);
    CHECK(limit.update(false, 4800, false, 790, table, 0) == 12);
    CHECK(limit.update(true, 4900, false, 1000, table, max) == 7);
    CHECK(limit.update(true, 5000, false, 999, table, max) == 7);

    CHECK(limit.update(false, 5100, false, 790, table, 0) == 12);
    CHECK(limit.update(true, 5200, false, 950, table, max) == 12);
    CHECK(limit.update(true, 5300, false, -2049, table, max) == 12);
    CHECK(limit.update(true, 5600, false, 950, table, max) == 8);

    CHECK(limit.update(false, 5700, false, 750, table, 0) == 12);
    CHECK(limit.update(true, 5800, true, -2049, table, max) == 12);
    CHECK(limit.update(true, 5900, true, -2049, table, max) == 11);
    CHECK(limit.update(true, 6000, true, -2049, table, max) == 11);

    governor::CoolingRelease release{};
    CHECK(release.update(4, 10, true) == 4);
    CHECK(release.update(0, 20, true) == 4);
    CHECK(release.update(0, 1019, true) == 4);
    CHECK(release.update(0, 1020, true) == 3);
    CHECK(release.update(6, 1021, true) == 6);
    CHECK(release.update(0, 1022, false) == 0);
}

void testNewThreadQuantumRampAndPeriodicShortWorkers()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    constexpr uint64_t kUs = 192ULL;
    constexpr uint64_t kStep = 50ULL * kUs;
    constexpr uint64_t kPrimeMask = (1ULL << 6) | (1ULL << 7);

    // 1. Newly spawned CPU-bound thread on idle Perf and idle Prime driven strictly by realistic 10 ms
    //    XNU QUANTUM_EXPIRY ticks must jump immediately above OPP 0 at t = 0 and reach maxKhz by 60 ms
    //    with > 75% of max work over [0, 70 ms], while a second new thread on that busy core receives
    //    half of the remaining static capacity ((kUtilOne - core.rqFiUtil) / 2, fair.c:1314-1315).
    for (int domIdx = 0; domIdx < 2; ++domIdx) {
        const scmi::Domain &dom = domIdx ? prime : perf;
        const unsigned cpu = domIdx ? 6u : 0u;
        const uint64_t mask = 1ULL << cpu;
        const uint32_t maxKhz = dom.levels[15].khz;

        governor::Tracker tr{};
        tr.halfLife = 32000ULL * kUs;
        governor::SchedutilDomain sd{};
        sd.rateLimitAbs = uint64_t(governor::rateLimitUs(dom)) * kUs;
        sd.maxLevel = 15;
        uint32_t curLevel = 0;
        const scmi::FastChannel fc{&curLevel};

        governor::ThreadLoad first{};
        uint64_t ts = 10000ULL * kUs;
        tr.contextSwitch(cpu, ts, nullptr, &first, dom.levels[curLevel].khz, maxKhz);
        const unsigned t0Target =
            sd.clampLevel(scmi::slowestAtLeast(dom, tr.domainDemandKhz(mask, ts, dom.levels[curLevel].khz, maxKhz, maxKhz, unsigned(domIdx))));
        CHECK(sd.commitFast(fc, dom, t0Target, [ts] { return ts; }) > 0);
        CHECK(curLevel >= 8u);  // >= 2.2272 GHz Perf (OPP 9) / >= 2.7456 GHz Prime (OPP 8) at t = 0

        double workKhzMs = 0;
        for (unsigned q = 1; q <= 7; ++q) {
            workKhzMs += double(dom.levels[curLevel].khz) * 10.0;
            ts += 10000ULL * kUs;  // 10 ms XNU AMP quantum
            const uint32_t req = tr.domainDemandKhz(mask, ts, dom.levels[curLevel].khz, maxKhz, maxKhz, unsigned(domIdx));
            const unsigned target = sd.clampLevel(scmi::slowestAtLeast(dom, req));
            sd.commitFast(fc, dom, target, [ts] { return ts; }, governor::FastRequest::RiseOnly);
            if (q == 6) CHECK(dom.levels[curLevel].khz == maxKhz);
        }
        CHECK(workKhzMs > 0.75 * double(maxKhz) * 70.0);

        governor::ThreadLoad secondInfant{};
        ts += 10000ULL * kUs;
        tr.contextSwitch(cpu, ts, &first, &secondInfant, maxKhz, maxKhz);
        CHECK(tr.cores[cpu].rqUtil > governor::kUtilOne / 2);
        CHECK(tr.cores[cpu].rqFiUtil > governor::kUtilOne / 2);
        CHECK(secondInfant.util == (governor::kUtilOne - tr.cores[cpu].rqUtil) / 2);
        CHECK(secondInfant.fiUtil == (governor::kUtilOne - tr.cores[cpu].rqFiUtil) / 2);
        CHECK(secondInfant.fiUtil < governor::kUtilOne / 4);

        // Guard unsigned underflow if rqUtil/rqFiUtil ever saturates at or above kUtilOne.
        tr.cores[cpu].rqUtil = governor::kUtilOne;
        tr.cores[cpu].rqFiUtil = governor::kUtilOne + 1u;
        governor::ThreadLoad saturatedInfant{};
        ts += 100ULL * kUs;
        tr.contextSwitch(cpu, ts, &secondInfant, &saturatedInfant, maxKhz, maxKhz);
        CHECK(saturatedInfant.util == 0u && saturatedInfant.fiUtil == 0u);
    }

    // 2. Iso-work periodic light workload (12.5 Hz / 80 ms light Metal frame + 3x 4 ms short workers
    //    on Prime cores 6-7), verified for both persistent pooled worker threads and newly spawned
    //    short workers: completes every batch on schedule with 0% active residency in 2.84-3.32 GHz.
    for (bool pooledWorkers : {true, false}) {
        governor::Tracker tr{};
        tr.halfLife = 32000ULL * kUs;
        governor::SchedutilDomain sd{};
        sd.rateLimitAbs = uint64_t(governor::rateLimitUs(prime)) * kUs;
        sd.maxLevel = 15;
        uint32_t curLevel = 0;
        const scmi::FastChannel fc{&curLevel};
        const uint32_t maxKhz = prime.levels[15].khz;

        struct SimTask {
            double leftMcycles = 0;
            governor::ThreadLoad load{};
        } tasks[4]{};

        int running[2] = {-1, -1};
        uint64_t nextBatch = 10000ULL * kUs;
        uint64_t nextPoll = nextBatch + 100000ULL * kUs;
        const uint64_t warmAt = nextBatch + 8ULL * 80000ULL * kUs;
        const uint64_t end = nextBatch + 28ULL * 80000ULL * kUs;
        uint64_t activeTicks284To332 = 0, totalActiveTicks = 0;
        unsigned batches = 0;

        for (uint64_t t = nextBatch; t <= end; t += kStep) {
            if (t >= nextBatch && batches < 28) {
                tasks[0].leftMcycles += 1.5 * 2.2464;
                for (int i = 1; i <= 3; ++i) {
                    if (!pooledWorkers) tasks[i].load = {};
                    tasks[i].leftMcycles += 4.0 * 2.2464;
                }
                nextBatch += 80000ULL * kUs;
                ++batches;
            }
            int assigned[2] = {-1, -1};
            for (int idx = 0; idx < 4; ++idx) {
                if (tasks[idx].leftMcycles <= 0) continue;
                if (running[0] == idx && assigned[0] < 0) { assigned[0] = idx; continue; }
                if (running[1] == idx && assigned[1] < 0) { assigned[1] = idx; continue; }
                if (assigned[0] < 0) assigned[0] = idx;
                else if (assigned[1] < 0) assigned[1] = idx;
            }
            for (int c = 0; c < 2; ++c) {
                if (assigned[c] == running[c]) continue;
                governor::ThreadLoad *off = running[c] >= 0 ? &tasks[running[c]].load : nullptr;
                governor::ThreadLoad *on = assigned[c] >= 0 ? &tasks[assigned[c]].load : nullptr;
                const uint32_t curKhz = prime.levels[curLevel].khz;
                tr.contextSwitch(6 + unsigned(c), t, off, on, curKhz, maxKhz);
                running[c] = assigned[c];
                const uint32_t req = tr.domainDemandKhz(kPrimeMask, t, curKhz, maxKhz, maxKhz, 1);
                const unsigned target = sd.clampLevel(scmi::slowestAtLeast(prime, req));
                if (target != curLevel && sd.shouldUpdate(t)) {
                    sd.commitFast(fc, prime, target, [t] { return t; });
                }
            }
            if (t >= nextPoll) {
                const uint32_t curKhz = prime.levels[curLevel].khz;
                const uint32_t req = tr.domainDemandKhz(kPrimeMask, t, curKhz, maxKhz, maxKhz, 1);
                sd.commitFast(fc, prime, sd.clampLevel(scmi::slowestAtLeast(prime, req)), [t] { return t; });
                nextPoll += 100000ULL * kUs;
            }
            if (running[0] >= 0 || running[1] >= 0) {
                const uint32_t khz = prime.levels[curLevel].khz;
                if (t >= warmAt) {
                    totalActiveTicks += kStep;
                    if (khz >= 2841600u && khz <= 3321600u) activeTicks284To332 += kStep;
                }
                const double mc = khz / 1000.0 * (double(kStep) / double(kUs)) / 1e6;
                for (int c = 0; c < 2; ++c) {
                    if (running[c] >= 0) tasks[running[c]].leftMcycles -= mc;
                }
            }
        }
        CHECK(batches == 28 && totalActiveTicks > 0);
        CHECK(activeTicks284To332 == 0);
        for (const auto &task : tasks) CHECK(task.leftMcycles <= 0);
    }
}

#include "registered_callbacks.inc"

}  // namespace

int main()
{
    testJointBudget();
    testSkinFeedback();
    testPrimeProfiles();
    testCpuFullSpeedBelowPassiveTrip();
    testCpuStepsAtPassiveTrip();
    testCpuZonesShareTheCluster();
    testGpuStepsAtPassiveTrip();
    testGpuLevels();
    testXoTrips();
    testHotTripsReport();
    testStepWiseRules();
    testZoneBindings();
    testCoolingStateLevels();
    testMissingReadings();
    testGpuVoteFailures();
    testMultiThreadContinuityAndSubordinateInteractiveFloor();
    testUninterruptedQuantumRise();
    testLowPowerCap();
    registered_callbacks::testRegisteredQuantum();
    registered_callbacks::testUnregister(false);
    registered_callbacks::testUnregister(true);
    registered_callbacks::testUnregister(true, true);   // Secondary CPU with IPIs disabled
    registered_callbacks::testOldDispatchAfterRestart();
    registered_callbacks::testInputBoost();
    registered_callbacks::testDropWithoutIdleAndBackgroundFloorExclusion();
    testDelayedSecondDomainWrite();
    testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp();
    testNewThreadQuantumRampAndPeriodicShortWorkers();
    registered_callbacks::testShortBurstIdleDropWithoutStuckClock();
    registered_callbacks::testUtilEstSleepPreemptionAndContention();
    return 0;
}
