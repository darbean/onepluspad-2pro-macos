// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of Sm8750Dp D1 (DpSurvey.h) on a register model: every gated block is loaded only behind its clock gate; the AUX FIFO
// and the HPD acknowledge word are never loaded; the decoders and the DPU path verdict.
// Origin: UniXNU-xiaomipad8pro package/PianoDp/tests/dp_host.cpp (D1 parts), adapted for the Erhai port.
#include "DpSurvey.h"
#include "DpPort.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

using namespace sm8750dp;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct Soc {
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint64_t> loads;
  uint32_t load(uint64_t pa)
  {
    loads.push_back(pa);
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  unsigned in(uint64_t base, uint64_t bytes) const
  {
    unsigned n = 0;
    for (uint64_t pa : loads) n += pa >= base && pa < base + bytes;
    return n;
  }
  bool loaded(uint64_t pa) const
  {
    for (uint64_t p : loads)
      if (p == pa) return true;
    return false;
  }
  void set(uint64_t pa, uint32_t v) { regs[pa] = v; }
  void mdssOn()
  {
    set(sm8750dpu::kGcc + sm8750dpu::kGccDispAhb, 1);
    set(sm8750dpu::kDispCc + sm8750dpu::kCcMdssGdsc, 0x80000000);
    set(sm8750dpu::kDispCc + sm8750dpu::kCcAhb, 1);
    set(sm8750dpu::kDispCc + sm8750dpu::kCcMdp, 1);
  }
  void dpClocks(bool aux, bool link, bool linkIntf, bool pixel0)
  {
    set(sm8750dpu::kDispCc + kCcDpAux, aux ? 1 : 0x80000000);
    set(sm8750dpu::kDispCc + kCcDpLink, link ? 1 : 0x80000000);
    set(sm8750dpu::kDispCc + kCcDpLinkIntf, linkIntf ? 1 : 0x80000000);
    set(sm8750dpu::kDispCc + kCcDpPixel0, pixel0 ? 1 : 0x80000000);
    set(sm8750dpu::kDispCc + kCcDpPixel1, 0x80000000);
    set(sm8750dpu::kDispCc + kCcDpCrypto, 0x80000000);
    set(sm8750dpu::kDispCc + kCcDpRouterLinkIntf, 0x80000000);
  }
  void qmp(bool gdsc, bool aux, bool comAux)
  {
    using namespace sm8750hw;
    set(kGcc + kGccUsb3PhyGdsc, gdsc ? 0x80000000 : 0);
    set(kGcc + kGccUsb3PhyAux, aux ? 1 : 0x80000000);
    set(kGcc + kGccUsb3PhyComAux, comAux ? 1 : 0x80000000);
  }
};

static sm8750dp::Survey run(Soc &soc, bool hwGatedAhb = false)
{
  Survey s;
  survey(s, [&](uint64_t pa) { return soc.load(pa); }, hwGatedAhb);
  return s;
}

constexpr uint64_t kQmpWindow = sm8750usbhost::kQmp, kQmpBytes = sm8750usbhost::kQmpBytes;
constexpr uint64_t kDpWindow = kDpFirst, kDpBytes = kDpEnd - kDpFirst;

static bool loadsAllowed(const Soc &soc)
{
  using namespace sm8750dpu;
  for (uint64_t pa : soc.loads) {
    const bool ok = (pa >= kGcc && pa < kGcc + 0x1f0000) || pa == sm8750hw::kTcsrUsb2ClkRef || pa == sm8750hw::kTcsrUsb3ClkRef ||
                    (pa >= kDispCc && pa < kDispCc + 0x20000) || (pa >= kDpWindow && pa < kDpWindow + kDpBytes) ||
                    (pa >= kQmpWindow && pa < kQmpWindow + kQmpBytes) || (pa >= kMdp && pa < kMdp + kMdpBytes);
    if (!ok) {
      std::printf("unexpected load %#llx\n", (unsigned long long)pa);
      return false;
    }
  }
  return true;
}
static bool neverSideEffects(const Soc &soc) { return !soc.loaded(kDpAux + kAuxDataNeverRead) && !soc.loaded(kDpAux + kAuxHpdAckNeverRead); }

static void testGates()
{
  using namespace sm8750dpu;
  {  // GCC's display AHB off: nothing of DISPCC, the controller or the DPU; the QMP's own gate closed too
    Soc soc;
    soc.set(kGcc + kGccDispAhb, 0x80000000);
    soc.qmp(false, true, true);
    const sm8750dp::Survey s = run(soc);
    CHECK(!s.mdss.readable && !s.clocks.read && !s.ctrl.core && !s.phy.read && !s.path.read);
    CHECK(soc.in(kDispCc, 0x20000) == 0);
    CHECK(soc.in(kDpWindow, kDpBytes) == 0);
    CHECK(soc.in(kMdp, kMdpBytes) == 0);
    CHECK(soc.in(kQmpWindow, kQmpBytes) == 0);
    CHECK(loadsAllowed(soc));
    CHECK(s.loads == soc.loads.size());
  }
  {  // enabled and hardware-gated GCC display AHB counts as readable behind the ahb-vote rule only, never for a branch only enabled
    Soc clear;
    clear.mdssOn();
    clear.dpClocks(false, false, false, false);
    clear.qmp(false, false, false);
    const sm8750dp::Survey reference = run(clear);
    CHECK(reference.mdss.readable && reference.clocks.read && reference.path.read && clear.in(kMdp, kMdpBytes) > 0);
    for (const uint32_t branch : {0x88000003u, 0x80000001u}) {
      for (const bool rule : {false, true}) {
        Soc soc;
        soc.set(kGcc + kGccDispAhb, branch);
        soc.set(kDispCc + kCcMdssGdsc, 0x80000000);
        soc.set(kDispCc + kCcAhb, 1);
        soc.set(kDispCc + kCcMdp, 1);
        soc.dpClocks(false, false, false, false);
        soc.qmp(false, false, false);
        const sm8750dp::Survey s = run(soc, rule);
        const bool behind = rule && branch == 0x88000003u;
        CHECK(s.mdss.readable == behind && s.clocks.read == behind && s.path.read == behind && !s.ctrl.core && !s.phy.read);
        CHECK(soc.in(kDispCc, 0x20000) == (behind ? clear.in(kDispCc, 0x20000) : 0u));
        CHECK(soc.in(kMdp, kMdpBytes) == (behind ? clear.in(kMdp, kMdpBytes) : 0u));
        CHECK(soc.in(kDpWindow, kDpBytes) == 0 && soc.in(kQmpWindow, kQmpBytes) == 0);
        CHECK(s.loads == soc.loads.size() && (behind ? s.loads == reference.loads : true));
        CHECK(loadsAllowed(soc) && neverSideEffects(soc));
      }
    }
  }
  {  // MDSS on, every DP clock off: DISPCC's DP words and the DPU's DP side only; no DP controller load
    Soc soc;
    soc.mdssOn();
    soc.dpClocks(false, false, false, false);
    soc.qmp(false, false, false);
    const sm8750dp::Survey s = run(soc);
    CHECK(s.mdss.readable && s.clocks.read && !s.ctrl.core && s.path.read);
    CHECK(soc.loaded(kDispCc + kCcDpAux) && soc.loaded(kDispCc + kCcDpPixel0Rcg + kRcgN));
    CHECK(soc.in(kDpWindow, kDpBytes) == 0);
    CHECK(soc.in(kQmpWindow, kQmpBytes) == 0);
    CHECK(soc.loaded(kMdp + kIntfBase + kIntfStride * 0 + kIntfEn) && soc.loaded(kMdp + kIntfBase + kIntfStride * 3 + kIntfEn));
    CHECK(soc.loaded(kMdp + kCtlBase + kCtlStride * 1 + kCtlIntfActive) && soc.loaded(kMdp + kLmBase + kLmStride * 2 + kLmOutSize));
    CHECK(!soc.loaded(kMdp + kIntfBase + kIntfStride * 1 + kIntfEn));
    CHECK(loadsAllowed(soc));
  }
  {  // the AUX clock on but the MDSS GDSC off: the controller stays unread
    Soc soc;
    soc.mdssOn();
    soc.set(kDispCc + kCcMdssGdsc, 0);
    soc.dpClocks(true, true, true, true);
    const sm8750dp::Survey s = run(soc);
    CHECK(!s.mdss.readable && !s.ctrl.core && !s.path.read);
    CHECK(soc.in(kDpWindow, kDpBytes) == 0);
    CHECK(soc.in(kMdp, kMdpBytes) == 0);
  }
  {  // core clocks on, link off: ahb + aux only
    Soc soc;
    soc.mdssOn();
    soc.dpClocks(true, false, true, true);
    soc.set(kDpAhb + kAhbHwVersion, 0x10050001);
    soc.set(kDpAux + kAuxHpdIntStatus, 0x40000000);
    soc.set(kDpAux + kAuxHpdCtrl, 1);
    const sm8750dp::Survey s = run(soc);
    CHECK(s.ctrl.core && !s.ctrl.link && !s.ctrl.stream);
    CHECK(soc.in(kDpAhb, kDpAhbBytes) > 0);
    CHECK(soc.in(kDpLink, kDpLinkBytes) == 0 && soc.in(kDpP0, kDpP0Bytes) == 0);
    CHECK(neverSideEffects(soc));
    const Version v = hwVersion(s.ctrl.hwVersion);
    CHECK(v.major == 1 && v.minor == 5 && v.step == 1);
    CHECK(hpdState(s.ctrl.hpdIntStatus) == 2 && !std::strcmp(hpdStateName(2), "connected"));
  }
  {  // link on, pixel0 off: no p0
    Soc soc;
    soc.mdssOn();
    soc.dpClocks(true, true, true, false);
    soc.set(kDpLink + kLinkConfigCtrl, 0x30 | 0x100);
    const sm8750dp::Survey s = run(soc);
    CHECK(s.ctrl.core && s.ctrl.link && !s.ctrl.stream);
    CHECK(soc.in(kDpLink, kDpLinkBytes) > 0 && soc.in(kDpP0, kDpP0Bytes) == 0);
    CHECK(configuredLanes(s.ctrl.configCtrl) == 4);
  }
  {  // everything clocked: all four blocks, still no FIFO or acknowledge read; nothing of p1 (MST)
    Soc soc;
    soc.mdssOn();
    soc.dpClocks(true, true, true, true);
    soc.qmp(true, true, true);
    soc.set(kQmpWindow + kQmpDpPhy + kDpPhyPdCtl, 0x67);
    soc.set(kQmpWindow + kQmpDpPhy + kDpPhyRevision0, 0x00);
    soc.set(kQmpWindow + kQmpDpPhy + kDpPhyRevision0 + 12, 0x80);
    soc.set(kQmpWindow + sm8750usbhost::kDpComPhyMode, 3);
    const sm8750dp::Survey s = run(soc);
    CHECK(s.ctrl.core && s.ctrl.link && s.ctrl.stream && s.phy.read);
    CHECK(soc.in(kDpP0, kDpP0Bytes) > 0 && soc.in(kDpP1, 0x9c) == 0);
    CHECK(neverSideEffects(soc));
    CHECK(soc.loaded(kQmpWindow + kQmpDpSerdes + kSerdesCReadyStatus) && soc.loaded(kQmpWindow + kQmpDpPhy + kDpPhyStatus));
    CHECK(s.phy.pdCtl == 0x67 && s.phy.revision[3] == 0x80 && s.phy.com.phyMode == 3);
    CHECK(loadsAllowed(soc));
  }
  {  // the QMP gate alone: GDSC on, com_aux off: not read
    Soc soc;
    soc.mdssOn();
    soc.qmp(true, true, false);
    const sm8750dp::Survey s = run(soc);
    CHECK(!s.phy.read && soc.in(kQmpWindow, kQmpBytes) == 0);
  }
}

static void testDecoders()
{
  CHECK(hwVersion(0x10020000).major == 1 && hwVersion(0x10020000).minor == 2 && hwVersion(0x10020000).step == 0);
  CHECK(hpdState(0x00000000) == 0 && hpdState(0x20000000) == 1 && hpdState(0x40000000) == 2);
  const Rcg r = rcg(0x80000000, 0x0000010b);
  CHECK(!r.on && r.source == 1 && r.halfDivider == 0xb && r.mode == 0);
  CHECK(rcg(0x2, 0x2000).on && rcg(0x2, 0x2000).mode == 2);
  CHECK(configuredLanes(0x00) == 1 && configuredLanes(0x10) == 2 && configuredLanes(0x30) == 4);
  char pd[64];
  pdCtlText(0x67, pd, sizeof pd);
  CHECK(!std::strcmp(pd, "pwrdn|psr|aux|pll|clamp"));
  pdCtlText(0, pd, sizeof pd);
  CHECK(!std::strcmp(pd, "none"));
  CHECK(!std::strcmp(pdCtlVerdict(0x02), "msm's powered-off value (PSR only)"));
  CHECK(!std::strcmp(pdCtlVerdict(0x67), "powered, AUX on, no lanes (msm's AUX-initialised state)"));
  CHECK(!std::strcmp(pdCtlVerdict(0x7f), "powered with lanes (a link was up)"));
}

static void testPath()
{
  using namespace sm8750dpu;
  SecondPath p;
  p.read = true;
  p.ctls[0].intfActive = 0x6;
  p.ctls[0].layerActive = 0x3;
  p.ctls[0].merge3dActive = 0x1;
  p.ctls[0].pipeActive = (1u << 16) | (1u << 17);
  PathView v = viewPath(p);
  CHECK(v.panelCtl == 0 && v.panelLms == 0x3 && v.panelMerge3d == 0x1 && v.panelIntfs == 0x6);
  CHECK(v.dpCtl == 1 && v.dpLmPair == 1 && v.merge3d1Free && v.intf0Free && !v.intf0Running && v.fourK);
  p.ctls[1].layerActive = 0x4;
  p.ctls[1].intfActive = 0;
  v = viewPath(p);
  CHECK(v.dpCtl == 2 && v.dpLmPair == 2 && !v.fourK);
  p.ctls[1] = {};
  p.intf[0].en = 1;
  v = viewPath(p);
  CHECK(v.intf0Running && !v.intf0Free && !v.fourK);
  p.intf[0] = {};
  p.ctls[0].merge3dActive = 0x3;
  v = viewPath(p);
  CHECK(!v.merge3d1Free && !v.fourK);
  p.ctls[0].merge3dActive = 1;
  p.ctls[1].wbActive = 1;
  p.ctls[2].dscActive = 1;
  p.merge3d[1][1] = 1;
  v = viewPath(p);
  CHECK(v.readable && v.dpCtl == 3 && !v.merge3d1Free && !v.fourK);
  p.ctls[2].dscActive = UINT32_MAX;
  v = viewPath(p);
  CHECK(!v.readable && v.dpCtl == -1 && !v.fourK);
}

// The D2 port decoder and the Erhai WCD9395 plan: notification layout, pin table, HPD state machine, 4K60 lane budget.
static std::vector<uint8_t> notify(uint8_t port, uint8_t orientation, uint8_t mux, uint16_t svid, uint8_t ext)
{
  std::vector<uint8_t> m(32, 0);
  const uint32_t owner = kPanOwner, type = 2, opcode = kPanNotify | uint32_t(svid) << 16;
  std::memcpy(&m[0], &owner, 4);
  std::memcpy(&m[4], &type, 4);
  std::memcpy(&m[8], &opcode, 4);
  m[12] = port;
  m[13] = orientation;
  m[14] = mux;
  m[18] = uint8_t(svid);
  m[19] = uint8_t(svid >> 8);
  m[20] = ext;
  return m;
}
static uint8_t dpExt(uint8_t pin, bool hpd, bool irq) { return uint8_t(pin | (hpd ? 0x40 : 0) | (irq ? 0x80 : 0)); }
static PortEvent dec(const std::vector<uint8_t> &m) { return decodePortEvent(m.data(), uint32_t(m.size())); }

static void testPort()
{
  {
    const PortEvent bad = decodePortEvent(nullptr, 0);
    CHECK(!bad.valid);
    const auto shortMsg = notify(0, 0, kMuxDp4, kSvidDp, dpExt(3, true, false));
    CHECK(!decodePortEvent(shortMsg.data(), 31).valid);
    const PortEvent e = dec(shortMsg);
    CHECK(e.valid && e.dp && e.hpd && e.pin == 3 && e.svid == kSvidDp);
  }
  {
    CHECK(pinInfo(3).lanes == 4 && pinInfo(3).supported && pinInfo(3).qmpMode == 2 && !pinInfo(3).usb3);
    CHECK(pinInfo(4).lanes == 2 && pinInfo(4).usb3 && pinInfo(4).qmpMode == 3);
    CHECK(!pinInfo(1).supported && !pinInfo(2).supported && pinInfo(2).lanes == 2 && pinInfo(2).usb3);
    CHECK(fittingModes(4) & 1u);
    CHECK(!(fittingModes(2) & 1u));
    CHECK(!(fittingModes(1) & 1u));
  }
  {
    PortState s;
    PortStep st = portStep(s, dec(notify(0, 0, kMuxUsb3, 0xff00, 0)));
    CHECK((st.changes & kChAttach) && !st.after.dp && !st.after.hpd);
    st = portStep(s, dec(notify(0, 0, kMuxDp4, kSvidDp, dpExt(3, false, false))));
    CHECK((st.changes & kChDpEnter) && st.after.dp && !st.after.hpd);
    const PlugPlan plan = plugPlan(s);
    CHECK(plan.drive && plan.lanes == 4 && !plan.usb3 && plan.qmpMode == 2);
    CHECK(plan.switchEnable == 0xe0 && plan.switchSelect == 0x40);
    st = portStep(s, dec(notify(0, 0, kMuxDp4, kSvidDp, dpExt(3, true, false))));
    CHECK((st.changes & kChHpdUp) && st.after.hpd);
    st = portStep(s, dec(notify(0, 1, kMuxDp4, kSvidDp, dpExt(3, true, false))));
    CHECK((st.changes & kChOrientation) && st.after.hpd);
    const PlugPlan rev = plugPlan(s);
    CHECK(rev.switchSelect == 0x80);
    st = portStep(s, dec(notify(0, 1, kMuxDp4, kSvidDp, dpExt(3, true, true))));
    CHECK((st.changes & kChIrqHpd) && st.after.irqs == 1);
    st = portStep(s, dec(notify(0, 1, kMuxDp4, kSvidDp, dpExt(3, false, false))));
    CHECK((st.changes & kChHpdDown) && st.after.unplugs == 1);
    st = portStep(s, dec(notify(0, 0, kMuxNone, kSvidDp, 0)));
    CHECK((st.changes & kChDpExit) && !st.after.dp);
    CHECK(!plugPlan(s).drive);
  }
  {
    PortState s;
    PortStep st = portStep(s, dec(notify(0, 0, kMuxDp4, kSvidDp, dpExt(1, true, false))));
    CHECK((st.changes & kChUnsupportedPin) && !plugPlan(s).drive);
    PortState t;
    st = portStep(t, dec(notify(0, 0, kMuxDp4, kSvidDp, dpExt(4, true, false))));
    CHECK((st.changes & kChPinMuxMismatch) && !plugPlan(t).drive);
    PortState u;
    st = portStep(u, dec(notify(0, 0, kMuxUsb3Dp, kSvidDp, dpExt(3, true, false))));
    CHECK((st.changes & kChPinMuxMismatch) && !plugPlan(u).drive);
    PortState w;
    st = portStep(w, dec(notify(0, 0, kMuxUsb3Dp, kSvidDp, dpExt(4, true, false))));
    CHECK(!(st.changes & kChPinMuxMismatch));
    const PlugPlan p4 = plugPlan(w);
    CHECK(p4.drive && p4.lanes == 2 && p4.usb3 && p4.switchEnable == 0xf8 && p4.switchSelect == 0x54);
  }
}

int main()
{
  testGates();
  testDecoders();
  testPath();
  testPort();
  std::printf("Sm8750Dp D1/D2 host tests: %s\n", failures ? "FAILED" : "passed");
  return failures ? 1 : 0;
}
