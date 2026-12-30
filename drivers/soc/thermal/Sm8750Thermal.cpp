// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// GPU ceiling ABI and SCMI/TSENS transport follow Sm8750Thermal, copyright 2026 Leo Zhang.
// Hardware reference: linux-sm8750 91cf63eb6f80c6dec942f7bdc95cb6b031677387 (erhai-v0.12.2),
// drivers/cpufreq/scmi-cpufreq.c, drivers/firmware/arm_scmi/{driver.c,perf.c,quirks.c},
// kernel/sched/cpufreq_schedutil.c, drivers/thermal/qcom/tsens-v2.c and arch/arm64/boot/dts/qcom/sm8750-erhai.dts.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <machine/machine_routines.h>
#include <Sm8750Bandwidth.h>
#include "Scmi.h"
#include "PmicAdc.h"
#include "ErhaiThermalConnectors.h"   // generated from board.toml [thermal] (board-header.py)
#include "Governor.h"
#include "JointBudget.h"
#include "ThermalEnvelope.h"
#include "Sm8750ThermalHid.h"
using namespace sm8750thermal;

extern "C" {
uint64_t erhai_gpu_activity();
void erhai_gpu_set_policy(unsigned policy);
uint32_t erhai_gpu_feedback(uint32_t *misses, uint64_t *quiet, bool *reachable, uint64_t *times);
void adreno830_dcvs_park(void);
void adreno830_dcvs_park_if_above(uint32_t requiredKhz);
// The fused bin's GPU levels in kHz, lowest first, up to the effective top; returns how many.
uint32_t erhai_gpu_levels_khz(uint32_t *khz, uint32_t capacity);
// The reported thermal state (envelope::Stage), -1 while unknown: before the first poll and after stop.
volatile int32_t sm8750_thermal_state = -1;
int reboot_kernel(int howto, char *message);
}

namespace {
// Mode 2 switches on scheduler events (Governor.h); the poll reads TSENS, applies the cooling states and publishes.
constexpr unsigned kThermalPeriodMs = 100;
// The XO and connector thermistors are read every second: the XO zone's trip-crossing latency.
constexpr uint64_t kXoPollTicks = 1000 / kThermalPeriodMs, kLogPollTicks = 60000 / kThermalPeriodMs;
constexpr bool shouldPollXo(uint64_t tickNum) { return (tickNum % kXoPollTicks) == 0; }
constexpr bool shouldLog(uint64_t tickNum) { return (tickNum % kLogPollTicks) == 0; }
static_assert(shouldPollXo(0) && shouldLog(0) && shouldPollXo(kLogPollTicks) && shouldLog(kLogPollTicks),
              "periodic log ticks must coincide with XO ADC poll ticks");
int cpuMode = 2, fixed0 = 0, fixed1 = 0, cap0 = 0, cap1 = 0, allClusters = 0;
int extraSensors = 0, tuningProfile = 3;
bool lowPower = false;   // macOS Low Power Mode, from Sm8750Policy's "sm8750-thermal-profile"
int config SYSCTL_HANDLER_ARGS;
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, erhai_power, CTLFLAG_RW, 0, "Erhai board telemetry");
SYSCTL_OID_MANUAL(_kern_erhai_power, OID_AUTO, profile, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
                  &tuningProfile, 0, config, "I", "0 stock, 1 Prime, 2 GPU, 3 both, 4 shared budget");
SYSCTL_OID_MANUAL(_kern_erhai_power, OID_AUTO, extra_sensors, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
                  &extraSensors, 0, config, "I", "Extra board ADC telemetry (0/1)");
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, erhai_cpu, CTLFLAG_RW, 0, "CPU frequency policy");
#define CPU_CTL(name, ptr, description) \
    SYSCTL_OID_MANUAL(_kern_erhai_cpu, OID_AUTO, name, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED, ptr, 0, config, "I", description)
CPU_CTL(mode, &cpuMode, "0 boot, 1 fixed, 2 schedutil governor");
CPU_CTL(all_clusters, &allClusters, "Allow utility/background thread groups on all CPU clusters");
CPU_CTL(fixed0_khz, &fixed0, "Domain 0 fixed kHz; 0 firmware maximum");
CPU_CTL(fixed1_khz, &fixed1, "Domain 1 fixed kHz; 0 firmware maximum");
CPU_CTL(cap0_khz, &cap0, "Domain 0 ceiling; 0 firmware maximum");
CPU_CTL(cap1_khz, &cap1, "Domain 1 ceiling; 0 firmware maximum");
struct sysctl_oid *controls[] = {&sysctl__kern_erhai_cpu, &sysctl__kern_erhai_cpu_mode,
    &sysctl__kern_erhai_cpu_fixed0_khz, &sysctl__kern_erhai_cpu_fixed1_khz,
    &sysctl__kern_erhai_cpu_cap0_khz, &sysctl__kern_erhai_cpu_cap1_khz,
    &sysctl__kern_erhai_cpu_all_clusters, &sysctl__kern_erhai_power, &sysctl__kern_erhai_power_extra_sensors,
    &sysctl__kern_erhai_power_profile};
uint64_t nowUs(void *) {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}
void delayUs(void *, uint32_t us) {
    if (us >= 1000) IOSleep((us + 999) / 1000);
    else IODelay(us);
}
struct Region {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        auto *mem = IODeviceMemory::withRange(pa, bytes);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (map) base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return map;
    }
    uint32_t read(unsigned offset) const { return base[offset / 4]; }
    void write(unsigned offset, uint32_t value) {
        base[offset / 4] = value;
        __builtin_arm_dsb(0xf);
    }
    void close() { OSSafeReleaseNULL(map); base = nullptr; }
};
struct MmioMap {
    IOMemoryMap *map = nullptr;
    volatile void *addr = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        if (!pa || !bytes) return false;
        const uint64_t page = pa & ~0xfffULL;
        const uint64_t offset = pa & 0xfffULL;
        const uint64_t span = (offset + bytes + 0xfffULL) & ~0xfffULL;
        auto *mem = IODeviceMemory::withRange(page, span);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        addr = reinterpret_cast<volatile void *>(map->getVirtualAddress() + offset);
        return true;
    }
    void close() { OSSafeReleaseNULL(map); addr = nullptr; }
};
// The connector thermistors' last good readings, for the charge pump driver (sm8750_thermal_connector). The lock lives
// as long as the kernel: a reader may come at any time.
struct ConnectorReading { int32_t milliC; uint64_t atMs; bool valid; };
constexpr unsigned kConnectors = sizeof(adc::connectors) / sizeof(adc::connectors[0]);
IOSimpleLock *connectorLock;
ConnectorReading connectorReadings[kConnectors];
void storeConnector(unsigned i, const ConnectorReading &r) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOSimpleLockLock(lock);
    connectorReadings[i] = r;
    IOSimpleLockUnlock(lock);
}
void halt(thread_call_param_t, thread_call_param_t) {
    static char reason[] = "Critical TSENS temperature";
    reboot_kernel(RB_HALT, reason);
}
#include "SchedulerCallbacks.inc"
int config SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(static_cast<int *>(arg1), __ATOMIC_RELAXED);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || (arg1 == &cpuMode && value > 2)) return EINVAL;
    if ((arg1 == &allClusters || arg1 == &extraSensors) && value > 1) return EINVAL;
    if (arg1 == &tuningProfile && value > 4) return EINVAL;
    if (arg1 == &cpuMode && value == 2 && !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE))
        return EOPNOTSUPP;
    __atomic_store_n(static_cast<int *>(arg1), value, __ATOMIC_RELAXED);
    return 0;
}
void setArray(IOService *service, const char *name, const uint64_t *values, unsigned count) {
    auto *array = OSArray::withCapacity(count);
    for (unsigned i = 0; array && i < count; ++i) {
        auto *number = OSNumber::withNumber(values[i], 64);
        if (number) array->setObject(number);
        OSSafeReleaseNULL(number);
    }
    if (array) service->setProperty(name, array);
    OSSafeReleaseNULL(array);
}
bool gpuCeiling(unsigned khz) {
    auto *matching = IOService::serviceMatching("Sm8750Gpu");
    auto *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!service) return false;
    auto ret = service->callPlatformFunction("sm8750-gpu-ceiling", false,
                           reinterpret_cast<void *>(uintptr_t(khz)), nullptr, nullptr, nullptr);
    service->release();
    return ret == kIOReturnSuccess;
}
}
// The last good reading of the connector thermistor `name` (board.toml [thermal]) and its uptime in ms: 0, or -61 for
// a channel without one (not read yet, or failed for the boot), -2 for a name that is not a connector.
extern "C" int sm8750_thermal_connector(const char *name, int32_t *milliC, uint64_t *atMs) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; name && i < kConnectors; ++i) {
        if (strcmp(adc::connectors[i].name, name)) continue;
        if (!lock) return -61;
        IOSimpleLockLock(lock);
        const ConnectorReading r = connectorReadings[i];
        IOSimpleLockUnlock(lock);
        if (!r.valid) return -61;
        *milliC = r.milliC;
        *atMs = r.atMs;
        return 0;
    }
    return -2;
}
extern "C" void sm8750_cpu_input_boost(void) { boostInputNow(); }
extern "C" void sm8750_cpu_storage_boost(bool busy) { boostStorage(busy); }

class Sm8750Thermal : public IOService {
    OSDeclareDefaultStructors(Sm8750Thermal)
    Region tm[4], shm, mbox, spmi[4];
    MmioMap fcSetChanMap[2], fcSetDbMap[2], fcGetMap[2], fcLimitsMap[2];
    adc::Adc adc;
    bool adcReady = false;
    scmi::Channel channel;
    scmi::Domain domains[2]{};
    scmi::FastChannel fcGet[2]{};
    int saved[2] = {-1, -1}, applied[2] = {-1, -1};
    uint64_t boostSamples[2]{};
    uint64_t residency[2][scmi::kMaxLevels]{}, residencyStamp[2]{};
    int residencyLevel[2] = {-1, -1};
    bool taskDemand = false, fastSwitchReady = false;
    char fastSwitchReason[128]{};
    int appliedClassPolicy = -1;
    void applyClassPolicy();
    envelope::Zones zones{};
    int hottestDeciC[3] = {-2049, -2049, -2049};   // the passive zones of CPU cluster 0, CPU cluster 1 and the GPU
    envelope::GpuVote gpuVote{};
    int publishedThermalState = -1;
    uint32_t publishedWarningLevel = UINT32_MAX;
    uint32_t publishedSpeedLimitPct = 0;
    unsigned onlineCpuCount = 8;
    const OSSymbol *symThermalWarning = nullptr;
    const OSSymbol *symCpuPowerLimits = nullptr;
    adc::Err connectorErr[sizeof(adc::connectors) / sizeof(adc::connectors[0])]{};
    bool halting = false, attached = false;
    uint64_t polls = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    thread_call_t shutdownCall = nullptr;
    bool prepareHardware();
    void startPolling();
    void initScmi();
    void initAdc();
    void readConnectors();
    static constexpr unsigned probeCount = sizeof(adc::probes) / sizeof(adc::probes[0]);
    adc::Err probeErrors[probeCount]{};
    unsigned probeIndex = 0;
    bool probing = false;
    joint::Delivery delivery[2]{};
    unsigned occupancy[2]{};
    unsigned policy = 0, epoch = 0;
    joint::Sensors sensors{};
    joint::Budget budget{};
    joint::Guard guard{};
    uint64_t currentSample = 0, guardPoll = 0;
    unsigned guardRun = 0;
    static_assert(probeCount == unsigned(joint::Skin), "joint input layout");
    struct JointSample { uint64_t activity, cpu, gpu, misses, quiet; };
    bool selectPolicy(unsigned requested, bool force);
    JointSample updateBudget(bool due, uint64_t now, unsigned gpuLevels);
    unsigned confirmedGap(unsigned d) const {
        const auto target = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_ACQUIRE);
        return delivery[d].confirmed(occupancy[d], target,
            __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED));
    }
    void sampleProbe(bool due);
    void publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC);
    unsigned scaleCpu(unsigned domain, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical,
                      const envelope::PassiveSample &fresh);
    void poll();
    void cleanup();
    static void tick(OSObject *owner, IOTimerEventSource *) { static_cast<Sm8750Thermal *>(owner)->poll(); }
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4) override;
};
OSDefineMetaClassAndStructors(Sm8750Thermal, IOService)

void Sm8750Thermal::initScmi() {
    fastSwitchReady = false;
    fastSwitchReason[0] = 0;
    for (auto &lock : schedState.fcLock)
        if (!lock) lock = IOSimpleLockAlloc();
    if (!schedState.fcLock[0] || !schedState.fcLock[1] || !shm.open(scmi::kShmemTx, 4096) || !mbox.open(scmi::kMboxTx, 4096)) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi transport setup failed");
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        return;
    }
    channel.io = {this,
        [](void *p, uint32_t o) { return static_cast<Sm8750Thermal *>(p)->shm.read(o); },
        [](void *p, uint32_t o, uint32_t v) { static_cast<Sm8750Thermal *>(p)->shm.write(o, v); },
        [](void *p) { static_cast<Sm8750Thermal *>(p)->mbox.write(scmi::kDoorbell, 1); }, nowUs, delayUs};
    scmi::Protocol protocol{};
    int r = scmi::queryProtocol(channel, protocol);
    if (r) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi protocol unavailable (%d)", r);
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        IOLog("Sm8750Thermal: SCMI protocol unavailable (%d)\n", r);
        return;
    }
    int32_t fcSetStatus[2] = {-1, -1};
    bool anyDomain = false, allFast = true;
    for (unsigned d = 0; d < 2 && d < protocol.domains; ++d) {
        r = scmi::describeDomain(channel, protocol.version, d, domains[d]);
        if (r) domains[d].count = 0;
        if (domains[d].count) {
            anyDomain = true;
            scmi::DomainFastChannels fcDesc{};
            scmi::describeDomainFastChannels(channel, domains[d], d, fcDesc);
            fcSetStatus[d] = fcDesc.setStatus;
            if (fcDesc.get.valid && fcGetMap[d].open(fcDesc.get.chanAddr, fcDesc.get.chanSize)) {
                fcGet[d].chan = reinterpret_cast<volatile uint32_t *>(fcGetMap[d].addr);
                fcGet[d].rateLimitUs = fcDesc.get.rateLimitUs;
            }
            if (fcDesc.set.valid && fcSetChanMap[d].open(fcDesc.set.chanAddr, fcDesc.set.chanSize)) {
                if (!fcDesc.set.hasDoorbell || fcSetDbMap[d].open(fcDesc.set.dbAddr, fcDesc.set.dbWidth)) {
                    schedState.fcSet[d].chan = reinterpret_cast<volatile uint32_t *>(fcSetChanMap[d].addr);
                    schedState.fcSet[d].db = fcSetDbMap[d].addr;
                    schedState.fcSet[d].dbWidth = fcDesc.set.dbWidth;
                    schedState.fcSet[d].dbSet = fcDesc.set.dbSet;
                    schedState.fcSet[d].dbPreserve = fcDesc.set.dbPreserve;
                    schedState.fcSet[d].rateLimitUs = fcDesc.set.rateLimitUs;
                } else {
                    fcSetChanMap[d].close();
                }
            }
            if (!domains[d].canSet || !schedState.fcSet[d].ready()) {
                allFast = false;
                if (!fastSwitchReason[0]) {
                    if (!domains[d].canSet)
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u cannot set level", d);
                    else if (!(domains[d].attributes & scmi::kDomFastChannel))
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u has no fastchannel attribute", d);
                    else if (fcSetStatus[d])
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel status %d (%s)",
                                 d, fcSetStatus[d], scmi::statusName(fcSetStatus[d]));
                    else
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel map failed", d);
                }
            }
            if (!fcGet[d].ready() || !scmi::fastLevelGet(fcGet[d], domains[d], saved[d]))
                scmi::levelGet(channel, domains[d], d, saved[d]);
            applied[d] = saved[d];
            char name[48];
            snprintf(name, sizeof(name), "cpu%u-boot-khz", d);
            if (saved[d] >= 0) setProperty(name, domains[d].levels[saved[d]].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-levels-khz", d);
            uint32_t levels[scmi::kMaxLevels];
            for (unsigned i = 0; i < domains[d].count; ++i) levels[i] = domains[d].levels[i].khz;
            setProperty(name, levels, domains[d].count * sizeof(uint32_t));
            snprintf(name, sizeof(name), "cpu%u-levels-key", d);
            for (unsigned i = 0; i < domains[d].count; ++i) levels[i] = domains[d].levels[i].key;
            setProperty(name, levels, domains[d].count * sizeof(uint32_t));
            snprintf(name, sizeof(name), "cpu%u-sustained-khz", d);
            setProperty(name, domains[d].sustainedKhz, 32);
            snprintf(name, sizeof(name), "cpu%u-max-khz", d);
            setProperty(name, domains[d].levels[domains[d].count - 1].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-can-set", d);
            setProperty(name, domains[d].canSet);
            snprintf(name, sizeof(name), "cpu%u-fc-set", d);
            setProperty(name, schedState.fcSet[d].ready());
            snprintf(name, sizeof(name), "cpu%u-fc-get", d);
            setProperty(name, fcGet[d].ready());
        }
        IOLog("Sm8750Thermal: SCMI domain %u levels %u status %d fcSet %d(%s) fcGet %d(%s)\n",
              d, domains[d].count, r,
              schedState.fcSet[d].ready() ? 1 : 0, scmi::statusName(fcSetStatus[d]),
              fcGet[d].ready() ? 1 : 0, fcGet[d].ready() ? "ready" : "msg");
    }
    fastSwitchReady = anyDomain && allFast;
    // Optional read-only diagnostics after both mandatory domains are ready.
    // Never issue blocking limits queries in the thermal poll.
    for (unsigned d = 0; fastSwitchReady && d < 2; ++d) {
        if (channel.lastError) break;
        if (!domains[d].count || !fcGet[d].ready()) continue;
        scmi::FastChannelDesc desc{};
        const auto status = scmi::describeFastChannel(channel, d, scmi::kLimitsGet, 8, false, false, desc);
        const bool aligned = desc.valid && !(desc.chanAddr & 3);
        const bool mapped = aligned && fcLimitsMap[d].open(desc.chanAddr, desc.chanSize);
        char key[48];
        snprintf(key, sizeof(key), "cpu%u-fc-limits", d);
        setProperty(key, mapped);
        const char *stage = !desc.attributesRead ? "attributes" : !desc.advertised ? "not-advertised" :
                            status ? "descriptor" : !aligned ? "alignment" : !mapped ? "mapping" : "ready";
        snprintf(key, sizeof(key), "cpu%u-limits-stage", d);
        setProperty(key, stage);
        snprintf(key, sizeof(key), "cpu%u-limits-probe-status", d);
        setProperty(key, uint32_t(status), 32);
        if (!mapped && desc.attributesRead && !channel.lastError) {
            uint32_t hi, lo;
            const auto result = scmi::limitsGet(channel, d, hi, lo);
            snprintf(key, sizeof(key), "cpu%u-limits-boot-status", d);
            setProperty(key, uint32_t(result), 32);
            if (!result) {
                const uint64_t keys[] = {hi, lo};
                snprintf(key, sizeof(key), "cpu%u-limits-boot-keys", d);
                setArray(this, key, keys, 2);
            }
        }
    }
    if (fastSwitchReady) {
        __atomic_store_n(&schedState.fastSwitchReady, 1u, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", true);
    } else {
        if (!fastSwitchReason[0]) snprintf(fastSwitchReason, sizeof(fastSwitchReason), "no perf domains");
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        IOLog("Sm8750Thermal: mode 2 unavailable (%s); running in mode 0\n", fastSwitchReason);
    }
}

void Sm8750Thermal::initAdc() {
    using namespace adc;
    if (!spmi[0].open(kSpmiCore, kCoreBytes) || !spmi[1].open(kSpmiCnfg, kCnfgBytes) ||
        !spmi[2].open(kSpmiObsv, kObsvBytes)) return;
    Io io = {spmi, [](void *p, Win w, uint32_t o) { return static_cast<Region *>(p)[unsigned(w)].read(o); },
          [](void *p, Win w, uint32_t o, uint32_t v) { static_cast<Region *>(p)[unsigned(w)].write(o, v); }, delayUs, nowUs};
    if (adc.find(io) != Err::none ||
        !spmi[3].open(kSpmiChnls + uint64_t(kChnlStride) * adc.where.apid, kChnlBytes)) return;
    Survey survey;
    if (adc.survey(survey) != Err::none) return;
    adc.enableWrites();
    adcReady = true;
}

// Optional telemetry runs after the charging checks, one channel per XO poll.
void Sm8750Thermal::sampleProbe(bool due) {
    const bool on = adcReady && (policy >= 3 || __atomic_load_n(&extraSensors, __ATOMIC_RELAXED));
    char key[48];
    if (!on && probing) {
        for (const auto &c : adc::probes) {
            const char *suffixes[] = {"status", "code", "mC", "stamp-ms"};
            for (const char *suffix : suffixes) {
                snprintf(key, sizeof(key), "%s-%s", c.name, suffix);
                removeProperty(key);
            }
        }
        for (unsigned i = 0; i < probeCount; ++i) sensors.value[i] = {};
        probeIndex = 0;
        probing = false;
    }
    if (!on || !due) return;
    probing = true;
    const unsigned i = probeIndex;
    probeIndex = (i + 1) % probeCount;
    const auto &c = adc::probes[i];
    auto &err = probeErrors[i];
    adc::Reading r;
    if (err == adc::Err::none) {
        err = adc.convert(c, r);
        if (err == adc::Err::none && (r.milliC < adc::kMinMilliC || r.milliC > adc::kMaxMilliC))
            err = adc::Err::implausible;
    }
    sensors.value[i] = {r.milliC, err == adc::Err::none ? nowUs(nullptr)/1000 : 0};
    snprintf(key, sizeof(key), "%s-status", c.name);
    setProperty(key, adc::errName(err));
    snprintf(key, sizeof(key), "%s-mC", c.name);
    if (err == adc::Err::none) setProperty(key, uint64_t(uint32_t(r.milliC)), 32);
    else removeProperty(key);
    snprintf(key, sizeof(key), "%s-code", c.name);
    if (err == adc::Err::none) setProperty(key, r.code, 32);
    else removeProperty(key);
    snprintf(key, sizeof(key), "%s-stamp-ms", c.name);
    if (err == adc::Err::none) setProperty(key, sensors.value[i].stamp, 64);
    else removeProperty(key);
    if (adc.stopped != adc::Err::none) adcReady = false;
}

// The connector thermistors (board.toml [thermal]), published for the charge pump's guard. A channel that fails stays
// off for the boot with its reason published, as the ADC driver's per-channel errors mean.
void Sm8750Thermal::readConnectors() {
    for (unsigned i = 0; i < sizeof(adc::connectors) / sizeof(adc::connectors[0]) && adcReady; ++i) {
        const auto &c = adc::connectors[i];
        if (connectorErr[i] != adc::Err::none) continue;
        adc::Reading reading;
        connectorErr[i] = adc.convert(c, reading);
        char key[48];
        snprintf(key, sizeof(key), "%s-code", c.name);
        setProperty(key, reading.code, 32);
        snprintf(key, sizeof(key), "%s-status", c.name);
        setProperty(key, adc::errName(connectorErr[i]));
        snprintf(key, sizeof(key), "%s-mC", c.name);
        storeConnector(i, {reading.milliC, nowUs(nullptr) / 1000, connectorErr[i] == adc::Err::none});
        if (connectorErr[i] == adc::Err::none) setProperty(key, uint64_t(uint32_t(reading.milliC)), 32);
        else {
            removeProperty(key);
            IOLog("Sm8750Thermal: %s unavailable (%s)\n", c.name, adc::errName(connectorErr[i]));
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
    }
}

void Sm8750Thermal::applyClassPolicy() {
    const int value = __atomic_load_n(&allClusters, __ATOMIC_RELAXED);
    if (value == appliedClassPolicy) return;
    // AMP's default, kept as on a Mac: utility and background work stays on the six-core cluster. A unit of work costs
    // 25-70 % more on the two Prime cores (the firmware's energy model), and eight background threads allowed onto them
    // ran at 86-95 C, 104 C peaks, against 64 C confined, for 25 % less throughput nobody waits for.
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, value != 0);
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, value != 0);
    appliedClassPolicy = value;
    setProperty("all-clusters", value != 0);
}

void Sm8750Thermal::publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC) {
    const int32_t stateVal = static_cast<int32_t>(stage);
    const uint32_t warnLevel = envelope::iopmThermalWarningLevel(stage);
    __atomic_store_n(&sm8750_thermal_state, stateVal, __ATOMIC_RELEASE);
    setProperty("thermal-state", uint64_t(uint32_t(stateVal)), 32);
    setProperty("thermal-warning-level", warnLevel, 32);
    setProperty("cpu-speed-limit", speedLimitPct, 32);
    if (peakCpuDeciC > -2049)
        setProperty("hottest-cpu-deci-c", uint64_t(uint32_t(peakCpuDeciC)), 32);

    IOPMrootDomain *root = getPMRootDomain();
    if (root && symThermalWarning && warnLevel != publishedWarningLevel) {
        if (root->systemPowerEventOccurred(symThermalWarning, warnLevel) == kIOReturnSuccess)
            publishedWarningLevel = warnLevel;
    }
    if (root && symCpuPowerLimits && (speedLimitPct != publishedSpeedLimitPct || stateVal != publishedThermalState)) {
        OSDictionary *limits = OSDictionary::withCapacity(3);
        OSNumber *speedNum = OSNumber::withNumber(speedLimitPct, 32);
        OSNumber *cpusNum = OSNumber::withNumber(onlineCpuCount, 32);
        OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
        if (limits && speedNum && cpusNum && schedNum) {
            limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum);
            limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum);
            limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum);
            if (root->systemPowerEventOccurred(symCpuPowerLimits, limits) == kIOReturnSuccess)
                publishedSpeedLimitPct = speedLimitPct;
        }
        OSSafeReleaseNULL(schedNum);
        OSSafeReleaseNULL(cpusNum);
        OSSafeReleaseNULL(speedNum);
        OSSafeReleaseNULL(limits);
    }
    if (stateVal != publishedThermalState) {
        IOLog("Sm8750Thermal: thermal state %d -> %d (IOPM warning %u, CPU speed limit %u%%, peak CPU %d deci-C)\n",
              publishedThermalState, stateVal, warnLevel, speedLimitPct, peakCpuDeciC);
        publishedThermalState = stateVal;
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
    }
}

unsigned Sm8750Thermal::scaleCpu(unsigned d, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical,
                                 const envelope::PassiveSample &fresh) {
    auto &dom = domains[d];
    if (!dom.count) return 0;
    const int rawMode = __atomic_load_n(&cpuMode, __ATOMIC_RELAXED);
    const int effectiveMode = (rawMode == 2 && !fastSwitchReady) ? 0 : rawMode;
    const unsigned cap = governor::effectiveCapKhz(__atomic_load_n(d ? &cap1 : &cap0, __ATOMIC_RELAXED),
                                                   __atomic_load_n(&lowPower, __ATOMIC_RELAXED));
    const unsigned fixed = __atomic_load_n(d ? &fixed1 : &fixed0, __ATOMIC_RELAXED);

    unsigned ceiling = dom.count - 1;
    if (critical) {
        ceiling = 0;
    } else {
        if (effectiveMode == 0 && saved[d] >= 0) ceiling = unsigned(saved[d]);
        else if (effectiveMode == 1 && fixed) ceiling = scmi::fastestAtMost(dom, fixed);
        if (cap) {
            const unsigned capLevel = scmi::fastestAtMost(dom, cap);
            if (ceiling > capLevel) ceiling = capLevel;
        }
        if (ceiling > thermalCeilingLevel) ceiling = thermalCeilingLevel;
    }

    auto &ds = schedState.sched[d];
    const uint32_t curKhz = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
    const uint32_t thermalCapKhz = dom.levels[ceiling].khz;
    unsigned cause = governor::Ceiling, sources = 0;
    governor::Demand winner;
    const uint32_t reqKhz = (taskDemand && !critical)
        ? tracker.domainDemandKhz(schedState.domainMask[d], now, curKhz, schedState.maxKhz[d], thermalCapKhz, d,
                                  &cause, d == 1 ? &sources : nullptr, &winner)
        : 0;

    int status = 0;
    PrimeReversals reversals{};
    governor::SchedutilDomain::Feedback feedback{};
    struct {
        uint64_t poll, updated, changes;
        TopSources sources;
    } top{};
    static_assert(sizeof(top) == 20 * sizeof(uint64_t), "top source layout");
    const bool paired = policy && !critical && effectiveMode == 2 && dom.canSet &&
                        schedState.fcSet[d].ready() && fcGet[d].ready();
    if (schedState.fcSet[d].ready()) {
        FcGuard guard(schedState.fcLock[d]);
        // A fast write between the poll and this lock cancels a provisional
        // deferral, even when a second write restored the old target.
        if (!critical && budget.deferred[d] && confirmedGap(d) < 2) {
            budget.deferred[d] = false;
            (d ? budget.cpuSteps : budget.perfSteps) = budget.pressure;
            const unsigned limit = envelope::cpuCeilingLevel(dom, budget.pressure);
            if (thermalCeilingLevel > limit) thermalCeilingLevel = limit;
            if (ceiling > limit) ceiling = limit;
        }
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet) {
            const unsigned current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
            const unsigned desired = (critical || effectiveMode != 2 || current > ceiling) ? ceiling
                : scmi::slowestAtLeast(dom, reqKhz);
            auto request = governor::FastRequest::Demand;
            if (critical || (current > ceiling && (current > thermalCeilingLevel ||
                                                   (cap && dom.levels[current].khz > cap)))) {
                request = governor::FastRequest::Clamp;
            } else if (effectiveMode != 2 && applied[d] < 0) {
                request = governor::FastRequest::SetUnknown;
            }
            const int committed = ds.commitFast(schedState.fcSet[d], dom, desired, mach_absolute_time, request);
            if (committed >= 0) {
                setFrequency(d, dom.levels[committed].khz,
                    critical || effectiveMode != 2 || current > ceiling || unsigned(committed) < desired
                        ? unsigned(governor::Ceiling) : cause, sources, reqKhz, winner);
                if (!critical || applied[d] != committed)
                    __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                applied[d] = committed;
            } else if (effectiveMode == 2) {
                applied[d] = int(current);
            }
        }
        if (d == 1) reversals = schedState.prime;
        if (paired) {
            const auto changes = __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED);
            feedback = ds.readFast(fcGet[d], changes, mach_absolute_time);
            top.sources = schedState.top[d];
        }
    } else {
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet && (critical || applied[d] < 0 || int(ceiling) != applied[d])) {
            status = scmi::levelSet(channel, dom, d, ceiling);
            if (!status) {
                applied[d] = int(ceiling);
                __atomic_store_n(&ds.nextLevel, ceiling, __ATOMIC_RELEASE);
                setFrequency(d, dom.levels[ceiling].khz);
                __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            }
        }
    }

    if (critical) return 0;

    // Time at each level: the level read at the previous poll held until this one.
    if (residencyLevel[d] >= 0 && now > residencyStamp[d]) residency[d][residencyLevel[d]] += now - residencyStamp[d];
    residencyStamp[d] = now;

    const auto beforeRead = paired ? feedback.changes : __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED);
    int current = -1;
    int readStatus = 0;
    if (paired) {
        current = scmi::indexOfKey(dom, feedback.key);
        if (current < 0) readStatus = -2;
    } else if (fcGet[d].ready()) {
        if (!scmi::fastLevelGet(fcGet[d], dom, current)) readStatus = -2;
    } else {
        readStatus = scmi::levelGet(channel, dom, d, current);
        if (!readStatus && current < 0) readStatus = -2;
    }
    if (!status) status = readStatus;
    residencyLevel[d] = (!status && current >= 0) ? current : -1;

    unsigned publishedTarget = ceiling;
    if (paired) publishedTarget = feedback.target;
    else if (schedState.fcSet[d].ready() && dom.canSet)
        publishedTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    if (!status && current == int(dom.count - 1) && publishedTarget == dom.count - 1) ++boostSamples[d];

    char name[48];
    if (fcLimitsMap[d].addr) {
        auto *limits = static_cast<const volatile uint32_t *>(fcLimitsMap[d].addr);
        const uint32_t maximum = limits[0], minimum = limits[1];
        scmi::ioBarrier();
        const int hi = scmi::indexOfKey(dom, maximum), lo = scmi::indexOfKey(dom, minimum);
        const uint64_t values[] = {maximum, minimum, hi < 0 ? 0u : dom.levels[hi].khz,
                                   lo < 0 ? 0u : dom.levels[lo].khz};
        snprintf(name, sizeof(name), "cpu%u-scmi-limits", d);
        setArray(this, name, values, 4);
    }
    snprintf(name, sizeof(name), "cpu%u-delivery", d);
    if (policy) {
        auto &v = delivery[d];
        const unsigned target = occupancy[d] >= 950 ? dom.levels[publishedTarget].khz : 0;
        // A writer after the snapshot invalidates policy feedback even if the target returned to the same level.
        const auto writes = __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED);
        v.sample(target, residencyLevel[d] >= 0 ? dom.levels[current].khz : 0, beforeRead, writes);
        const uint64_t values[] = {v.stable, v.below, v.streak};
        setArray(this, name, values, 3);
    } else removeProperty(name);
    snprintf(name, sizeof(name), "cpu%u-fast-sample", d);
    if (paired) {
        // One little-endian u64 record per poll. Zero SET ticks means no known
        // write this session. Zero readback kHz means an unrecognised key.
        uint64_t sample[] = {polls, feedback.updated > tracker.base ? feedback.updated : 0,
                             feedback.begin, feedback.end, feedback.changes, dom.levels[feedback.target].khz,
                             feedback.key, current < 0 ? 0u : dom.levels[current].khz, occupancy[d],
                             dom.levels[ceiling].khz, coolingState, fresh.accepted, fresh.verified,
                             fresh.sensor, uint64_t(int64_t(fresh.peak)), fresh.begin, fresh.end, now};
        setProperty(name, sample, sizeof(sample));
    } else removeProperty(name);
    snprintf(name, sizeof(name), "cpu%u-top-source", d);
    if (paired) {
        top.poll = polls;
        top.updated = feedback.updated > tracker.base ? feedback.updated : 0;
        top.changes = feedback.changes;
        setProperty(name, &top, sizeof(top));
    } else removeProperty(name);
    snprintf(name, sizeof(name), "cpu%u-target-khz", d); setProperty(name, dom.levels[publishedTarget].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-ceiling-khz", d); setProperty(name, dom.levels[ceiling].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-cap-khz", d);
    setProperty(name, cap ? dom.levels[scmi::fastestAtMost(dom, cap)].khz : 0u, 32);
    snprintf(name, sizeof(name), "cpu%u-cooling-state", d); setProperty(name, coolingState, 32);
    if (hottestDeciC[d] > -2049) {
        snprintf(name, sizeof(name), "cpu%u-temp-deci-c", d);
        setProperty(name, uint64_t(uint32_t(hottestDeciC[d])), 32);
    }
    snprintf(name, sizeof(name), "cpu%u-boost-samples", d); setProperty(name, boostSamples[d], 64);
    snprintf(name, sizeof(name), "cpu%u-level-changes", d);
    setProperty(name, paired ? feedback.changes : __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED), 64);
    if (d == 1 && fastSwitchReady) {
        setArray(this, "cpu1-down-up", reversals.counts, 8);
        setArray(this, "cpu1-interactive-sources", reversals.interactive, 4);
        setArray(this, "cpu1-down-up-sources", reversals.loadInteractive, 16);
    }
    snprintf(name, sizeof(name), "cpu%u-csw-updates", d);
    setProperty(name, __atomic_load_n(&schedState.cswUpdates[d], __ATOMIC_RELAXED), 64);
    uint64_t ms[scmi::kMaxLevels];
    for (unsigned i = 0; i < dom.count; ++i) { absolutetime_to_nanoseconds(residency[d][i], &ms[i]); ms[i] /= 1000000; }
    snprintf(name, sizeof(name), "cpu%u-residency-ms", d); setArray(this, name, ms, dom.count);
    snprintf(name, sizeof(name), "cpu%u-current-khz", d);
    if (!status && current >= 0) setProperty(name, dom.levels[current].khz, 32);
    else removeProperty(name);
    snprintf(name, sizeof(name), "cpu%u-scmi-status", d); setProperty(name, uint32_t(status), 32);
    snprintf(name, sizeof(name), "cpu%u-demand-khz", d); setProperty(name, reqKhz, 32);
    return thermalCeilingLevel;
}

// The battery driver packs the field timestamp (dispatch or gauge sweep) with the value.
// Read on the slow ADC cadence without taking the power driver's lock.
static joint::Reading packReading(uint64_t &current) {
    auto *matching = IOService::serviceMatching("ErhaiPower");
    auto *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    OSObject *flow = service ? service->copyProperty("PackCurrentSample") : nullptr;
    auto *sample = OSDynamicCast(OSNumber, flow);
    current = sample ? sample->unsigned64BitValue() : 0;
    OSSafeReleaseNULL(flow);
    OSObject *object = service ? service->copyProperty("PackThermalSample") : nullptr;
    OSSafeReleaseNULL(service);
    auto *number = OSDynamicCast(OSNumber, object);
    const uint64_t packed = number ? number->unsigned64BitValue() : 0;
    OSSafeReleaseNULL(object);
    return {int(packed & 0xffff) * 10, packed >> 16};
}

Sm8750Thermal::JointSample Sm8750Thermal::updateBudget(bool due, uint64_t now, unsigned gpuLevels) {
    uint32_t misses = 0;
    uint64_t quiet = 0;
    bool reachable;
    uint64_t times;
    const uint64_t activity = erhai_gpu_activity();
    const unsigned gpu = erhai_gpu_feedback(&misses, &quiet, &reachable, &times);
    const unsigned cpu = policy ? tracker.peakWall(schedState.domainMask[1], now) * 1000 / governor::kSlotOne : 0;
    if (policy >= 3 && due) {
        sensors.value[joint::Pack] = packReading(currentSample);
        for (unsigned i = joint::Usb; i <= joint::BatteryPlug; ++i) {
            auto &r = sensors.value[i];
            if (sm8750_thermal_connector(i == joint::Usb ? "usb-connector" : "battery-connector",
                                         &r.mc, &r.stamp)) r = {};
        }
    }
    const uint64_t ms = nowUs(nullptr)/1000;
    unsigned invalid = policy >= 3 ? sensors.invalid(ms) : 0;
    if (policy >= 3 && (!adcReady || !gpuLevels)) invalid |= 1u << 10;
    // Record individual active cores separately from average cluster heat.
    uint64_t peaks[4]{};
    const unsigned perf = tracker.occupancy(schedState.domainMask[0], now, policy >= 3 ? peaks : nullptr);
    const unsigned prime = tracker.occupancy(schedState.domainMask[1], now, policy >= 3 ? peaks+2 : nullptr);
    if (policy >= 3) setArray(this, "joint-core-peak", peaks, 4);
    else removeProperty("joint-core-peak");
    occupancy[0] = perf;
    occupancy[1] = prime;
    if (policy == 4 && !invalid) {
        const uint64_t elapsed = budget.lastMs && ms > budget.lastMs ? ms-budget.lastMs : 0;
        const unsigned duty = joint::gpuDuty(times, elapsed);
        const uint64_t window[] = {elapsed, times >> 32, uint32_t(times), reachable ? 1u : 0u};
        setArray(this, "joint-gpu-window", window, 4);
        budget.update(sensors, ms, prime, duty, reachable, perf, confirmedGap(0), confirmedGap(1));
        setProperty("joint-gpu-duty-permille", duty, 32);
        setProperty("joint-trend-mC", unsigned(budget.trend), 32);
    }
    else {
        budget = {};
        removeProperty("joint-gpu-duty-permille");
        removeProperty("joint-trend-mC");
        removeProperty("joint-gpu-window");
        removeProperty("joint-activity");
    }
    if (policy >= 3) {
        const uint64_t stamp = currentSample >> 1;
        const bool fresh = stamp && ms >= stamp && ms-stamp <= 10000;
        const bool charging = fresh && (currentSample & 1);
        const uint64_t elapsed = guardPoll && ms > guardPoll ? ms-guardPoll : 0;
        const bool busy = perf >= 800 || prime >= 800 || joint::gpuDuty(times, elapsed) >= joint::gpuThreshold;
        guardRun = !busy || !elapsed || elapsed > 350 ? 0 : guardRun < 3 ? guardRun+1 : 3;
        guardPoll = ms;
        guard.update(sensors, invalid, ms, charging, guardRun == 3, fresh);
        const uint64_t state[] = {guard.steps, guard.source, fresh ? uint64_t(charging) : 2u};
        setArray(this, "joint-guard", state, 3);
    } else {
        removeProperty("joint-guard");
    }
    setProperty("joint-effective-mode", invalid ? 3u : policy, 32);
    setProperty("joint-invalid-mask", invalid, 32);
    if (!policy) {
        removeProperty("joint-stats");
        removeProperty("joint-clusters");
    }
    return {activity, cpu, gpu, misses, quiet};
}

void Sm8750Thermal::poll() {
    const uint64_t tickNum = polls++;
    const unsigned requested = __atomic_load_n(&tuningProfile, __ATOMIC_RELAXED);
    const bool changed = selectPolicy(requested, !tickNum);
    // The battery manager is independent of the ADC and may still report a hot pack.
    const bool gaugeDue = shouldPollXo(tickNum);
    const bool doXo = adcReady && gaugeDue;
    const bool doLog = shouldLog(tickNum);
    const uint64_t nowMs = nowUs(nullptr) / 1000;
    applyClassPolicy();
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = erhai_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
    zones.setMaxState(envelope::kGpu, gpuLevelCount ? gpuLevelCount - 1 : 0);
    bool critical = false;
    envelope::PassiveSample passive[3]{};
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].base) continue;
        // The slower ADC conversions can separate this sweep from the SCMI read.
        if (policy && c < 2) passive[c].begin = mach_absolute_time();
        int peak = -2049;
        unsigned hottest = 0, valid = 0;
        for (unsigned s = 0; s < erhai::tsens[c].count && s < envelope::Zones::kTsensSensors; ++s) {
            // Linux tsens_read_temp (drivers/thermal/qcom/tsens.c, MAX_READ_RETRY): up to three reads for a sample with the
            // VALID bit; without one, the second read when it equals the first, else the third when it equals the second.
            uint32_t reads[3] = {}, raw = 0;
            bool got = false;
            for (unsigned r = 0; r < 3 && !got; ++r) {
                reads[r] = tm[c].read(0xa0 + 4 * s);
                if (reads[r] & (1u << 21)) { raw = reads[r]; got = true; }
            }
            if (!got) {
                if ((reads[0] & 0xfff) == (reads[1] & 0xfff)) raw = reads[1];
                else if ((reads[1] & 0xfff) == (reads[2] & 0xfff)) raw = reads[2];
                else continue;
            }
            int temp = int(raw & 0xfff);
            if (temp & 0x800) temp -= 4096;
            if (temp > peak) { peak = temp; hottest = s; }
            ++valid;
            if (temp * 100 >= erhai::criticalMilliC) critical = true;
            zones.sample(zones.tsens[c][s], temp * 100, nowMs);
            if (c < 3 && s >= 1 && s <= erhai::tsens[c].passiveLast) passive[c].record(s, temp, got);
        }
        if (policy && c < 2) passive[c].end = mach_absolute_time();
        if (c < 3 && passive[c].sensor) hottestDeciC[c] = passive[c].peak;
        if (doLog || critical) {
            if (valid) IOLog("Sm8750Thermal: TSENS%u peak s%u = %d deci-C (%u valid)\n", c, hottest, peak, valid);
            else IOLog("Sm8750Thermal: TSENS%u no valid sensors\n", c);
        }
    }
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, 0u, critNow, true, passive[d]);
            if (domains[d].count) {
                const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[0].khz,
                                                                    domains[d].levels[domains[d].count - 1].khz);
                if (pct < speedPct) speedPct = pct;
            }
        }
        publishThermalPressure(envelope::Stage::Critical, speedPct, erhai::criticalMilliC / 100);
        adreno830_dcvs_park();
        if (!halting) {
            halting = true;
            IOLog("Sm8750Thermal: critical trip, requesting halt\n");
            thread_call_enter(shutdownCall);
        }
        removeProperty("cpu0-fast-sample");
        removeProperty("cpu1-fast-sample");
        removeProperty("cpu0-top-source");
        removeProperty("cpu1-top-source");
        timer->setTimeoutMS(1000);
        return;
    }
    if (doXo) {
        adc::Reading reading;
        auto err = adc.convert(adc::xo, reading);
        sensors.value[joint::Xo] = {reading.milliC, err == adc::Err::none ? nowUs(nullptr)/1000 : 0};
        sensors.value[joint::Skin] = {};
        if (err == adc::Err::none) {
            zones.sample(zones.xo, reading.milliC, nowMs);
            setProperty("xo-mC", uint64_t(uint32_t(reading.milliC)), 32);
            if (doLog || zones.xo.hotState.reached) IOLog("Sm8750Thermal: XO %d mC\n", reading.milliC);
        } else {
            removeProperty("xo-mC");
            if (doLog || adc.stopped != adc::Err::none) {
                IOLog("Sm8750Thermal: XO unavailable (%s)\n", adc::errName(err));
                if (adc.stopped != adc::Err::none) adcReady = false;
            }
        }
        if (adcReady) {
            err = adc.convert(adc::skin, reading);
            if (err == adc::Err::none) sensors.value[joint::Skin] = {reading.milliC, nowUs(nullptr)/1000};
            if (err == adc::Err::none) setProperty("skin-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("skin-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        readConnectors();
    }
    sampleProbe(doXo);
    // The same counters must be observable on the stock control without enabling adaptive demand.
    if (policy || shouldPollXo(tickNum)) {
        for (unsigned d = 0; d < 2; ++d) {
            uint64_t counts[2*governor::Causes];
            for (unsigned i = 0; i < 2*governor::Causes; ++i)
                counts[i] = __atomic_load_n(&schedState.transitions[d][i], __ATOMIC_RELAXED);
            setArray(this, d ? "cpu1-switch-causes" : "cpu0-switch-causes", counts, 2*governor::Causes);
        }
    }
    const uint64_t now = mach_absolute_time();
    JointSample sample{};
    if (policy || changed) sample = updateBudget(gaugeDue || changed, now, gpuLevelCount);
    uint32_t speedPct = 100u;
    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
        const unsigned state = zones.cdev[d].state;
        const unsigned allocated = d ? budget.cpuSteps : budget.perfSteps;
        const unsigned steps = guard.steps > allocated ? guard.steps : allocated;
        const unsigned limit = envelope::cpuCeilingLevel(domains[d], state > steps ? state : steps);
        const unsigned level = scaleCpu(d, limit, state, now, false, passive[d]);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[level].khz,
                                                            domains[d].levels[domains[d].count - 1].khz);
        if (pct < speedPct) speedPct = pct;
    }
    if (policy) {
        if (budget.lastMs) {
            const uint64_t events[] = {uint32_t(sample.activity), sample.activity >> 32,
                                       budget.deferred[0], budget.deferred[1]};
            setArray(this, "joint-activity", events, 4);
        }
        const uint64_t clusters[] = {occupancy[0], occupancy[1], budget.perfSteps, budget.cpuSteps};
        setArray(this, "joint-clusters", clusters, 4);
        uint64_t stats[12] = {sample.cpu, sample.gpu, sample.misses, sample.quiet,
                              budget.pressure, budget.cpuSteps, budget.gpuSteps};
        for (unsigned i = 0; i < 5; ++i)
            stats[7+i] = __atomic_load_n(&tracker.reasons[i], __ATOMIC_RELAXED);
        setArray(this, "joint-stats", stats, 12);
    }
    const unsigned gpuState = zones.cdev[envelope::kGpu].state;
    const unsigned gpuSteps = guard.steps > budget.gpuSteps ? guard.steps : budget.gpuSteps;
    const uint32_t gpuCap = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount,
        gpuState > gpuSteps ? gpuState : gpuSteps);
    // A rejected experimental vote must not park DCVS for the rest of the boot.
    // Only a ceiling required by the existing cooling zones can require a park.
    const uint32_t required = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount, gpuState);
    gpuVote.update(gpuCap, required, gpuCeiling, adreno830_dcvs_park_if_above);
    setProperty("gpu-cooling-state", gpuState, 32);
    setProperty("gpu-ceiling-khz", gpuCap, 32);
    if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    setProperty("cpu-input-boosts", __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED), 64);
    publishThermalPressure(zones.stage(), speedPct, peakCpu);
    if (doLog)
        IOLog("Sm8750Thermal: thermal state %d (CPU %d/%d deci-C, states %u/%u; GPU %d deci-C, state %u, %u kHz)\n",
              sm8750_thermal_state, hottestDeciC[0], hottestDeciC[1], zones.cdev[0].state, zones.cdev[1].state,
              hottestDeciC[2], gpuState, gpuCap);
    timer->setTimeoutMS(kThermalPeriodMs);
}

void Sm8750Thermal::cleanup() {
    __atomic_store_n(&schedState.fastSwitchReady, 0u, __ATOMIC_RELEASE);
    for (unsigned d = 0; d < 2; ++d) {
        if (schedState.fcLock[d]) {
            FcGuard guard(schedState.fcLock[d]);
            schedState.fcSet[d] = {};
        }
        fcGet[d] = {};
    }
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    if (shutdownCall) {
        thread_call_cancel_wait(shutdownCall);
        thread_call_free(shutdownCall);
        shutdownCall = nullptr;
    }
    OSSafeReleaseNULL(timer);
    OSSafeReleaseNULL(loop);
    OSSafeReleaseNULL(symThermalWarning);
    OSSafeReleaseNULL(symCpuPowerLimits);
    for (unsigned d = 0; d < 2; ++d) {
        fcSetChanMap[d].close();
        fcSetDbMap[d].close();
        fcGetMap[d].close();
        fcLimitsMap[d].close();
    }
    for (auto &r : tm) r.close();
    for (auto &r : spmi) r.close();
    shm.close(); mbox.close();
}

bool Sm8750Thermal::prepareHardware() {
    if (!connectorLock) __atomic_store_n(&connectorLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].open(erhai::tsens[c].tm, 4096))
            IOLog("Sm8750Thermal: cannot map TSENS%u\n", c);
    }
    loop = IOWorkLoop::workLoop();
    timer = IOTimerEventSource::timerEventSource(this, tick);
    shutdownCall = thread_call_allocate(halt, nullptr);
    symThermalWarning = OSSymbol::withCStringNoCopy(kIOPMThermalLevelWarningKey);
    symCpuPowerLimits = OSSymbol::withCStringNoCopy(kIOPMCPUPowerLimitsKey);
    if (const auto *topo = ml_get_topology_info(); topo && topo->num_cpus)
        onlineCpuCount = topo->num_cpus;
    const bool ready = loop && timer && shutdownCall &&
                     loop->addEventSource(timer) == kIOReturnSuccess;
    __atomic_store_n(&attached, ready, __ATOMIC_RELEASE);
    if (!ready) {
        cleanup();
        return false;
    }
    initScmi();
    for (auto *oid : controls) sysctl_register_oid(oid);
    for (unsigned d = 0; d < 2; ++d) {
        schedState.domains[d] = domains[d];
        if (!domains[d].count) continue;
        schedState.maxKhz[d] = domains[d].levels[domains[d].count - 1].khz;
        zones.setMaxState(d, domains[d].count - 1);
        const uint32_t initKhz = saved[d] >= 0 ? domains[d].levels[saved[d]].khz : schedState.maxKhz[d];
        setFrequency(d, initKhz);
        __atomic_store_n(&schedState.sched[d].nextLevel, saved[d] >= 0 ? uint32_t(saved[d]) : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&schedState.sched[d].maxLevel, uint32_t(domains[d].count - 1), __ATOMIC_RELEASE);
        const uint32_t rlUs = governor::rateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        nanoseconds_to_absolutetime(uint64_t(rlUs) * 1000ULL, &schedState.sched[d].rateLimitAbs);
        char name[48];
        snprintf(name, sizeof(name), "cpu%u-rate-limit-us", d);
        setProperty(name, rlUs, 32);
    }
    if (fastSwitchReady) {
        for (auto &cd : schedState.coreDomain) cd = -1;
        schedState.domainMask[0] = schedState.domainMask[1] = 0;
        const auto *topology = ml_get_topology_info();
        for (unsigned i = 0; topology && i < topology->num_cpus && i < governor::Tracker::kCores; ++i) {
            const unsigned d = (topology->cpus[i].phys_id >> 16) & 255;
            const unsigned cid = topology->cpus[i].cpu_id;
            if (d < 2 && cid < governor::Tracker::kCores) {
                schedState.coreDomain[cid] = int8_t(d);
                schedState.domainMask[d] |= uint64_t(1) << cid;
            }
        }
        setProperty("cpu0-mask", schedState.domainMask[0], 64);
        setProperty("cpu1-mask", schedState.domainMask[1], 64);
        tracker = {};  // Packed per-core stamps are relative to this registration.
        nanoseconds_to_absolutetime(32 * NSEC_PER_MSEC, &tracker.halfLife);   // PELT's half-life
        tracker.base = mach_absolute_time();
        nanoseconds_to_absolutetime(uint64_t(governor::kInputBoostDurationMs) * NSEC_PER_MSEC,
                                    &schedState.inputBoostDurationAbs);
    }
    return true;
}

void Sm8750Thermal::startPolling() {
    setProperty("task-demand", taskDemand);
    setProperty("low-power-mode", __atomic_load_n(&lowPower, __ATOMIC_RELAXED));
    applyClassPolicy();
    initAdc();
    IOLog("Sm8750Thermal: XO conversion %s\n", adcReady ? "available" : "unavailable");
    timer->setTimeoutMS(1);
    registerService();
    sm8750_hid::publish<Sm8750ThermalHidService>(this, kThermalHidSensors);
}
#include "ThermalServiceStart.inc"

// Sm8750Policy's power profile: 1 with macOS Low Power Mode, 0 or 2 without. The next poll applies it.
IOReturn Sm8750Thermal::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                             void *param3, void *param4) {
    if (!functionName || !functionName->isEqualTo("sm8750-thermal-profile"))
        return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    const uintptr_t mode = uintptr_t(param1);
    if (mode > 2) return kIOReturnBadArgument;
    const bool on = mode == 1;
    if (__atomic_exchange_n(&lowPower, on, __ATOMIC_RELAXED) != on) {
        if (on) IOLog("Sm8750Thermal: Low Power Mode on: CPU ceiling %u kHz, or cap*_khz if lower\n", governor::kLowPowerCapKhz);
        else IOLog("Sm8750Thermal: Low Power Mode off: CPU ceiling cap*_khz\n");
    }
    setProperty("low-power-mode", on);
    return kIOReturnSuccess;
}

void Sm8750Thermal::stop(IOService *provider) {
    if (taskDemand) unregisterPerfcontrol();
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    taskDemand = false;
    removeProperty("cpu0-fast-sample");
    removeProperty("cpu1-fast-sample");
    removeProperty("cpu0-top-source");
    removeProperty("cpu1-top-source");
    selectPolicy(0, true);
    polls = 0;
    adcReady = false;
    sampleProbe(false);
    sensors = {};
    for (unsigned i = 0; i < kConnectors; ++i) storeConnector(i, {});
    for (unsigned i = sizeof(controls) / sizeof(controls[0]); i > 0; --i) sysctl_unregister_oid(controls[i - 1]);
    for (unsigned d = 0; d < 2; ++d) {
        if (saved[d] < 0 || !domains[d].canSet) continue;
        if (schedState.fcSet[d].ready()) {
            // No scheduler or timer writer remains. Honor the last write's
            // firmware interval before restoring the boot OPP, with IRQs enabled.
            auto &ds = schedState.sched[d];
            if (ds.lastUpdate) clock_delay_until(ds.lastUpdate + ds.rateLimitAbs);
            if (scmi::fastLevelSet(schedState.fcSet[d], domains[d], unsigned(saved[d])))
                __atomic_store_n(&ds.lastUpdate, mach_absolute_time(), __ATOMIC_RELEASE);
        } else {
            scmi::levelSet(channel, domains[d], d, saved[d]);
        }
        setFrequency(d, domains[d].levels[saved[d]].khz);
    }
    gpuVote.update(0, 0, gpuCeiling, adreno830_dcvs_park_if_above);
    __atomic_store_n(&sm8750_thermal_state, -1, __ATOMIC_RELEASE);
    cleanup();
    IOService::stop(provider);
}
