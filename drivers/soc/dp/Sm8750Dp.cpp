// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dp: SM8750 USB-C DisplayPort Alt-Mode port service for Erhai.
//
// Always on (unchanged behaviour): registers as a Sm8750Power port-event client, decodes each DSP notification with DpPort.h and
// publishes the read-only port state properties (HPD, AltMode, LaneCount, Orientation, SBUPlanValid) for DpuSlices' sleep policy.
// Nothing is written to any DP, QMP, clock or mux register here.
//
// sm8750-dp=0 (default): only the port-state properties above. No worker thread, no MMIO, no extra logs.
// sm8750-dp=1: D1 read-only survey (DpSurvey.h: GCC/DISPCC display gate, DISPCC DP clocks, the DP controller blocks behind their
//              own clock gates, the QMP DP half behind the PHY's power/clock gate, the DPU's DP side behind the MDSS gate; every
//              MMIO access is a load, no store) and D2 port-event logging on the worker thread: each decoded notification's
//              changes and what a plug would program (logged, never written).
// sm8750-dp=2: D3/D4 (with sm8750-dp-train=1, the default at level 2): on a DP HPD event the worker takes the shared combo-PHY
//              route (WCD9395-USBSS via ErhaiPump, QMP DP PHY, DISPCC AUX/LINK clocks), reads DPCD/EDID and trains the link with
//              DpAuxEngine; on HPD loss or exit it stops mainlink/AUX and restores the USB route. Pin C/E 4-lane (DP only) is the
//              supported live route; D/F (USB3+DP) requires an already trained USB3 PHY and is refused otherwise. No DPU stream or
//              second display yet: this level ends at a trained link and the admitted EDID modes in the log.
// Other arguments: sm8750-dp-survey=0 (no survey: no MMIO at all), sm8750-dp-train=0 (disarm D3/D4 at level 2),
// sm8750-dp-live=0 (refuse live routes), sm8750-dp-raw=N (bytes of the first N notifications logged, default 16, max 1000),
// sm8750-dp-delay=S (wait S s before the survey, max 600).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750AdspContract.h>
#include <Sm8750Irq.h>
#include "DpPort.h"
#include "DpSurvey.h"
#include "DpAuxEngine.h"
#include "DpExternalModes.h"
#include "DpSm8750Kernel.h"
#include "DpSleepGate.h"

namespace {

struct Args {
    uint32_t level, survey, raw, delay, train, live;
    bool hwGatedAhb;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
    uint32_t v = fallback;
    if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
    return v;
}

void readArgs()
{
    gArgs.level = bootArg("sm8750-dp", 0);
    if (gArgs.level > 2) gArgs.level = 2;   // levels above 2 (DPU stream/second display) are not built in this cut
    gArgs.train = gArgs.level > 1 ? bootArg("sm8750-dp-train", 1) : 0;
    gArgs.live = bootArg("sm8750-dp-live", 1);
    gArgs.survey = bootArg("sm8750-dp-survey", 1);
    gArgs.raw = bootArg("sm8750-dp-raw", 16);
    if (gArgs.raw > 1000) gArgs.raw = 1000;
    gArgs.delay = bootArg("sm8750-dp-delay", 0);
    if (gArgs.delay > 600) gArgs.delay = 600;
    const uint32_t dpu = bootArg("sm8750-dpu", 0);
    gArgs.hwGatedAhb = bootArg("sm8750-dpu-ahb-vote", dpu >= 2 ? 1 : 0) == 1;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
    char line[480];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    IOLog("Sm8750Dp: %s\n", line);
}

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

bool dpSleepBlocked()
{
    if (bootArg("sm8750-sleep", 0) != 1) return false;
    bool disabled = false;
    IOService *root = IOService::getPMRootDomain();
    OSObject *value = root ? root->copyProperty("SleepDisabled") : nullptr;
    disabled = value == kOSBooleanTrue;
    if (value) value->release();
    return sm8750dp::sleepGateRefuses(true, false, false, disabled);
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// The D1 scheme: a page is mapped (device memory, uncached) the first time a word in it is loaded, and every page is unmapped
// after the pass. Only the survey thread touches these. There is no store helper in this file.
inline uint32_t rd32(uintptr_t a)
{
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
    return v;
}

struct Page {
    uint64_t pa;
    IOMemoryMap *map;
    uintptr_t va;
};
constexpr unsigned kMaxPages = 48;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads;

uintptr_t pageVa(uint64_t pa)
{
    const uint64_t base = pa & ~0xfffull;
    for (unsigned i = 0; i < gPageCount; ++i)
        if (gPages[i].pa == base) return gPages[i].va;
    if (gPageCount == kMaxPages) return 0;
    IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) return 0;
    gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
    return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
    const uintptr_t va = pageVa(pa);
    if (!va) {
        ++gMapFailures;
        return 0xffffffffu;
    }
    ++gLoads;
    return rd32(va + uintptr_t(pa & 0xfff));
}

void unmapAll()
{
    for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
    gPageCount = 0;
}

const char *onOff(uint32_t cbcr) { return sm8750dpu::branchOn(cbcr) ? "on" : "off"; }

void reportGate(const sm8750dp::Survey &s)
{
    const sm8750dpu::ClockGate &g = s.mdss;
    note("gate: %s (gcc disp ahb %08x, dispcc mdss gdsc %08x ahb %08x mdp %08x)", g.why, g.gccDispAhb, g.gdsc, g.ahb, g.mdp);
    if (!s.clocks.read) {
        note("dispcc dp clocks: not read (GCC's display AHB clock is off: DISPCC itself is not readable)");
        return;
    }
    const sm8750dp::DpClocks &c = s.clocks;
    note("dispcc dp branches: aux %08x (%s) link %08x (%s) link_intf %08x (%s) pixel0 %08x (%s) pixel1 %08x (%s) crypto %08x (%s) "
         "usb_router_link_intf %08x (%s)", c.aux, onOff(c.aux), c.link, onOff(c.link), c.linkIntf, onOff(c.linkIntf), c.pixel0,
         onOff(c.pixel0), c.pixel1, onOff(c.pixel1), c.crypto, onOff(c.crypto), c.routerLinkIntf, onOff(c.routerLinkIntf));
    const sm8750dp::Rcg aux = sm8750dp::rcg(c.auxRcg[0], c.auxRcg[1]), link = sm8750dp::rcg(c.linkRcg[0], c.linkRcg[1]),
                          px0 = sm8750dp::rcg(c.pixel0Rcg[0], c.pixel0Rcg[1]), px1 = sm8750dp::rcg(c.pixel1Rcg[0], c.pixel1Rcg[1]);
    note("dispcc dp rcgs: aux %08x/%08x (%s, source %u, half-divider %u) link %08x/%08x (%s, source %u) pixel0 %08x/%08x (%s, source "
         "%u, mode %u, M %08x N %08x D %08x) pixel1 %08x/%08x (%s) link divider %08x", c.auxRcg[0], c.auxRcg[1],
         aux.on ? "root on" : "root off", aux.source, aux.halfDivider, c.linkRcg[0], c.linkRcg[1], link.on ? "root on" : "root off",
         link.source, c.pixel0Rcg[0], c.pixel0Rcg[1], px0.on ? "root on" : "root off", px0.source, px0.mode, c.pixel0Rcg[2],
         c.pixel0Rcg[3], c.pixel0Rcg[4], c.pixel1Rcg[0], c.pixel1Rcg[1], px1.on ? "root on" : "root off", c.linkDiv);
}

void reportCtrl(const sm8750dp::Survey &s)
{
    const sm8750dp::DpCtrl &d = s.ctrl;
    if (!d.core) {
        note("dp controller: %s", d.why);
        return;
    }
    const sm8750dp::Version v = sm8750dp::hwVersion(d.hwVersion);
    note("dp ahb: hw version %08x (%u.%u.%u), sw reset %08x, phy ctrl %08x, clk ctrl %08x active %08x, intr %08x %08x %08x %08x, mask4 %08x",
         d.hwVersion, v.major, v.minor, v.step, d.swReset, d.phyCtrl, d.clkCtrl, d.clkActive, d.intr[0], d.intr[1], d.intr[2], d.intr[3],
         d.intrMask4);
    note("dp aux: hpd ctrl %08x (detection %s), hpd int status %08x (state %s), mask %08x, reftimer %08x, event times %08x %08x; aux "
         "ctrl %08x (%s), trans ctrl %08x, timeout count %08x, limits %08x, status %08x", d.hpdCtrl, (d.hpdCtrl & 1u) ? "on" : "off",
         d.hpdIntStatus, sm8750dp::hpdStateName(sm8750dp::hpdState(d.hpdIntStatus)), d.hpdIntMask, d.hpdRefTimer, d.hpdEventTime[0],
         d.hpdEventTime[1], d.auxCtrl, (d.auxCtrl & 1u) ? "enabled" : "disabled", d.auxTransCtrl, d.auxTimeoutCount, d.auxLimits,
         d.auxStatus);
    if (d.link)
        note("dp link: mainlink ctrl %08x (%s), state ctrl %08x, configuration %08x (%u lanes), total %08x active %08x misc %08x, lane map "
             "%08x, mainlink ready %08x, levels %08x, tu %08x", d.mainlinkCtrl, (d.mainlinkCtrl & 1u) ? "enabled" : "off", d.stateCtrl,
             d.configCtrl, sm8750dp::configuredLanes(d.configCtrl), d.totalHorVer, d.activeHorVer, d.misc, d.laneMap, d.mainlinkReady,
             d.levels, d.tu);
    if (d.stream)
        note("dp p0: bist %08x, timing engine %08x (%s), intf config %08x, hsync %08x, vsync period %08x, display hctl %08x, tpg %08x",
             d.p0Bist, d.p0TimingEn, (d.p0TimingEn & 1u) ? "on" : "off", d.p0IntfConfig, d.p0HsyncCtl, d.p0VsyncPeriod, d.p0DisplayHctl,
             d.p0Tpg);
    note("dp controller: %s", d.why);
}

void reportPhy(const sm8750dp::Survey &s)
{
    const sm8750usbhost::Clocks &c = s.usb;
    if (!s.phy.read) {
        note("qmp: not read (the PHY's power domain or its aux/com_aux clock is off: usb3 phy gdsc %08x, aux %08x, com_aux %08x, pipe "
             "%08x, tcsr usb3 clkref %08x)", c.phyGdsc, c.aux, c.comAux, c.pipe, c.clkrefUsb3);
        return;
    }
    const sm8750dp::DpPhy &p = s.phy;
    const sm8750usbhost::Qmp &q = p.com;
    const unsigned o = sm8750usbhost::qmpOrientation(q.typec);
    note("qmp dp_com: mode %08x (%s), sw reset %08x, power down %08x, swi %08x, typec %08x (%s), typec pwrdn %08x, reset ovrd %08x (dp "
         "reset %s, usb3 reset %s); usb3 pcs status %08x power down %08x start %08x", q.phyMode, sm8750usbhost::qmpModeName(q.phyMode),
         q.swReset, q.powerDown, q.swi, q.typec, o == 0 ? "lanes by the PHY's own CC input" : o == 1 ? "normal" : "reverse", q.typecPwrdn,
         q.resetOvrd, (q.resetOvrd & sm8750dp::kOvrdDpReset) ? "held" : "released",
         (q.resetOvrd & sm8750dp::kOvrdUsbReset) ? "held" : "released", q.pcsStatus1, q.pcsPowerDown, q.pcsStart);
    char pd[64];
    sm8750dp::pdCtlText(p.pdCtl, pd, sizeof pd);
    note("qmp dp phy: revision %02x %02x %02x %02x, cfg %08x cfg_1 %08x, pd_ctl %08x (%s: %s), mode %08x, vco div %08x, status %08x "
         "(tsync %s, ready %s), aux int status %08x; dp serdes c_ready %08x (%s) cmn %08x (freq %s, pll %s)", p.revision[0] & 0xffu,
         p.revision[1] & 0xffu, p.revision[2] & 0xffu, p.revision[3] & 0xffu, p.cfg, p.cfg1, p.pdCtl, pd,
         sm8750dp::pdCtlVerdict(p.pdCtl), p.mode, p.vcoDiv, p.status, (p.status & sm8750dp::kPhyTsyncDone) ? "done" : "no",
         (p.status & sm8750dp::kPhyReady) ? "yes" : "no", p.auxIntStatus, p.cReadyStatus,
         (p.cReadyStatus & sm8750dp::kCReady) ? "ready" : "not ready", p.cmnStatus,
         (p.cmnStatus & sm8750dp::kCmnFreqDone) ? "done" : "no", (p.cmnStatus & sm8750dp::kCmnPllLocked) ? "locked" : "not locked");
    note("qmp dp phy aux_cfg0..9 as found: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", p.auxCfg[0] & 0xffu, p.auxCfg[1] & 0xffu,
         p.auxCfg[2] & 0xffu, p.auxCfg[3] & 0xffu, p.auxCfg[4] & 0xffu, p.auxCfg[5] & 0xffu, p.auxCfg[6] & 0xffu, p.auxCfg[7] & 0xffu,
         p.auxCfg[8] & 0xffu, p.auxCfg[9] & 0xffu);
}

void reportPath(const sm8750dp::Survey &s, char *summary, size_t size)
{
    using namespace sm8750dpu;
    const sm8750dp::SecondPath &p = s.path;
    if (!p.read) {
        note("dpu dp side: not read (the display gate is closed)");
        snprintf(summary, size, "dpu not read");
        return;
    }
    const sm8750dp::PathView v = sm8750dp::viewPath(p);
    if (!v.readable) {
        note("dpu dp side: resource snapshot incomplete");
        snprintf(summary, size, "dpu resource state unknown");
        return;
    }
    note("dpu top: intf sel %08x, dp phy intf sel %08x, intr en %08x (intf0 underrun %s vsync %s) status %08x", p.intfSel, p.dpPhyIntfSel,
         p.intrEn, ((p.intrEn >> kIntrIntfUnderrun[0]) & 1u) ? "on" : "off", ((p.intrEn >> kIntrIntfVsync[0]) & 1u) ? "on" : "off",
         p.intrStatus);
    for (unsigned i = 0; i < kCtlCount; ++i) {
        const CtlView c = viewCtl(p.ctls[i]);
        if (!((v.busyCtls >> i) & 1u) && i != 1) continue;
        note("dpu ctl%u: top %08x (%s, group %u), intf %#x, lm %#x, pipes %#x fetch %#x, merge_3d %#x, dsc %#x, flush %08x%s", i,
             p.ctls[i].top, c.video ? "video" : "command", c.group, c.intfs, c.lms, c.pipes, c.fetch, c.merge3d, c.dsc, p.ctls[i].flush,
             (v.busyCtls >> i) & 1u ? "" : " (free)");
    }
    for (unsigned i = 0; i < kLmCount; ++i) {
        const LmView l = viewLm(p.lms[i]);
        if (!p.lms[i].outSize && !l.stagedPipes && !((v.busyLms >> i) & 1u)) continue;
        note("dpu lm%u: out %ux%u, op %08x%s, staged pipes %#x from stage %d%s", i, l.out.w, l.out.h, p.lms[i].opMode,
             l.right ? " (right of a pair)" : "", l.stagedPipes, l.firstStage, (v.busyLms >> i) & 1u ? "" : " (in no CTL: stale)");
    }
    note("dpu merge_3d: 0 %08x/%08x 1 %08x/%08x 2 %08x/%08x 3 %08x/%08x (mux/mode)", p.merge3d[0][0], p.merge3d[0][1], p.merge3d[1][0],
         p.merge3d[1][1], p.merge3d[2][0], p.merge3d[2][1], p.merge3d[3][0], p.merge3d[3][1]);
    for (unsigned k = 0; k < 2; ++k) {
        const IntfRegs &f = p.intf[k];
        const IntfTiming t = viewIntf(f);
        note("dpu intf%u (%s): en %08x (timing engine %s), config %08x config2 %08x, %ux%u (htotal %u vtotal %u), mux %08x, status %08x, "
             "frame count %08x, intr en %08x status %08x", k ? 3u : 0u, k ? "DP MST" : "DP", f.en, t.enabled ? "running" : "off",
             f.config, f.config2, t.hactive, t.vactive, t.htotal, t.vtotal, f.mux, f.status, f.frameCount, f.intrEn, f.intrStatus);
    }
    if (v.panelCtl >= 0)
        note("dpu: the panel's path is ctl%d (intf %#x, lm %#x, merge_3d %#x); busy: ctls %#x, lms %#x, merge_3d %#x, intfs %#x", v.panelCtl,
             v.panelIntfs, v.panelLms, v.panelMerge3d, v.busyCtls, v.busyLms, v.busyMerge3d, v.busyIntfs);
    else
        note("dpu: no CTL drives INTF1/INTF2 (the panel's path was not found); busy: ctls %#x, lms %#x", v.busyCtls, v.busyLms);
    if (v.fourK)
        note("dpu verdict: ctl%d, lm%d/lm%d, merge_3d 1 and intf0 appear idle in the snapshot", v.dpCtl, 2 * v.dpLmPair,
             2 * v.dpLmPair + 1);
    else
        note("dpu verdict: DP path ctl %d, lm pair %d (lm%d/lm%d), merge_3d 1 %s, intf0 %s: %s", v.dpCtl, v.dpLmPair,
             v.dpLmPair >= 0 ? 2 * v.dpLmPair : -1, v.dpLmPair >= 0 ? 2 * v.dpLmPair + 1 : -1, v.merge3d1Free ? "free" : "taken",
             v.intf0Running ? "running" : v.intf0Free ? "free" : "taken",
             v.dpCtl >= 0 && v.dpLmPair >= 0 && v.intf0Free ? "narrow-path candidates appear idle" : "no idle DP path candidate");
    snprintf(summary, size, "panel ctl%d lm %#x; dp ctl%d lm pair %d merge_3d1 %s intf0 %s", v.panelCtl, v.panelLms, v.dpCtl, v.dpLmPair,
             v.merge3d1Free ? "free" : "taken", v.intf0Running ? "running" : v.intf0Free ? "free" : "taken");
}

// ------------------------------------------------------------------------------------------ port log ring (producer: Sm8750Power's thread)
constexpr unsigned kRing = 32;
Sm8750PortEvent gRing[kRing];
volatile uint32_t gHead, gTail;   // monotonic counts; index = count & (kRing - 1)
uint32_t gDropped;
sm8750irq::Waiter gWake;

void pushEvent(const Sm8750PortEvent *event)
{
    const uint32_t head = __atomic_load_n(&gHead, __ATOMIC_RELAXED);
    const uint32_t tail = __atomic_load_n(&gTail, __ATOMIC_ACQUIRE);
    if (head - tail >= kRing) {
        __atomic_add_fetch(&gDropped, 1u, __ATOMIC_RELAXED);
        gWake.kick();
        return;
    }
    Sm8750PortEvent copy = {};
    copy.sequence = event->sequence;
    copy.length = event->length < SM8750_PORT_EVENT_MAX ? event->length : SM8750_PORT_EVENT_MAX;
    for (uint32_t i = 0; i < SM8750_PORT_EVENT_MAX; ++i) copy.data[i] = i < copy.length ? event->data[i] : 0;
    gRing[head & (kRing - 1)] = copy;
    __atomic_store_n(&gHead, head + 1, __ATOMIC_RELEASE);
    gWake.kick();
}

void logRaw(const Sm8750PortEvent &e)
{
    char hex[80] = "";
    unsigned at = 0;
    const uint32_t n = e.length < 32 ? e.length : 32;
    for (uint32_t i = 0; i < n && at + 3 < sizeof hex; ++i) at += size_t(snprintf(hex + at, sizeof hex - at, "%02x", e.data[i]));
    note("event #%u: %u bytes: %s", e.sequence, e.length, hex);
}

}  // namespace

class Sm8750Dp : public IOService {
    OSDeclareDefaultStructors(Sm8750Dp)
    sm8750dp::PortState ports[sm8750dp::kPorts];
    sm8750dp::PortState logPorts[sm8750dp::kPorts];   // worker's own copy for change logging (the callback's state stays authoritative)
    bool fSurveyDone, fResurveyed;
    uint32_t fEvents, fInvalid;
    char fSurveySummary[160];
    bool fTrainingAvailable;
    sm8750dp::DpTrainingEvents fTrainingEvents;
    unsigned fRestoreRetries;
    uint64_t fRestoreDue;
    uint32_t fRestoreLogged;

    static void event(void *ctx, const Sm8750PortEvent *raw)
    {
        auto *self = static_cast<Sm8750Dp *>(ctx);
        auto e = sm8750dp::decodePortEvent(raw->data, raw->length);
        if (!e.valid) return;
        auto &state = self->ports[e.port];
        sm8750dp::portStep(state, e);
        auto plan = sm8750dp::plugPlan(state);
        self->setProperty("HPD", state.hpd ? kOSBooleanTrue : kOSBooleanFalse);
        self->setProperty("AltMode", state.dp ? kOSBooleanTrue : kOSBooleanFalse);
        self->setProperty("LaneCount", plan.lanes, 32);
        self->setProperty("Orientation", state.orientation, 32);
        auto mux = sm8750dp::wcdPlan(state.dp, plan.usb3, state.orientation);
        self->setProperty("SBUPlanValid", (mux.valid && (!state.dp || plan.drive)) ? kOSBooleanTrue : kOSBooleanFalse);
        if (gArgs.level >= 1) pushEvent(raw);
    }

    void runSurvey(const char *kind)
    {
        sm8750dp::Survey s;
        gLoads = 0;
        gMapFailures = 0;
        sm8750dp::survey(s, [](uint64_t pa) { return load(pa); }, gArgs.hwGatedAhb);
        reportGate(s);
        reportCtrl(s);
        reportPhy(s);
        reportPath(s, fSurveySummary, sizeof fSurveySummary);
        note("%s: %llu MMIO loads, 0 stores; %u pages mapped, %u map failures", kind, (unsigned long long)gLoads, gPageCount,
             gMapFailures);
        unmapAll();
        if (!fSurveyDone) setProperty("sm8750-dp-survey", fSurveySummary);
        fSurveyDone = true;
    }

    void handleEvent(const Sm8750PortEvent &raw)
    {
        if (fEvents < gArgs.raw) logRaw(raw);
        fEvents++;
        const auto e = sm8750dp::decodePortEvent(raw.data, raw.length);
        if (!e.valid) {
            if (fInvalid < 16) note("event #%u: not decoded: %s", raw.sequence, e.why);
            fInvalid++;
            return;
        }
        auto &s = logPorts[e.port];
        const sm8750dp::PortStep step = sm8750dp::portStep(s, e);
        if (fTrainingAvailable) fTrainingEvents.submit(e);
        const sm8750dp::PinInfo pin = sm8750dp::pinInfo(e.pin);
        note("port %u: SVID 0x%04x%s, mux %u (%s), orientation %s, pin %c, HPD %s%s; %u events, %u plugs, %u unplugs, %u IRQ_HPD",
             e.port, e.svid, e.dp ? " DisplayPort" : "", e.mux, sm8750dp::muxName(e.mux), sm8750dp::orientationName(e.orientation),
             pin.letter, step.after.hpd ? "high" : "low", e.irq ? " IRQ" : "", step.after.events, step.after.plugs, step.after.unplugs,
             step.after.irqs);
        if (step.changes & sm8750dp::kChAttach) note("port %u: attach", e.port);
        if (step.changes & sm8750dp::kChDetach) note("port %u: detach", e.port);
        if (step.changes & sm8750dp::kChDpEnter) {
            note("port %u: DisplayPort alt mode entered: pin %c (%u lanes, %s)", e.port, pin.letter, pin.lanes,
                 pin.usb3 ? "USB3 + DP" : "USB 2 only");
        }
        if (step.changes & sm8750dp::kChDpExit) note("port %u: DisplayPort alt mode exit", e.port);
        if (step.changes & sm8750dp::kChPin) note("port %u: pin assignment changed: %c (%u lanes)", e.port, pin.letter, pin.lanes);
        if (step.changes & sm8750dp::kChOrientation) note("port %u: orientation %s", e.port, sm8750dp::orientationName(e.orientation));
        if (step.changes & sm8750dp::kChMux) note("port %u: mux %s", e.port, sm8750dp::muxName(e.mux));
        if (step.changes & sm8750dp::kChHpdUp) note("port %u: HPD high", e.port);
        if (step.changes & sm8750dp::kChHpdDown) note("port %u: HPD low", e.port);
        if (step.changes & sm8750dp::kChIrqHpd) note("port %u: IRQ_HPD (sink asks for attention)", e.port);
        if (step.changes & sm8750dp::kChIrqLow) note("port %u: IRQ_HPD with HPD low (not a DP event: ignored)", e.port);
        if (step.changes & sm8750dp::kChUnsupportedPin) note("port %u: pin %c is not a supported DP assignment on this board: not driven",
                                                             e.port, pin.letter);
        if (step.changes & sm8750dp::kChPinMuxMismatch)
            note("port %u: pin %c (%u lanes) does not match mux %u: not driven", e.port, pin.letter, pin.lanes, e.mux);
        if (step.changes & sm8750dp::kChRepeat) note("port %u: repeat: nothing changed", e.port);
        if (e.dp && (step.changes & (sm8750dp::kChDpEnter | sm8750dp::kChPin | sm8750dp::kChOrientation | sm8750dp::kChHpdUp))) {
            const sm8750dp::PlugPlan plan = sm8750dp::plugPlan(step.after);
            if (plan.drive) {
                const auto mux = sm8750dp::wcdPlan(step.after.dp, plan.usb3, step.after.orientation);
                char modes[96] = "";
                unsigned modeAt = 0;
                for (unsigned i = 0; i < sm8750dp::kStdModeCount; ++i)
                    if ((plan.modes >> i) & 1u)
                        modeAt += size_t(snprintf(modes + modeAt, sizeof modes - modeAt, "%s%s", modeAt ? "," : "",
                                                  sm8750dp::kStdModes[i].name));
                note("port %u: plan (logged, not written): WCD9395 enable %02x select %02x (%u register writes planned), QMP mode %u, "
                     "%u lanes, %s; modes at HBR3: %s", e.port, plan.switchEnable, plan.switchSelect, mux.count, plan.qmpMode,
                     plan.lanes, plan.usb3 ? "USB3 + DP" : "DP only", *modes ? modes : "none");
            }
        }
        if (!fResurveyed && gArgs.survey && (step.changes & sm8750dp::kChHpdUp)) {
            fResurveyed = true;
            note("first HPD high: re-reading the survey gates and words (read only)");
            runSurvey("re-read");
        }
    }

    unsigned liveLevel()
    {
        if (!fTrainingAvailable || !gArgs.train || !gArgs.live) return 0;
        if (dpSleepBlocked()) return 0;
        return 2;
    }

    void trainEvent(const sm8750dp::PortEvent &e, const sm8750dp::DpTrainingTicket &ticket, sm8750dp::DpAuxEngine &aux)
    {
        const unsigned level = liveLevel();
        aux.setStage(level);
        if (!level) {
            if (aux.active()) {
                if (!aux.close()) {
                    fRestoreRetries = 3;
                    fRestoreDue = nowMs() + 100;
                }
            }
            aux.forget();
            note("D3: live route refused (%s)", !gArgs.live ? "sm8750-dp-live=0" : !gArgs.train ? "sm8750-dp-train=0" : "system sleep enabled without a sleep gate");
            return;
        }
        sm8750dp::DpDiscovery result;
        const auto status = aux.trainingEvent(gArgs.train, e, ticket, result);
        const char *name = "other";
        switch (status) {
            case sm8750dp::DpDiscoveryStatus::Trained: name = "trained"; break;
            case sm8750dp::DpDiscoveryStatus::HpdLost: name = "HPD lost"; break;
            case sm8750dp::DpDiscoveryStatus::RouteError: name = "route error"; break;
            case sm8750dp::DpDiscoveryStatus::CapsError: name = "receiver caps error"; break;
            case sm8750dp::DpDiscoveryStatus::EdidError: name = "EDID error"; break;
            case sm8750dp::DpDiscoveryStatus::TrainError: name = "link training error"; break;
            case sm8750dp::DpDiscoveryStatus::Disconnected: name = "disconnected, route restored"; break;
            case sm8750dp::DpDiscoveryStatus::TopologyError: name = "branch topology not supported"; break;
            case sm8750dp::DpDiscoveryStatus::Probed: name = "probed"; break;
            case sm8750dp::DpDiscoveryStatus::Ignored: name = "ignored"; break;
        }
        if (status == sm8750dp::DpDiscoveryStatus::Trained) {
            const sm8750dp::DpExternalModes modes =
                sm8750dp::buildDpExternalModes(result.edid, result.training.link, sm8750dp::DpPixelFormat::Rgb8);
            note("D3: CR/EQ and alignment, %u lanes at %u kHz after %u attempts; DPCD %#x, EDID %u blocks, %u RGB8 timings, audio %s",
                 result.training.link.lanes, result.training.link.rateKhz, result.training.attempts, result.caps.revision,
                 1u + result.edid.extensionCount, unsigned(modes.count), result.edid.hasAudio() ? "yes" : "no");
            for (size_t i = 0; i < modes.count && i < 8; ++i) {
                const auto &t = modes.modes[i];
                note("D3: mode %zu: %ux%u@%u.%03u Hz (pixel %u kHz, timing id %u)", i, t.horizontal.active, t.vertical.active,
                     t.refresh16_16 >> 16, ((t.refresh16_16 & 0xffffu) * 1000u) >> 16, t.pixelHz / 1000u, modes.timingId(i));
            }
            setProperty("sm8750-dp-link", "trained");
        } else if (status != sm8750dp::DpDiscoveryStatus::Ignored) {
            note("D3: %s (EDID read %u, parse %u, training %u, AUX %u, caps retries %u)%s", name, unsigned(result.edidRead),
                 unsigned(result.edidParse), unsigned(result.training.status), unsigned(result.training.auxStatus),
                 unsigned(result.capsRetries), result.restorePending ? ", shared route restore pending" : "");
        }
        if (aux.restorePending()) {
            fRestoreRetries = 3;
            fRestoreDue = nowMs() + 100;
        } else {
            fRestoreRetries = 0;
            fRestoreDue = 0;
        }
    }

    void serviceTraining(sm8750dp::DpAuxEngine &aux)
    {
        if (!fTrainingAvailable) return;
        sm8750dp::PortEvent e;
        uint32_t generation = 0;
        while (fTrainingEvents.take(e, generation)) {
            const sm8750dp::DpTrainingTicket ticket = fTrainingEvents.ticket(generation);
            trainEvent(e, ticket, aux);
        }
        if (fRestoreDue && nowMs() >= fRestoreDue) {
            const bool restored = aux.close();
            if (restored) note("D3: shared route restored on retry");
            if (!restored) {
                if (fRestoreRetries) fRestoreRetries--;
                if (!fRestoreRetries) {
                    note("D3: shared route restore retry limit reached, lease retained");
                    fRestoreDue = 0;
                } else {
                    fRestoreDue = nowMs() + 100;
                }
            } else {
                fRestoreDue = 0;
                fRestoreRetries = 0;
            }
        }
        if (fRestoreLogged != (aux.restorePending() ? 1u : 0u)) {
            fRestoreLogged = aux.restorePending() ? 1u : 0u;
            if (fRestoreLogged) note("D3: shared route restore pending");
        }
    }

    void run()
    {
        if (gArgs.delay && gArgs.survey) {
            note("waiting %u s before the survey", gArgs.delay);
            IOSleep(gArgs.delay * 1000);
        }
        if (gArgs.survey) runSurvey("survey done");
        else note("no survey (sm8750-dp-survey=0: no MMIO at all)");
        fTrainingAvailable = gArgs.level >= 2 && gArgs.train && sm8750dp::dpBoardCombo().mode() == sm8750dp::DpComboMode::UsbOnly;
        if (gArgs.level >= 2) {
            note("D3: SM8750 combo-PHY provider %s", fTrainingAvailable ? "armed, awaiting a DisplayPort HPD event (nothing is written until one arrives)"
                                                                      : "disarmed (sm8750-dp-train=0)");
        }
        sm8750dp::DpAuxEngine aux(gArgs.level, fTrainingAvailable ? &sm8750dp::dpBoardCombo() : nullptr);
        for (;;) {
            const uint32_t seen = gWake.now();
            bool drained = false;
            for (;;) {
                const uint32_t tail = __atomic_load_n(&gTail, __ATOMIC_RELAXED);
                const uint32_t head = __atomic_load_n(&gHead, __ATOMIC_ACQUIRE);
                if (tail == head) break;
                const Sm8750PortEvent raw = gRing[tail & (kRing - 1)];
                __atomic_store_n(&gTail, tail + 1, __ATOMIC_RELEASE);
                handleEvent(raw);
                drained = true;
            }
            serviceTraining(aux);
            if (drained) continue;
            gWake.wait(seen, 1000);
        }
    }

    static void thread(void *self, wait_result_t)
    {
        thread_set_thread_name(current_thread(), "Sm8750Dp");
        static_cast<Sm8750Dp *>(self)->run();
    }

public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) return false;
        readArgs();
        static const Sm8750PortClient client = {event};
        if (sm8750_port_events(&client, this) < 0) return false;
        retain(); // PortEvents has no unregister API; callback owner is resident.
        if (gArgs.level >= 1) {
            note("start: sm8750-dp=%u%s%s: %s the port events (D2: needs Sm8750Power's DSP events); %s",
                 gArgs.level, gArgs.survey ? "" : " (survey=0)", gArgs.level >= 2 && gArgs.train ? ", D3/D4 live training requested" : "",
                 gArgs.survey ? "the D1 survey (DP controller, QMP DP half, the DPU's DP side, each block behind its clock gate), then"
                              : "no survey, only",
                 gArgs.level >= 2 && gArgs.train ? "a DP HPD event will take the combo-PHY route and train the link" : "nothing is written");
            thread_t t = nullptr;
            if (kernel_thread_start(&Sm8750Dp::thread, this, &t) == KERN_SUCCESS) {
                retain(); // the worker lives for the boot
                thread_deallocate(t);
            } else {
                note("worker thread failed to start; port state still publishes");
            }
        }
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(Sm8750Dp, IOService)
