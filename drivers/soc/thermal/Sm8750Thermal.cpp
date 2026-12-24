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
SYSCTL_DECL(_machdep);
#include <machine/machine_routines.h>
#include "Scmi.h"
#include "PmicAdc.h"
#include "ErhaiThermalConnectors.h"   // generated from boards/erhai/board.toml [thermal] (board-header.py)
#include "Governor.h"
#include "../frametrace/FrameTrace.h"
#include "../gpu/ErhaiPowerProfile.h"
#include "ThermalEnvelope.h"
#include "JointBudget.h"
using namespace sm8750thermal;

extern "C" {
int adreno830_dcvs_busy(uint64_t out[5]);
uint32_t erhai_gpu_misses();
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
int powerProfile = 4;   // Personal A830 trial. Profile 0 restores stock Prime demand.
int coolingHysteresis = 0;
int extraSensors = 0, adaptiveJoint = 0;
bool lowPower = false;   // macOS Low Power Mode, from Sm8750Policy's "sm8750-thermal-profile"
int config SYSCTL_HANDLER_ARGS;
int jointProfile SYSCTL_HANDLER_ARGS;
int railStatus SYSCTL_HANDLER_ARGS;
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, erhai_power, CTLFLAG_RW, 0, "Erhai joint power presets");
SYSCTL_OID_MANUAL(_kern_erhai_power, OID_AUTO, profile, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
                  0, 0, jointProfile, "I", "0 baseline, 1 daily, 2 adaptive, 3 feedback, -1 custom or unavailable");
SYSCTL_OID_MANUAL(_kern_erhai_power, OID_AUTO, startup_rails, CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED,
                  0, 0, railStatus, "I", "S10 CX/MX host request: -1 failed, 0 skipped, 1 accepted");
SYSCTL_OID_MANUAL(_kern_erhai_power, OID_AUTO, extra_sensors, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
                  &extraSensors, 0, config, "I", "Extra board ADC telemetry (0/1)");
SYSCTL_OID_MANUAL(_kern_erhai_power, OID_AUTO, adaptive_joint, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
                  &adaptiveJoint, 0, config, "I", "Profile 3: 0 original, 1 demand feedback, 2 thermal budget");
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, erhai_cpu, CTLFLAG_RW, 0, "CPU frequency policy");
#define CPU_CTL(name, ptr, description) \
    SYSCTL_OID_MANUAL(_kern_erhai_cpu, OID_AUTO, name, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED, ptr, 0, config, "I", description)
CPU_CTL(mode, &cpuMode, "0 boot, 1 fixed, 2 schedutil governor");
CPU_CTL(power_profile, &powerProfile, "Prime: 0 stock, 1 balanced, 2 economy, 3 shadow, 4 adaptive");
CPU_CTL(cooling_hysteresis, &coolingHysteresis, "Prime: release thermal limits one level per second");
CPU_CTL(all_clusters, &allClusters, "Allow utility/background thread groups on all CPU clusters");
CPU_CTL(fixed0_khz, &fixed0, "Domain 0 fixed kHz; 0 firmware maximum");
CPU_CTL(fixed1_khz, &fixed1, "Domain 1 fixed kHz; 0 firmware maximum");
CPU_CTL(cap0_khz, &cap0, "Domain 0 ceiling; 0 firmware maximum");
CPU_CTL(cap1_khz, &cap1, "Domain 1 ceiling; 0 firmware maximum");
struct sysctl_oid *controls[] = {&sysctl__kern_erhai_cpu, &sysctl__kern_erhai_cpu_mode,
    &sysctl__kern_erhai_cpu_fixed0_khz, &sysctl__kern_erhai_cpu_fixed1_khz,
    &sysctl__kern_erhai_cpu_cap0_khz, &sysctl__kern_erhai_cpu_cap1_khz,
    &sysctl__kern_erhai_cpu_power_profile, &sysctl__kern_erhai_cpu_cooling_hysteresis,
    &sysctl__kern_erhai_cpu_all_clusters,
    &sysctl__kern_erhai_power, &sysctl__kern_erhai_power_extra_sensors, &sysctl__kern_erhai_power_adaptive_joint,
    &sysctl__kern_erhai_power_profile, &sysctl__kern_erhai_power_startup_rails};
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
// Same off-by-default timeline as GPU and display. No thread pointers or PIDs.
ErhaiTraceRing primeTrace{0, 32768, 0, nullptr};
struct sysctl_oid primeOids[2];
bool primeTracing() { return erhaiTraceOn(&primeTrace); }
void tracePrime(unsigned source, unsigned cpu, unsigned before, unsigned after,
                const governor::PrimeSample &sample)
{
    if (!primeTracing() || before == after) return;
    const unsigned jump = sample.jumpPermille ? sample.jumpPermille : governor::kBoostPermille;
    const unsigned flags = (sample.input ? 1u : 0u) | (sample.interactive ? 2u : 0u);
    erhaiTrace(&primeTrace, source, before | (after << 8) | (cpu << 16) | (sample.workCpu << 24),
               sample.computeKhz(), sample.wall | (jump << 12) | (flags << 24) | (sample.wallCpu << 26));
}
#include "SchedulerCallbacks.inc"
int railStatus SYSCTL_HANDLER_ARGS {
    int value = erhai_gpu_startup_rails();
    return sysctl_handle_int(oidp, &value, 0, req);
}

int jointProfile SYSCTL_HANDLER_ARGS {
    int value;
    {
        ErhaiPowerWrite guard;
        if (!guard.acquired) return EBUSY;
        const int mode = __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE)
            ? __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) : 0;
        value = erhaiPowerProfile(mode, __atomic_load_n(&powerProfile, __ATOMIC_ACQUIRE) & 7, erhai_gpu_profile(-1));
    }
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > 3) return EINVAL;
    ErhaiPowerWrite guard;
    if (!guard.acquired) return EBUSY;
    if (__atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2 ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE)) return EOPNOTSUPP;
    if (erhai_gpu_profile(value) < 0) return ENXIO;
    const int prime = value ? 4 : 0;
    if ((__atomic_load_n(&powerProfile, __ATOMIC_ACQUIRE) & 7) != prime)
        governor::PrimePolicy::select(powerProfile, prime);
    return 0;
}

int config SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(static_cast<int *>(arg1), __ATOMIC_RELAXED);
    if (arg1 == &powerProfile) value &= 7;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || ((arg1 == &cpuMode || arg1 == &adaptiveJoint) && value > 2)) return EINVAL;
    if ((arg1 == &allClusters || arg1 == &extraSensors) && value > 1) return EINVAL;
    if ((arg1 == &powerProfile && value > 4) || (arg1 == &coolingHysteresis && value > 1)) return EINVAL;
    if (arg1 == &cpuMode && value == 2 && !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE))
        return EOPNOTSUPP;
    ErhaiPowerWrite guard;
    if (!guard.acquired) return EBUSY;
    if (arg1 == &powerProfile) governor::PrimePolicy::select(powerProfile, value);
    else __atomic_store_n(static_cast<int *>(arg1), value, __ATOMIC_RELAXED);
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

class Sm8750Thermal : public IOService {
    OSDeclareDefaultStructors(Sm8750Thermal)
    Region tm[4], shm, mbox, spmi[4];
    MmioMap fcSetChanMap[2], fcSetDbMap[2], fcGetMap[2];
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
    governor::CoolingRelease primeRelease{};
    governor::PrimeCeiling primeCeiling{};
    governor::SkinFeedback skinFeedback[2]{};
    uint64_t skinStampMs = 0;
    int skinMilliC = 0;
    int primeSampleDeciC = -2049;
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
    unsigned probeIndex = 0, computePolls = 0;
    uint64_t computeStampMs = 0;
    bool probing = false;
    static_assert(probeCount == unsigned(joint::Skin), "probe order must match joint inputs");
    joint::Sensors sensors{};
    joint::Budget budget{};
    uint64_t busyStamp = 0, busyNs = 0;
    uint32_t misses = 0;
    unsigned trialMode = 0;
    void updateBudget(bool due, uint64_t now, bool ready);
    void sampleProbe(bool due);
    void publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC);
    void scaleCpu(unsigned domain, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical);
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

// One optional conversion per second after the charge guard. Never retry a failed channel this boot.
void Sm8750Thermal::sampleProbe(bool due) {
    const bool on = adcReady && (trialMode == 2 || __atomic_load_n(&extraSensors, __ATOMIC_RELAXED));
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
        if (err == adc::Err::none && (r.milliC < -40000 || r.milliC > 125000)) err = adc::Err::implausible;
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
    if (err == adc::Err::none) setProperty(key, nowUs(nullptr) / 1000, 64);
    else removeProperty(key);
    if (adc.stopped != adc::Err::none) adcReady = false;
}

// The battery driver publishes the actual reply time with the value in one property.
// Read on the slow ADC cadence without taking the power driver's lock.
static joint::Reading packReading() {
    auto *matching = IOService::serviceMatching("ErhaiPower");
    auto *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    OSObject *object = service ? service->copyProperty("PackThermalSample") : nullptr;
    OSSafeReleaseNULL(service);
    auto *number = OSDynamicCast(OSNumber, object);
    const uint64_t packed = number ? number->unsigned64BitValue() : 0;
    OSSafeReleaseNULL(object);
    return {int(packed & 0xffff) * 10, packed >> 16};
}

void Sm8750Thermal::updateBudget(bool due, uint64_t now, bool ready) {
    const bool enabled = trialMode == 2;
    if (enabled && due) {
        sensors.value[joint::Pack] = packReading();
        for (unsigned i = joint::Usb; i <= joint::BatteryPlug; ++i) {
            auto &r = sensors.value[i];
            if (sm8750_thermal_connector(i == joint::Usb ? "usb-connector" : "battery-connector",
                                          &r.mc, &r.stamp)) r = {};
        }
    }
    sensors.value[joint::Skin] = {skinMilliC, skinStampMs};
    const uint64_t ms = nowUs(nullptr)/1000;
    unsigned invalid = enabled ? sensors.invalid(ms) : 0;
    uint64_t counters[5]{};
    const bool available = enabled && ready && adcReady && !adreno830_dcvs_busy(counters);
    const uint32_t missed = available ? erhai_gpu_misses() : 0;
    if (enabled && !available) invalid |= 1u << 10;
    if (enabled && (!busyStamp || ms <= busyStamp || ms-busyStamp > 350 || counters[0] < busyNs))
        invalid |= 1u << 11;
    unsigned cpu = 0, gpu = 0;
    if (enabled && !invalid) {
        const uint64_t span = (ms-busyStamp)*1000000;
        const uint64_t delta = counters[0]-busyNs;
        gpu = delta >= span ? 1000u : unsigned(delta*1000/span);
        governor::PrimeSample snapshot{};
        for (unsigned d = 0; d < 2; ++d) {
            const auto cur = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
            tracker.domainDemandKhz(schedState.domainMask[d], now, cur, schedState.maxKhz[d], 0, d, &snapshot);
        }
        cpu = unsigned(snapshot.wall*1000/governor::kSlotOne);
        budget.update(sensors, ms, cpu, gpu, missed != misses);
    } else {
        budget = {};
    }
    busyStamp = available ? ms : 0;
    busyNs = counters[0];
    misses = missed;
    if (invalid) trialMode = 1;
    setProperty("joint-effective-mode", trialMode, 32);
    setProperty("joint-invalid-mask", invalid, 32);
    if (enabled) {
        const uint64_t values[] = {cpu, gpu, budget.pressure, budget.cpuSteps, budget.gpuSteps,
            uint32_t(budget.board), uint32_t(budget.rail), uint32_t(budget.battery), uint32_t(budget.trend), missed};
        setArray(this, "joint-budget", values, sizeof(values)/sizeof(values[0]));
    } else if (getProperty("joint-budget")) removeProperty("joint-budget");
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

void Sm8750Thermal::scaleCpu(unsigned d, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical) {
    auto &dom = domains[d];
    if (!dom.count) return;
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
    const bool feedback = !critical && effectiveMode == 2 && taskDemand &&
        (__atomic_load_n(&powerProfile, __ATOMIC_ACQUIRE) & 7) == 4 && erhai_gpu_profile(-1) == 3;
    governor::PrimeSample decision{};
    uint32_t reqKhz = (taskDemand && !critical)
        ? frequencyDemand(schedState.domainMask[d], now, curKhz, schedState.maxKhz[d], thermalCapKhz, d,
                          (feedback || d == 1) ? &decision : nullptr)
        : 0;

    const uint64_t pollMs = nowUs(nullptr) / 1000;
    const bool fresh = skinStampMs && pollMs >= skinStampMs && pollMs - skinStampMs <= 1500;
    const uint32_t skinCap = skinFeedback[d].update(feedback, pollMs, decision, schedState.maxKhz[d],
                                                    fresh, skinMilliC, d);
    if (skinCap) {
        const unsigned limit = scmi::fastestAtMost(dom, skinCap);
        if (ceiling > limit) ceiling = limit;
    }
    if (d == 1) {
        const bool trial = feedback && trialMode &&
                           !__atomic_load_n(&lowPower, __ATOMIC_RELAXED);
        const bool cool = !budget.pressure && fresh && skinMilliC >= 0 && skinMilliC < 57000 && !skinCap &&
                          primeSampleDeciC >= 0 && primeSampleDeciC <= 820 && !coolingState;
        // Count actual busy time across distinct polls, independently of boosts and requested OPP.
        if (pollMs <= computeStampMs || pollMs - computeStampMs > 250) computePolls = 0;
        computeStampMs = pollMs;
        if (!trial || !cool || decision.wall * 5 < governor::kSlotOne * 4) computePolls = 0;
        else if (computePolls < 3) ++computePolls;
        const unsigned flags = trial ? (computePolls == 3 ? 3u : 1u) : 0u;
        __atomic_store_n(&primePolicy.joint, flags, __ATOMIC_RELEASE);
        erhai_gpu_adaptive(trial ? trialMode : 0u);
        setProperty("adaptive-joint-flags", flags, 32);
    }
    if (d == 1 && !critical) {
        int level = -1;
        const bool top = feedback && scmi::fastLevelGet(fcGet[d], dom, level) && level == int(dom.count - 1);
        const unsigned limit = primeCeiling.update(feedback, pollMs, top,
                                                    primeSampleDeciC, dom, decision.computeKhz());
        if (ceiling > limit) ceiling = limit;
        setProperty("cpu1-compute-khz", decision.computeKhz(), 32);
        setProperty("cpu1-feedback-steps", dom.count - 1 - limit, 32);
    }

    if (reqKhz > dom.levels[ceiling].khz) reqKhz = dom.levels[ceiling].khz;
    int status = 0;
    if (schedState.fcSet[d].ready()) {
        FcGuard guard(schedState.fcLock[d]);
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet) {
            const unsigned current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
            const unsigned desired = (critical || effectiveMode != 2 || (!feedback && current > ceiling)) ? ceiling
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
                __atomic_store_n(&schedState.curKhz[d], dom.levels[committed].khz, __ATOMIC_RELEASE);
                if (!critical || applied[d] != committed)
                    __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                if (d == 1 && !critical && effectiveMode == 2)
                    tracePrime(3, 63, current, unsigned(committed), decision);
                applied[d] = committed;
            } else if (effectiveMode == 2) {
                applied[d] = int(current);
            }
        }
    } else {
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet && (critical || applied[d] < 0 || int(ceiling) != applied[d])) {
            status = scmi::levelSet(channel, dom, d, ceiling);
            if (!status) {
                applied[d] = int(ceiling);
                __atomic_store_n(&ds.nextLevel, ceiling, __ATOMIC_RELEASE);
                __atomic_store_n(&schedState.curKhz[d], dom.levels[ceiling].khz, __ATOMIC_RELEASE);
                __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            }
        }
    }

    if (critical) return;

    // Time at each level: the level read at the previous poll held until this one.
    if (residencyLevel[d] >= 0 && now > residencyStamp[d]) residency[d][residencyLevel[d]] += now - residencyStamp[d];
    residencyStamp[d] = now;

    int current = -1;
    int readStatus = 0;
    if (fcGet[d].ready()) {
        if (!scmi::fastLevelGet(fcGet[d], dom, current)) readStatus = -2;
    } else {
        readStatus = scmi::levelGet(channel, dom, d, current);
        if (!readStatus && current < 0) readStatus = -2;
    }
    if (!status) status = readStatus;
    residencyLevel[d] = (!status && current >= 0) ? current : -1;

    const unsigned publishedTarget = (schedState.fcSet[d].ready() && dom.canSet)
        ? __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)
        : ceiling;
    if (!status && current == int(dom.count - 1) && publishedTarget == dom.count - 1) ++boostSamples[d];

    char name[48];
    snprintf(name, sizeof(name), "cpu%u-skin-cap-khz", d); setProperty(name, skinCap, 32);
    snprintf(name, sizeof(name), "cpu%u-high-load-polls", d); setProperty(name, skinFeedback[d].samples, 32);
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
    setProperty(name, __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED), 64);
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
}

void Sm8750Thermal::poll() {
    const uint64_t tickNum = polls++;
    const bool doXo = adcReady && shouldPollXo(tickNum);
    const bool eligible = taskDemand && fastSwitchReady &&
        __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) == 2 &&
        (__atomic_load_n(&powerProfile, __ATOMIC_ACQUIRE) & 7) == 4 &&
        !__atomic_load_n(&lowPower, __ATOMIC_RELAXED) && erhai_gpu_profile(-1) == 3;
    trialMode = eligible ? unsigned(__atomic_load_n(&adaptiveJoint, __ATOMIC_RELAXED)) : 0;
    const bool doLog = shouldLog(tickNum);
    const uint64_t nowMs = nowUs(nullptr) / 1000;
    applyClassPolicy();
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = erhai_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
    zones.setMaxState(envelope::kGpu, gpuLevelCount ? gpuLevelCount - 1 : 0);
    bool critical = false;
    unsigned validZones = 0;
    primeSampleDeciC = -2049;
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].base) continue;
        int peak = -2049, passivePeak = -2049;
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
            if (c < 3 && s >= 1 && s <= erhai::tsens[c].passiveLast && temp > passivePeak) passivePeak = temp;
        }
        if (c < 3 && passivePeak > -2049) validZones |= 1u << c;
        if (c == 1) primeSampleDeciC = passivePeak;
        if (c < 3 && passivePeak > -2049) hottestDeciC[c] = passivePeak;
        if (doLog || critical) {
            if (valid) IOLog("Sm8750Thermal: TSENS%u peak s%u = %d deci-C (%u valid)\n", c, hottest, peak, valid);
            else IOLog("Sm8750Thermal: TSENS%u no valid sensors\n", c);
        }
    }
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, 0u, critNow, true);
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
        timer->setTimeoutMS(1000);
        return;
    }
    if (doXo) {
        adc::Reading reading;
        auto err = adc.convert(adc::xo, reading);
        sensors.value[joint::Xo] = {reading.milliC, err == adc::Err::none ? nowUs(nullptr)/1000 : 0};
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
            if (err == adc::Err::none) {
                skinMilliC = reading.milliC;
                skinStampMs = nowUs(nullptr) / 1000;
                setProperty("skin-mC", uint64_t(uint32_t(skinMilliC)), 32);
            } else {
                skinStampMs = 0;
                removeProperty("skin-mC");
            }
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        readConnectors();
    }
    sampleProbe(doXo);
    if (!adcReady && skinStampMs) {
        skinStampMs = 0;
        removeProperty("skin-mC");
    }
    updateBudget(doXo, mach_absolute_time(), validZones == 7 && gpuLevelCount && domains[0].count && domains[1].count);
    const uint64_t now = mach_absolute_time();
    uint32_t speedPct = 100u;
    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
        unsigned state = zones.cdev[d].state;
        if (d == 1)
            state = primeRelease.update(state, nowMs, __atomic_load_n(&coolingHysteresis, __ATOMIC_RELAXED));
        const unsigned level = envelope::cpuCeilingLevel(domains[d], state > budget.cpuSteps ? state : budget.cpuSteps);
        scaleCpu(d, level, state, now, false);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[level].khz,
                                                            domains[d].levels[domains[d].count - 1].khz);
        if (pct < speedPct) speedPct = pct;
    }
    const unsigned gpuState = zones.cdev[envelope::kGpu].state;
    const uint32_t required = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount, gpuState);
    const uint32_t gpuCap = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount,
        gpuState > budget.gpuSteps ? gpuState : budget.gpuSteps);
    gpuVote.update(gpuCap, required, gpuCeiling, adreno830_dcvs_park_if_above);
    setProperty("gpu-cooling-state", gpuState, 32);
    setProperty("gpu-ceiling-khz", gpuCap, 32);
    if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    setProperty("cpu-input-boosts", __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED), 64);
    publishThermalPressure(zones.stage(), speedPct, peakCpu);
    const int token = __atomic_load_n(&powerProfile, __ATOMIC_ACQUIRE);
    bool published = false;
    if ((token & 7) && domains[1].count && primePolicy.enter()) {
        const auto &p = primePolicy;
        const uint64_t values[] = {uint64_t(p.run & 7), p.samples, p.lower, p.bursts, p.top, p.target,
            p.snapshot.load, p.snapshot.interactive, p.snapshot.input, p.original, p.suggested,
            scmi::slowestAtLeast(domains[1], p.suggested), uint64_t(p.run >> 3)};
        published = p.matches(token);
        primePolicy.leave();
        if (published) setArray(this, "cpu1-profile-stats", values, sizeof(values) / sizeof(values[0]));
    }
    if (!published && getProperty("cpu1-profile-stats")) {
        removeProperty("cpu1-profile-stats");
    }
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
    erhaiTraceRegister(primeOids, "erhai_trace_prime_on", "erhai_trace_prime",
        [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) { return erhaiTraceControl(&primeTrace, oid, req); },
        [](struct sysctl_oid *, void *, int, struct sysctl_req *req) { return erhaiTraceRead(&primeTrace, req); });
    for (unsigned d = 0; d < 2; ++d) {
        schedState.domains[d] = domains[d];
        if (!domains[d].count) continue;
        schedState.maxKhz[d] = domains[d].levels[domains[d].count - 1].khz;
        zones.setMaxState(d, domains[d].count - 1);
        const uint32_t initKhz = saved[d] >= 0 ? domains[d].levels[saved[d]].khz : schedState.maxKhz[d];
        __atomic_store_n(&schedState.curKhz[d], initKhz, __ATOMIC_RELEASE);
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
        primePolicy = {};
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
    erhai_gpu_adaptive(0);
    __atomic_store_n(&primePolicy.joint, 0u, __ATOMIC_RELEASE);
    sysctl_unregister_oid(&primeOids[1]);
    sysctl_unregister_oid(&primeOids[0]);
    __atomic_store_n(&primeTrace.on, 0u, __ATOMIC_RELEASE);
    if (primeTrace.entries) {
        IOFreeData(primeTrace.entries, sizeof(ErhaiTraceEntry) * primeTrace.capacity);
        primeTrace.entries = nullptr;
    }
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
    }
    if (gpuVote.acceptedKhz) gpuCeiling(0);
    __atomic_store_n(&sm8750_thermal_state, -1, __ATOMIC_RELEASE);
    cleanup();
    IOService::stop(provider);
}