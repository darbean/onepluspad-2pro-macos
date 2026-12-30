// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Governor.h"
#include "JointBudget.h"
#include "ThermalEnvelope.h"
#include "Sm8750Bandwidth.h"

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

void testPollFeedback()
{
    const auto dom = makeDomain(kPrimeOpps);
    governor::SchedutilDomain ds{};
    ds.maxLevel = dom.count - 1;
    uint32_t get = dom.levels[0].key, set = get;
    scmi::FastChannel feedback{&get}, command{&set};
    uint64_t ticks = 100;
    const auto clock = [&] { return ++ticks; };
    CHECK(ds.readFast(feedback, 0, clock).updated == 0);
    CHECK(ds.commitFast(command, dom, 15, clock) == 15);
    get = dom.levels[9].key;
    const auto sample = ds.readFast(feedback, 1, clock);
    CHECK(sample.updated == ds.lastUpdate && sample.updated < sample.begin && sample.begin < sample.end);
    // Two writes after releasing the guard restore the target, not the generation.
    CHECK(ds.commitFast(command, dom, 2, clock) == 2);
    get = set;
    const auto changed = ds.readFast(feedback, 2, clock);
    CHECK(changed.target == 2 && sample.target == 15 && scmi::indexOfKey(dom, sample.key) == 9);
    CHECK(ds.commitFast(command, dom, 15, clock) == 15);
    get = UINT32_MAX;
    const auto again = ds.readFast(feedback, 3, clock);
    CHECK(again.target == sample.target && again.updated > sample.end && sample.changes != again.changes);
    CHECK(scmi::indexOfKey(dom, again.key) < 0);
    joint::Delivery delivery{};
    for (unsigned i = 0; i < 3; ++i)
        delivery.sample(kPrimeOpps[15], kPrimeOpps[9], sample.changes, sample.changes);
    CHECK(delivery.confirmed(999, kPrimeOpps[15], sample.changes) == 2);
    CHECK(!delivery.confirmed(999, kPrimeOpps[15], again.changes));
    delivery.sample(kPrimeOpps[15], kPrimeOpps[9], sample.changes, again.changes);
    CHECK(!delivery.target && !delivery.streak && delivery.stable == 2);
    // The first clean read after an invalid one re-establishes the baseline.
    delivery.sample(kPrimeOpps[15], kPrimeOpps[9], again.changes, again.changes);
    CHECK(delivery.stable == 2 && !delivery.streak);

    PassiveSample fresh{};
    fresh.record(1, 1035, true);
    fresh.record(3, 1051, false);
    fresh.record(4, 1051, true);
    CHECK(fresh.accepted == 0x1a && fresh.verified == 0x12 && fresh.sensor == 3 && fresh.peak == 1051);
    fresh = {};
    CHECK(!fresh.sensor && !fresh.accepted && !fresh.verified);
    fresh.record(12, -2048, false);
    CHECK(fresh.peak == -2048 && fresh.sensor == 12 && fresh.accepted == 4096 && !fresh.verified);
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
    CHECK(ds.clampLevel(scmi::slowestAtLeast(prime, governor::boostTargetKhz(1))) == primeCap);
    ds.maxLevel = 15;
    CHECK(prime.levels[ds.clampLevel(scmi::slowestAtLeast(prime, governor::boostTargetKhz(1)))].khz == 2438400u);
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

#include "registered_callbacks.inc"

// The DRAM steps with a frequency, never falls as it rises, and has an answer past the table.
void testMemorySteps()
{
    CHECK(governor::memoryKbps(0, 0) == 547 * 4000 && governor::memoryKbps(0, 748800) == 547 * 4000 &&
          governor::memoryKbps(0, 748801) == 1353 * 4000 && governor::memoryKbps(0, 3072000) == 3686 * 4000 &&
          governor::memoryKbps(0, 3532800) == 4761 * 4000);
    CHECK(governor::memoryKbps(1, 614400) == 547 * 4000 && governor::memoryKbps(1, 3513600) == 4224 * 4000 &&
          governor::memoryKbps(1, 4473600) == 4761 * 4000);
    for (unsigned d = 0; d < 2; ++d)
        for (uint32_t khz = 300000; khz < 4500000; khz += 19200)
            CHECK(governor::memoryKbps(d, khz) <= governor::memoryKbps(d, khz + 19200));
}

}  // namespace

extern "C" void sm8750_bandwidth(unsigned user, uint32_t average, uint32_t peak)
{
    registered_callbacks::reportMemory(user, average, peak);
}

void testSharedGuard()
{
    using namespace sm8750thermal::joint;
    Sensors s{};
    for (auto &v : s.value) v = {30000, 10000};
    Guard g{};
    auto poll = [&](uint64_t ms, bool charge, bool busy) {
        g.update(s, s.invalid(ms), ms, charge, busy, true);
    };
    s.value[Skin].mc = 57000;
    poll(10000,false,true);
    CHECK(!g.steps);
    poll(11000,false,true);
    CHECK(g.steps == 1);
    s.value[BatteryPlug].mc = 61754;
    s.value[Pm].stamp = 0;
    poll(11100,true,true);
    CHECK(g.steps == 2 && (g.source & (1u<<BatteryPlug)));
    poll(13000,false,false); // stale input cannot prove cooling
    CHECK(g.steps == 2);
    for (auto &v : s.value) v = {30000, 13000};
    s.value[BatteryPlug].mc = 53000;
    poll(13000,false,false);
    CHECK(g.steps == 2);
    s.value[BatteryPlug].mc = 47999;
    poll(13100,false,false);
    CHECK(g.steps == 1);
    poll(14100,false,false);
    CHECK(!g.steps);
    s.value[Pack].mc = 40000;
    poll(14200,false,true);
    CHECK(!g.steps);
    poll(14300,true,true);
    CHECK(g.steps == 1);
    s.value[Pack].mc = 39000;
    g.update(s, s.invalid(15400), 15400, false, true, false);
    CHECK(g.steps == 1 && g.source == (1u<<Pack));
    poll(15500,false,true);
    CHECK(!g.steps);
}

void testJointBudget()
{
    using namespace sm8750thermal;
    joint::Sensors s{};
    for (auto &v : s.value) v = {30000, 10000};
    CHECK(!s.invalid(10000));
    for (unsigned i = 0; i < joint::Count; ++i) {
        const unsigned ttl = i < joint::Skin ? 7000 : i == joint::Pack ? 10000 : 1800;
        s.value[i].stamp = 10002 - ttl;
        CHECK(!s.invalid(10002));
        CHECK(s.invalid(10003) == (1u << i));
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
    b.update(s, 10250, 1000, 0, true);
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
        s.value[joint::Pm] = {79000, ms};
        b.update(s, ms, 0, 1000, false);
    }
    CHECK(b.trend == 2000 && b.pressure == 1 && b.cpuSteps == 1 && !b.gpuSteps);
    s.value[joint::Pm].mc = 86000;
    for (unsigned ms = 16200; ms <= 17100; ms += 100) b.update(s, ms, 0, 1000, false);
    CHECK(b.pressure == 2 && b.cpuSteps == 2 && b.gpuSteps == 1);
}

static void testStaggeredProbes()
{
    using namespace sm8750thermal::joint;
    Sensors s{};
    for (auto &v : s.value) v = {30000, 10000};
    s.value[Pm].mc = 77000;
    s.value[Pmk].mc = 79500;
    Budget b{};
    for (unsigned ms = 10000; ms <= 15100; ms += 100) {
        if (ms % 1000 == 0)
            for (auto i : {Skin, Xo, Usb, BatteryPlug}) s.value[i].stamp = ms;
        CHECK(!s.invalid(ms));
        b.update(s, ms, 1000, 900, false);
    }
    CHECK(!b.pressure && !b.trend);
    s.value[Pm] = {79000, 15200}; // still cooler than Pmk, but rising
    CHECK(!s.invalid(15200));
    b.update(s, 15200, 1000, 900, false);
    CHECK(b.rise[Pm] == 1923 && b.trend == 1423 && b.pressure == 1);
    b.update(s, 15300, 1000, 900, false);
    CHECK(b.rise[Pm] == 1923 && b.anchor[Pm].stamp == 15200);
    s.value[Pm] = {76000, 15100};
    b.update(s, 15400, 1000, 900, false);
    CHECK(!b.rise[Pm]);

    // With the ADC unavailable a fresh battery sample can still trip and
    // eventually release its own guard. A stale reading cannot release it.
    s = {};
    Guard g{};
    s.value[Pack] = {43000, 20000};
    g.update(s, s.invalid(20000) | (1u<<10), 20000, false, true, true);
    CHECK(g.steps == 1 && g.source == (1u << Pack));
    g.update(s, s.invalid(31000) | (1u<<10), 31000, false, false, false);
    CHECK(g.steps == 1);
    s.value[Pack] = {39000, 32000};
    g.update(s, s.invalid(32000) | (1u<<10), 32000, false, false, true);
    CHECK(!g.steps && !g.source);
}

static void testInteractiveSources()
{
    governor::Tracker tr{};
    tr.halfLife = 32000;
    governor::ThreadLoad a{}, b{};
    unsigned sources = 0;
    for (unsigned t : {100u, 200u, 300u})
        tr.contextSwitch(0, t, t == 100 ? nullptr : &a, &a);
    CHECK(tr.domainInteractiveFloorKhz(1, 300, &sources) && sources == 1);
    unsigned cause = governor::Causes;
    const auto floor = governor::kInteractiveFloorKhz;
    // Demand tied with the interactive floor must still win. No losing source leaks.
    tr.cores[0].slot = (300ULL << 12) | 2048 | governor::kSlotOne;
    CHECK(tr.domainDemandKhz(1, 300, floor, floor, 0, 1, &cause, &sources) == floor);
    CHECK(cause == governor::Saturated && !sources);
    tr.cores[0].slot = (300ULL << 12) | 2048;
    tr.cores[0].fiSlot = tr.cores[0].slot;
    tr.storageBusy = true;
    sources = 3;
    CHECK(tr.domainDemandKhz(1, 300, floor, kPrimeOpps[15], 0, 1, &cause, &sources) ==
          governor::kInputBoostFloorPrimeKhz);
    CHECK(cause == governor::Input && !sources);
    CHECK(tr.domainDemandKhz(1, 300, floor, kPrimeOpps[15], floor, 1, &cause, &sources) == floor);
    CHECK(cause == governor::Ceiling && !sources);
    tr.storageBusy = false;
    for (unsigned t : {100u, 300u, 500u, 700u}) {
        tr.contextSwitch(1, t, nullptr, &b);
        if (t < 700) tr.contextSwitch(1, t+100, &b, nullptr);
    }
    CHECK(tr.domainInteractiveFloorKhz(2, 700, &sources) && sources == 2);
    CHECK(tr.domainInteractiveFloorKhz(3, 700, &sources) && sources == 3);
    tr.contextSwitch(1, 800, &b, nullptr);
    CHECK(!tr.domainInteractiveFloorKhz(2, 800, &sources) && !sources);
    tr.contextSwitch(1, 1900, nullptr, &b);
    CHECK(tr.domainInteractiveFloorKhz(2, 1900, &sources) && !sources);
}

static void testMigrationFloorBoundaries()
{
    using namespace sm8750thermal::governor;
    const auto migrate = [](bool prime, unsigned adaptive, bool active, bool fromIdle, uint32_t khz, unsigned score) {
        Tracker tr{};
        tr.halfLife = 32000;
        tr.adaptive = adaptive;
        ThreadLoad prev{}, next{};
        tr.contextSwitch(0, 1000, nullptr, &prev);
        tr.cores[0].burstSlot = (1000ULL << 14) | (active ? 2048u : 0u) | score;
        next.lastCore = 2;
        tr.contextSwitch(0, 1200, fromIdle ? nullptr : &prev, &next, khz, kPrimeOpps[15],
                         true, 0, true, false, prime);
        unsigned sources = 0;
        const auto floor = tr.coreInteractiveFloorKhz(0, 1200, &sources);
        CHECK(sources == (adaptive ? 0u : 1u));
        return floor;
    };
    CHECK(migrate(true, 0, true, false, kPrimeOpps[3], 768) == kInteractiveFloorKhz);
    CHECK(!migrate(false, 1, true, false, kPrimeOpps[3], 768));
    CHECK(!migrate(true, 1, false, false, kPrimeOpps[3], 768));
    CHECK(!migrate(true, 1, true, true, kPrimeOpps[3], 768));
    CHECK(!migrate(true, 1, true, false, kPrimeOpps[2], 768));
    CHECK(!migrate(true, 1, true, false, kPrimeOpps[4], 768));
    CHECK(!migrate(true, 1, true, false, kPrimeOpps[3], kInteractiveThreshold));

    // At the threshold one 10 us decay rounds back to 512. The second
    // switch sees the full 20 us, and the third cannot revive the floor.
    Tracker tr{};
    tr.halfLife = 32000;
    tr.adaptive = 1;
    ThreadLoad threads[4]{};
    tr.contextSwitch(0, 1000, nullptr, &threads[0]);
    tr.cores[0].burstSlot = (1000ULL << 14) | 2048u | kInteractiveThreshold;
    for (unsigned i = 1; i <= 3; ++i) {
        const unsigned now = 1000 + i * 10;
        threads[i].lastCore = 2;
        tr.contextSwitch(0, now, &threads[i - 1], &threads[i], kPrimeOpps[3], kPrimeOpps[15],
                         true, 0, true, false, true);
        CHECK(bool(tr.coreInteractiveFloorKhz(0, now)) == (i == 1));
    }
}

static void testPrimeIdleProjection()
{
    using namespace sm8750thermal;
    // A sibling can sample the shared domain just before a zero-work dispatch.
    // Neither the wall nor the frequency-invariant estimate should jump on wake.
    for (bool invariant : {false, true}) {
        governor::Tracker tr{};
        tr.halfLife = 32000;
        tr.adaptive = 1;
        auto &c = tr.cores[6];
        (invariant ? c.rqFiUtil : c.rqUtil) = 3 * governor::kUtilOne / 4;
        governor::ThreadLoad old{}, light{};
        light.stamp = 1000;
        tr.contextSwitch(6, 1000, &old, nullptr);
        const auto demand = [&] {
            return tr.domainDemandKhz(3ULL << 6, 33000, kPrimeOpps[15], kPrimeOpps[15], 0, 1);
        };
        const auto projected = demand();
        CHECK(scmi::slowestAtLeast(makeDomain(kPrimeOpps), projected) == 4);
        tr.contextSwitch(6, 33000, nullptr, &light, kPrimeOpps[15], kPrimeOpps[15], false);
        CHECK(demand() == projected);
        CHECK(tr.domainDemandKhz(3ULL << 6, 33000, kPrimeOpps[15], kPrimeOpps[15], kPrimeOpps[1], 1) ==
              kPrimeOpps[1]);
        tr.contextSwitch(6, 33001, &light, nullptr);
        CHECK(tr.domainDemandKhz(3ULL << 6, 33001 + 32 * tr.halfLife, kPrimeOpps[15], kPrimeOpps[15], 0, 1) == 0);
    }
}

static void testPredictionWindow()
{
    using namespace sm8750thermal;
    for (uint32_t rate : kPrimeOpps) CHECK(governor::windowCode(rate) * governor::kWindowUnitKhz == rate);
    for (uint32_t rate : kPerfOpps) CHECK(governor::windowCode(rate) * governor::kWindowUnitKhz == rate);
    // The opening frequency changed after a partly busy first window.
    governor::Tracker partial{};
    governor::ThreadLoad task{};
    partial.halfLife = 32;
    partial.adaptive = 1;
    partial.contextSwitch(0, 1, nullptr, nullptr, 2438400, 4320000);
    partial.contextSwitch(0, 2, nullptr, &task, 2438400, 4320000, true, 0, true);
    partial.contextSwitch(0, 9, &task, &task, 3072000, 4320000, true, 0, true);
    CHECK(partial.domainDemandKhz(1, 17, 3072000, 4320000, 0, 1) == 3840000);
    partial.contextSwitch(0, 17, &task, &task, 4089600, 4320000, true, 0, true);
    CHECK(partial.domainDemandKhz(1, 17, 4089600, 4320000, 0, 1) == 3840000);

    const scmi::Domain dom = makeDomain(kPrimeOpps);
    for (uint64_t start : {1ULL, 0xfffffffcULL}) {
        governor::Tracker tr{};
        governor::ThreadLoad ui{};
        tr.halfLife = 32;
        tr.adaptive = 1;
        unsigned why = 0;
        uint32_t clock = kPrimeOpps[6];
        auto demand = [&](unsigned age, uint32_t cap = 0) {
            const auto req = tr.domainDemandKhz(3, start+age, clock, kPrimeOpps[15], cap, 1, &why);
            clock = dom.levels[scmi::slowestAtLeast(dom, req)].khz;
            return clock;
        };
        tr.contextSwitch(0, start, nullptr, &ui, clock, kPrimeOpps[15], true, 0, true);
        CHECK(demand(8) == 3072000 && why == governor::Prediction);
        CHECK(demand(9) == 3072000 && why == governor::Prediction);
        // Close the projected window at the already raised clock, then switch again within it.
        tr.contextSwitch(0, start+10, &ui, &ui, clock, kPrimeOpps[15], true, 0, true);
        CHECK(demand(10) == 3072000);
        tr.contextSwitch(0, start+11, &ui, &ui, clock, kPrimeOpps[15], true, 0, true);
        CHECK(demand(11, kPrimeOpps[3]) == kPrimeOpps[3] && why == governor::Ceiling);
        CHECK(demand(12) == 3072000);
        tr.contextSwitch(0, start+16, &ui, &ui, clock, kPrimeOpps[15], true, 0, true);
        CHECK(demand(16) == kPrimeOpps[15] && why == governor::Sustained);
        tr.adaptive = 2;
        CHECK(demand(17) < kPrimeOpps[15] && why != governor::Sustained);
        tr.contextSwitch(0, start+17, &ui, &ui, clock, kPrimeOpps[15], true, 0, true);
        CHECK(demand(17) < kPrimeOpps[15] && why != governor::Sustained);
    }
}

static void testShortDemand()
{
    using namespace sm8750thermal;
    governor::Tracker tr{};
    tr.adaptive = 1;
    tr.halfLife = 32000;
    governor::ThreadLoad fractional{};
    tr.contextSwitch(3, 1999, nullptr, &fractional, 2400000, 4000000, true, 0, true);
    CHECK(tr.domainDemandKhz(8, 9000, 2400000, 4000000) < 3000000);
    CHECK(tr.domainDemandKhz(8, 10000, 2400000, 4000000) == 3000000);
    tr = {};
    tr.adaptive = 1;
    tr.halfLife = 32;
    governor::ThreadLoad ui{};
    tr.contextSwitch(0, 1, nullptr, &ui, 2400000, 4000000, true, 0, true);
    unsigned why = 0;
    CHECK(tr.domainDemandKhz(1, 9, 2400000, 4000000, 0, 1, &why) == 3000000);
    CHECK(why == governor::Prediction);
    CHECK(tr.domainDemandKhz(1, 17, 2400000, 4000000, 0, 1, &why) == 4000000);
    CHECK(why == governor::Sustained);
    tr.gate = 1;
    CHECK(tr.domainDemandKhz(1, 17, 2400000, 4000000, 0, 1, &why) < 4000000);
    CHECK(why == governor::Load && tr.gate == 1);
    tr.gate = 0;
    CHECK(tr.domainDemandKhz(1, 17, 2400000, 4000000, 2800000, 1, &why) == 2800000);
    CHECK(why == governor::Ceiling);
    tr.contextSwitch(0, 18, &ui, nullptr);
    tr.contextSwitch(1, 19, nullptr, &ui, 2400000, 4000000, true, 0, true);
    CHECK(ui.lastCore == 2 && !(tr.cores[1].burstSlot & 2048));
    CHECK((tr.cores[1].shortSlot & governor::Moved) != 0);
    CHECK(!tr.occupancy(0, 19));
    uint64_t peaks[2]{};
    CHECK(tr.occupancy(3, 400, peaks) == 500 && peaks[0] == 1000 && peaks[1] == 1000);
    CHECK(tr.occupancy(2, 400) == 1000);
    tr.contextSwitch(1, 401, &ui, &ui, 2400000, 4000000);
    CHECK(tr.occupancy(3, 440, peaks) == 500 && peaks[0] == 1000 && peaks[1] == 0);
    governor::ThreadLoad worker{};
    tr.contextSwitch(2, 1, nullptr, &worker);
    tr.contextSwitch(2, 9, &worker, &worker);
    tr.contextSwitch(2, 17, &worker, &worker);
    CHECK(tr.domainDemandKhz(4, 17, 1600000, 3500000) == 3500000);
    tr.contextSwitch(2, 18, &worker, nullptr);
    tr.contextSwitch(2, 24, nullptr, &worker);
    CHECK(tr.domainDemandKhz(4, 24, 1600000, 3500000) < 3500000);
    tr.contextSwitch(2, 25, &worker, nullptr);
    CHECK(tr.domainDemandKhz(4, 400, 1600000, 3500000) == 0);
    joint::Sensors s{};
    for (auto &v : s.value) v.mc = 30000;
    joint::Delivery v{};
    for (unsigned i = 0; i < 4; ++i) v.sample(4000, 3100, 1, 1);
    CHECK(v.stable == 3 && v.below == 3 && v.streak == 3);
    CHECK(v.confirmed(950, 4000, 1) == 3);
    CHECK(!v.confirmed(949, 4000, 1));
    CHECK(!v.confirmed(1000, 4100, 1));
    CHECK(!v.confirmed(1000, 4000, 3));  // changed away and back
    v.sample(4000, 3600, 1, 1);
    CHECK(v.stable == 4 && v.below == 3 && !v.streak);
    v.sample(4000, 3100, 2, 2);
    v.sample(4000, 0, 2, 2);
    v.sample(4000, 3100, 2, 2);
    CHECK(v.stable == 4 && !v.streak);
    // An effective one-step deferral requires board pressure without a
    // stronger raw guard. Repeat the same load at the upper trip below.
    for (auto &reading : s.value) reading.stamp = 100;
    s.value[joint::Skin].mc = 56000;
    for (auto i : {joint::Gpio2, joint::Subboard, joint::Xo}) s.value[i].mc = 55000;
    joint::Guard g{};
    g.update(s, s.invalid(1600), 1600, false, true, true);
    CHECK(!g.steps);
    joint::Budget b{};
    for (unsigned ms = 100; ms <= 1100; ms += 100) b.update(s, ms, 0, 0, false, 1000);
    CHECK(b.pressure == 2 && b.perfSteps == 1 && b.cpuSteps == 0);
    auto mixed = b;
    for (unsigned ms = 1200; ms <= 1600; ms += 100)
        mixed.update(s, ms, 1000, ms == 1200 ? 0 : 850, false, 1000, 0, 3);
    CHECK(mixed.perfSteps == 2 && mixed.cpuSteps == 1 && mixed.deferred[1]);
    CHECK(mixed.cpuSteps > g.steps);
    s.value[joint::Skin].mc = 66000;
    g.update(s, s.invalid(1650), 1650, false, true, true);
    CHECK(g.steps == 2 && g.steps > mixed.cpuSteps);
    auto urgent = mixed;
    urgent.update(s, 1650, 1000, 850, true, 1000, 0, 3);
    CHECK(urgent.cpuSteps == 2 && !urgent.deferred[1]);
    mixed.update(s, 1700, 1000, 850, false, 1000, 0, 3);
    CHECK(mixed.cpuSteps == 2 && !mixed.deferred[1]);
    b.update(s, 1200, 0, 0, false, 0);
    CHECK(!b.perfSteps && !b.gpuSteps);
}

int main()
{
    testPollFeedback();
    testSharedGuard();
    testJointBudget();
    testStaggeredProbes();
    testPrimeIdleProjection();
    testInteractiveSources();
    testPredictionWindow();
    testShortDemand();
    using namespace sm8750thermal;
    {
        scmi::Channel offline{};
        uint32_t maximum = 130, minimum = 100;
        CHECK(scmi::limitsGet(offline, 0, maximum, minimum) == scmi::kErrNoChannel);
        CHECK(maximum == 0 && minimum == 0);
        scmi::FastChannelDesc probe{};
        CHECK(scmi::describeFastChannel(offline, 0, scmi::kLimitsGet, 8, false, false, probe) == scmi::kErrNoChannel);
        CHECK(!probe.attributesRead && !probe.advertised && !probe.valid);
    }
    CHECK(joint::gpuDuty((96000ULL << 32) | 67200, 100) == 672);
    CHECK(joint::gpuDuty((112000ULL << 32) | 78400, 100) == 700);
    CHECK(joint::gpuDuty((96000ULL << 32) | 16000, 100) == 160);
    CHECK(!joint::gpuDuty((16000ULL << 32) | 16000, 100));
    CHECK(!joint::gpuDuty(0, 100));
    CHECK(joint::gpuDuty((70000ULL << 32) | 70000, 100) == 700);
    CHECK(!joint::gpuDuty((80000ULL << 32) | 80001, 100));
    CHECK(joint::gpuDuty((350000ULL << 32) | 350000, 350) == 1000);
    CHECK(!joint::gpuDuty((350000ULL << 32) | 350000, 351));
    CHECK(!joint::gpuDuty((69999ULL << 32) | 69999, 100));
    CHECK(joint::gpuDuty((70000ULL << 32) | 49000, 100) == 490);
    joint::Sensors sensors{};
    for (auto &v : sensors.value) v.mc = 30000;
    sensors.value[joint::Pack].mc = 41500;
    sensors.value[joint::Pm].mc = 75000;
    joint::Budget budget{};
    for (unsigned ms = 100; ms <= 5100; ms += 100) {
        for (auto &v : sensors.value) v.stamp = ms;
        if (ms == 5100) sensors.value[joint::Pm].mc = 79000;
        budget.update(sensors, ms, 0, 0, false);
    }
    CHECK(budget.pressure == 1 && !budget.cpuSteps && !budget.gpuSteps);

    governor::Tracker tracker{};
    tracker.halfLife = 32;
    tracker.adaptive = 1;
    governor::Tracker input{};
    input.adaptive = 1;
    input.halfLife = 32;
    CHECK(input.boostInput(1, 200));
    CHECK(!input.boostInput(20, 200));
    CHECK(!input.boostInput(19, 200));
    CHECK(input.boostFloorKhz(1, 32) == governor::kInputBoostFloorPrimeKhz);
    CHECK(input.boostFloorKhz(0, 33) == 0);
    CHECK(!input.boostInput(219, 200));
    CHECK(input.boostInput(419, 200));
    tracker.cores[0].slot = (1ULL << 12) | 2048 | 1024;
    CHECK(tracker.domainDemandKhz(1, 1, 4000000, 4000000, 0, 1) == governor::kInputBoostFloorPrimeKhz);
    tracker.cores[0].slot = (2ULL << 12) | 2048 | 1024;
    CHECK(tracker.domainDemandKhz(1, 2, 4000000, 4000000, 0, 1) == governor::kInputBoostFloorPrimeKhz);
    const auto rising = tracker.domainDemandKhz(1, 17, 4000000, 4000000, 0, 1);
    CHECK(rising > governor::kInputBoostFloorPrimeKhz && rising < 3600000);
    CHECK(tracker.domainDemandKhz(1, 66, 4000000, 4000000, 0, 1) == 4000000);
    CHECK(tracker.domainDemandKhz(1, 67, 4000000, 4000000, 3000000, 1) == 3000000);
    tracker.cores[0].slot = tracker.cores[0].fiSlot = (68ULL << 12) | 1024;
    tracker.gate = 1;
    CHECK(tracker.domainDemandKhz(1, 84, 4000000, 4000000, 0, 1) ==
          tracker.domainDemandKhz(1, 84, 4000000, 4000000));
    tracker.gate = 0;
    CHECK(tracker.domainDemandKhz(1, 84, 4000000, 4000000, 0, 1) <
          tracker.domainDemandKhz(1, 84, 4000000, 4000000));
    sm8750thermal::governor::PrimeFeedback feedback{};
    CHECK(feedback.target(1, 1, 0) == 920);
    CHECK(feedback.target(9, 1, 1024) == 800);
    CHECK(feedback.target(501, 1, 1024) == 800);
    CHECK(feedback.target(1001, 1, 0) == 920);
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
    testMemorySteps();
    registered_callbacks::testPolicyTransitions();
    registered_callbacks::testRegisteredQuantum();
    registered_callbacks::testCommittedTopSources();
    registered_callbacks::testIndependentTopSlots();
    registered_callbacks::testUnregister(false);
    registered_callbacks::testUnregister(true);
    registered_callbacks::testUnregister(true, true);   // Secondary CPU with IPIs disabled
    registered_callbacks::testOldDispatchAfterRestart();
    registered_callbacks::testInputBoost();
    registered_callbacks::testStorageBoost();
    registered_callbacks::testDropWithoutIdleAndBackgroundFloorExclusion();
    testDelayedSecondDomainWrite();
    testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp();
    registered_callbacks::testShortBurstIdleDropWithoutStuckClock();
    registered_callbacks::testPrimeReversals();
    registered_callbacks::testPrimeRunnableHandoff();
    registered_callbacks::testPrimeMigrationCarry();
    testMigrationFloorBoundaries();
    registered_callbacks::testEstimateFallsPerSleepNotPerPreemption();
    return 0;
}
