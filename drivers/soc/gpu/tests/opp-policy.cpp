// SPDX-License-Identifier: BSD-2-Clause-Patent
// Uses the pinned upstream A830PowerFakes.h register/scheduler model.
#include "GpuDesk.h"
#include "A830Governor.h"
#include "ErhaiGpuInputs.h"
#include "A830Suspend.h"
#include "Adreno830OppMax.h"
#include "../../thermal/ThermalEnvelope.h"

extern "C" uint64_t erhai_gpu_activity();
extern "C" void erhai_gpu_set_policy(unsigned);
extern "C" uint32_t erhai_gpu_feedback(uint32_t *,uint64_t *,bool *,uint64_t *);

static const Adreno830Level bins[][16] = {SM8750_GPU_BIN0_LEVELS, SM8750_GPU_BIN1_LEVELS,
    SM8750_GPU_BIN2_LEVELS, SM8750_GPU_BIN3_LEVELS, SM8750_GPU_BIN4_LEVELS, SM8750_GPU_BIN5_LEVELS};
static const unsigned counts[] = {SM8750_GPU_BIN0_COUNT, SM8750_GPU_BIN1_COUNT, SM8750_GPU_BIN2_COUNT,
    SM8750_GPU_BIN3_COUNT, SM8750_GPU_BIN4_COUNT, SM8750_GPU_BIN5_COUNT};
static uint32_t temperature = 450;
static uint32_t tsens(void *, uint32_t) { return temperature | (1u << 21); }

static void initBin2(A830PowerState &power, A830Recovery &recovery, A830Dcvs &dcvs, A830DcvsConfig c,
                     const A830PowerEnv &env=gPowerEnv, A830PowerConfig pc={})
{
    resetAll();
    CHECK(power.init(pc,gIo,env,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,env,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(c.initialLevel,c.initialBus);
    static const A830DcvsTable table={bins[2],uint8_t(counts[2]),kDdr,12};
    static const Sm8750TsensIo sensors={nullptr,tsens};
    temperature=450;
    CHECK(dcvs.init(c,table,gIo,env,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
    CHECK(dcvs.start()==kIOReturnSuccess);
}

/* The desk under the governor, on erhai's levels. */
struct GovernedDesk {
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    Desk desk{dcvs};
    GovernedDesk()
    {
        A830DcvsConfig c;
        c.acd=true;c.initialLevel=1;c.idleWindowMs=250;
        initBin2(power,recovery,dcvs,c);
    }
    Desk &settled(const Desk::Load &load) {desk.run(&load,1000);desk.count();desk.run(&load,5000);return desk;}
};

static void testDisplayedFrames()
{
    {   // A light repaint every refresh, begun late in it: still being drawn shortly before each refresh, and in time at a low clock.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=700,.startMs=4.5,.ahead=1});
        CHECK(d.fps()>119 && d.mhz()<350);
    }
    {   // 330 MHz of work.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=2750,.startMs=4.5});
        CHECK(d.fps()>119 && d.mhz()<530 && d.high()==0);
    }
    {   // Frames of 9.5 ms at 443 MHz: 60 Hz would keep the GPU 57 % busy; it goes up until they make every refresh.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=4200,.ahead=1});
        CHECK(d.fps()>119 && d.high()==0);
    }
    {   // Frames no clock makes faster: the clock is not raised for them but for a try a second.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=1500,.fixedMs=7.5,.ahead=1});
        CHECK(d.fps()<61 && d.high()<0.2);
    }
    {   // Frames the top clock does not make in time: what 60 Hz needs is enough.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=9500,.ahead=1});
        CHECK(d.fps()>59 && d.fps()<61 && d.mhz()<840);
    }
    {   // A video on the 120 Hz panel, drawn late in the refresh: no clock shows more of it.
        for(const double start:{0.5,2.5,4.5,6.5}) {
            GovernedDesk g;
            const Desk &d=g.settled({.kcycles=3700,.startMs=start,.everyRefresh=2,.ahead=2});
            CHECK(d.fps()>59 && d.fps()<61 && d.mhz()<620 && d.high()==0);
        }
    }
    {   // A video with a frame of the interface between two of its own, about three times a second.
        GovernedDesk g;
        const Desk::Load video={.kcycles=4100,.startMs=2.5,.everyRefresh=2},both={.kcycles=4100,.startMs=2.5};
        const auto seconds=[&](unsigned n) {for(n*=3;n;--n)g.desk.run(&video,325),g.desk.run(&both,Desk::Refresh/1e6);};
        seconds(1);
        g.desk.count();
        seconds(5);
        CHECK(g.desk.fps()>59 && g.desk.mhz()<700 && g.desk.high()<0.15);
    }
    {   // From a video to an animation: every refresh again at once.
        GovernedDesk g;
        const Desk::Load video={.kcycles=3700,.startMs=4.5,.everyRefresh=2},drag={.kcycles=2700};
        g.settled(video);
        g.desk.count();
        g.desk.run(&drag,250);
        CHECK(g.desk.fps()>112);
    }
    {   // Begun too late for the next refresh, they still make the one after it.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=4200,.startMs=4.5,.ahead=1});
        CHECK(d.fps()>59 && d.high()==0);
    }
    {   // An animation begun on a quiet desktop, one frame at a time: a frame that misses its refresh does not make it a video.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=2700,.startMs=4.5,.ahead=1});
        CHECK(d.fps()>119);
    }
    {   // One heavy frame among light ones: forgotten after some windows, and the light ones never double on it.
        GovernedDesk g;
        const Desk::Load light={.kcycles=700},heavy={.kcycles=6000};
        g.settled(light);
        const uint8_t before=g.dcvs.level();
        g.desk.run(&heavy,8);
        uint8_t most=0;
        for(unsigned i=0;i<15;++i) {g.desk.run(&light,10);if(g.dcvs.level()>most)most=g.dcvs.level();}
        CHECK(most>before && g.dcvs.level()==before);
    }
}

static void testWaitedWork()
{
    // A third of a millisecond at the top clock, waited for by a CPU that then needs one for the next piece; nothing was shown yet, or a caret.
    const Desk::Load caret={.kcycles=300,.everyRefresh=60};
    for(const bool shown:{false,true}) {
        GovernedDesk g;
        if(shown)g.settled(caret);
        g.desk.waited(330,1,500);
        g.desk.count();
        const double rate=g.desk.waited(330,1,3000);
        CHECK(rate>550 && g.desk.mhz()<600);
    }
    // The same share of the time with frames of a display whose deadlines the clock does not follow, 15 a second.
    A830Governor governor;
    uint64_t now=1000000000;
    const auto windows=[&](bool shown) {
        for(unsigned i=0;i<24;++i,now+=16666667) {if(shown && i%4==0)governor.shown(now);governor.window(now,400000,450);}
        return governor.khz();
    };
    CHECK(windows(true)==240000);
    CHECK(windows(false)==400000);
    CHECK(windows(true)==240000);
}

static void testIdleAndResume()
{
    GovernedDesk g;
    const Desk::Load video={.kcycles=5000,.everyRefresh=2};
    g.settled(video);
    const uint32_t running=g.dcvs.khz(g.dcvs.level());
    CHECK(running>=443000);
    g.desk.run(nullptr,130);
    CHECK(g.dcvs.isIdle() && g.dcvs.level()==1);
    // Nothing looks at an idle GPU for idleWindowMs; the first submission does, and starts at twice what the load needed before.
    const uint32_t votes=g.dcvs.stats().votes;
    g.desk.run(nullptr,400);
    CHECK(g.dcvs.stats().votes==votes);
    g.desk.run(&video,17);
    CHECK(!g.dcvs.isIdle() && g.dcvs.khz(g.dcvs.level())>running);
    g.desk.run(&video,600);
    CHECK(g.dcvs.khz(g.dcvs.level())==running);
    // A light one does not inherit it: the resume is from what was asked last, for the one window that measures it.
    const Desk::Load caret={.kcycles=300,.everyRefresh=60};
    g.desk.run(&caret,2000);
    g.desk.count();
    g.desk.run(&caret,2000);
    CHECK(g.desk.mhz()<200);
    // The first frame of an animation is a whole desktop's: 4 million cycles make its refresh.
    g.desk.run(nullptr,200);
    CHECK(g.dcvs.isIdle());
    g.desk.run(&video,5);
    CHECK(g.dcvs.khz(g.dcvs.level())>=700000);
}

/* A submission between the look that finds the GPU idle and the mark of it. */
static void testIdleRace()
{
    GovernedDesk g;
    g.dcvs.noteSubmit();
    g.desk.run(nullptr,60);
    gHw.readHook=[&](uint8_t window,uint32_t offset,uint32_t *) {
        if(window==A830PowerWinGmu && offset==M(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0) && gEnv.wakes==0) {
            const uint64_t now=gEnv.now;
            gEnv.now-=65000000;g.dcvs.noteSubmit();gEnv.now=now;   // delayed submission already older than idleMs
            gHw.readHook=nullptr;
        }
        return false;
    };
    gEnv.now+=20000000;
    CHECK(g.dcvs.serviceTick(gEnv.now)<=gEnv.now+1000000 && g.dcvs.isIdle());
    gEnv.now+=1000000;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(!g.dcvs.isIdle());
}

static void testOutOfOrderSubmit()
{
    GovernedDesk g;
    g.dcvs.noteSubmit();
    g.dcvs.serviceTick(gEnv.now);
    gEnv.now+=90000000;
    g.dcvs.noteSubmit();
    const auto bursts=g.dcvs.stats().burstStarts;
    gEnv.now-=80000000;  // an earlier producer finishes after the new one
    g.dcvs.noteSubmit();
    CHECK(g.dcvs.stats().burstStarts==bursts);
    gEnv.now+=100000000;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(!g.dcvs.isIdle());
}

static void testThermalVoteRounding()
{
    A830PowerState power;
    A830Recovery recovery;
    A830Dcvs dcvs;
    A830DcvsConfig config;
    config.acd=true;
    initBin2(power,recovery,dcvs,config);
    sm8750thermal::envelope::GpuVote slot;
    unsigned attempts=0;
    bool online=true;
    auto vote=[&](unsigned khz) {
        ++attempts;
        if(online)adreno830_dcvs_set_ceiling(khz);
        return online;
    };
    auto update=[&](unsigned khz,unsigned required) {
        slot.update(khz,required,vote,adreno830_dcvs_park_if_above);
        dcvs.serviceTick(gEnv.now);
        return dcvs.khz(dcvs.ceiling());
    };

    CHECK(update(825000,0)==734000);
    online=false;
    CHECK(update(734000,734000)==734000);
    CHECK(update(734000,734000)==734000 && attempts==3);
    online=true;
    CHECK(update(734000,734000)==734000 && attempts==4);
    CHECK(update(0,0)==1100000);  // A permanent park would prevent this release.
    online=false;
    adreno830_dcvs_set_ceiling(525000);  // Another client holds a tighter slot.
    CHECK(update(734000,734000)==525000);
    adreno830_dcvs_set_ceiling(0);
    CHECK(update(734000,734000)==160000);  // An unprotected 1100 MHz bin still parks.
}

static void testOppMaxPublication()
{
    for (unsigned bin = 0; bin < 6; ++bin) {
        Adreno830OppMax published;
        A830VoteTables votes{};
        CHECK(published.mhz() == 0);
        for (unsigned i = 0; i < counts[bin]; ++i) {
            votes.level[i] = bins[bin][i];
            ++votes.levels;
            CHECK(published.mhz() == 0);
        }
        published.publish(votes);
        CHECK(published.mhz() == bins[bin][counts[bin] - 1].khz / 1000);
    }
}

/* The DCVS on erhai's fused bin 2 under a saturating load: the whole table (1100 MHz) with ACD, the fastest level without an ACD value
 * (342 MHz) without it, said so in ceilingWhy; the sensors decide nothing here (105 C reported, the ceiling unchanged): only the external
 * ceiling, the thermal control's, lowers it. */
static void testFullTableAndAcd()
{
    for (unsigned bin=0; bin<6; ++bin) {
        resetAll();
        A830PowerState power;
        A830Recovery recovery;
        A830Dcvs dcvs;
        CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
        power.start(1,2);
        A830DcvsConfig c;
        c.acd=true;c.initialLevel=1;c.initialBus=2;
        const A830DcvsTable table={bins[bin],uint8_t(counts[bin]),kDdr,12};
        const Sm8750TsensIo sensors={nullptr,tsens};
        temperature=450;
        CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
        CHECK(dcvs.start()==kIOReturnSuccess);
        const auto step=[&] {
            gEnv.now+=16000000;
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
            dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
            dcvs.serviceTick(gEnv.now);
        };
        for(unsigned i=0;i<20;++i)step();
        CHECK(dcvs.khz(dcvs.ceiling())==bins[bin][counts[bin]-1].khz && dcvs.stats().ceilingWhy==0);
        CHECK(dcvs.khz(dcvs.level())==bins[bin][counts[bin]-1].khz);
        if(bin==2)CHECK(dcvs.khz(dcvs.ceiling())==1100000);
        dcvs.setAcd(false);
        CHECK(dcvs.khz(dcvs.ceiling())==342000 && dcvs.stats().ceilingWhy==A830DcvsCeilingAcdOff);
        dcvs.setAcd(true);
        for(unsigned i=0;i<4;++i)step();
        temperature=1100;step();step();
        uint32_t flags=0;
        CHECK(adreno830_thermal_state(&flags)==1100 && (flags&A830ThermalEmergency) && !(flags&A830ThermalLimiting));
        CHECK(dcvs.ceiling()==counts[bin] && dcvs.khz(dcvs.level())==bins[bin][counts[bin]-1].khz);
        adreno830_dcvs_set_ceiling(342000);step();
        CHECK(dcvs.khz(dcvs.ceiling())==342000 && dcvs.khz(dcvs.level())==342000);
        CHECK(adreno830_thermal_state(&flags)==1100 && (flags&A830ThermalLimiting));
        adreno830_dcvs_set_ceiling(0);step();
        CHECK(dcvs.ceiling()==counts[bin]);
        temperature=450;
    }
}

/* A vote the GMU refuses keeps the level and goes again with the next window's decision (never ends the frequency changes); a vote
 * with no answer is a GMU failure for the recovery. */
static void testVoteFailures()
{
    resetAll();
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830DcvsConfig c;
    c.acd=true;c.initialLevel=1;c.initialBus=2;
    initBin2(power,recovery,dcvs,c);
    const auto step=[&] {
        gEnv.now+=16000000;
        gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
        dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
        dcvs.serviceTick(gEnv.now);
    };
    step();
    const uint8_t before=dcvs.level();
    gOps.fail["perfVote"]=kIOReturnIOError;
    step();
    CHECK(dcvs.stats().voteFailures==1 && dcvs.level()==before && !recovery.pending());
    const unsigned votes=gOps.count("perfVote");
    dcvs.serviceTick(gEnv.now);   /* the same decision: not sent again */
    CHECK(gOps.count("perfVote")==votes);
    for(unsigned i=0;i<20;++i)step();
    CHECK(dcvs.level()==14 && dcvs.stats().voteFailures==1);
    dcvs.setAcd(false);step();
    gOps.fail["perfVote"]=kIOReturnNotResponding;
    dcvs.setAcd(true);step();
    CHECK(dcvs.stats().voteTimeouts==1 && recovery.pending());
}

/* The system suspend: a failed entry leaves the next sleep free to take part. */
static void testSuspendFailures()
{
    A830SuspendMachine m;
    CHECK(m.sleepWanted());
    m.sleepDone(A830SuspendFailed);
    CHECK(A830SuspendMachine::cancelWanted(A830SuspendFailed) && m.sleepWanted() && m.refusals==1);
    m.sleepDone(A830SuspendOk);
    CHECK(!m.sleepWanted() && m.wakeWanted());
}

/* A failed P1 slumber entry goes to the recovery; once the GPU is back, the next quiet period slumbers again. */
static void testSlumberAfterFailure()
{
    resetAll();
    A830PowerState power;A830Recovery recovery;
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=50;
    CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(1,2);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    power.tick(gEnv.now);
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    CHECK(power.stats().failures==1 && recovery.pending());
    CHECK(recovery.runPending()==kIOReturnSuccess && power.phase()==A830PowerActive);
    const uint32_t entries=power.stats().entries;
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    CHECK(power.stats().entries==entries+1 && power.phase()==A830PowerSlumber);
}

static void testInputPrewakeAndBoost()
{
    constexpr uint64_t Ms=1000000ull;
    resetAll();
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=500;pc.touchPrewake=true;
    CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(1,2);
    A830DcvsConfig c;
    c.acd=true;c.initialLevel=1;c.initialBus=2;
    c.idleWindowMs=250;
    static const A830DcvsTable table={bins[2],uint8_t(counts[2]),kDdr,12};
    static const Sm8750TsensIo sensors={nullptr,tsens};
    temperature=450;
    CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
    CHECK(dcvs.start()==kIOReturnSuccess);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1 && power.phase()==A830PowerActive);

    // 1. Active GPU: sm8750_gpu_input_boost wakes thread and jumps to 734 MHz immediately, then drops on time at 300 ms.
    const uint32_t wakesBefore=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==wakesBefore+1);
    const uint64_t boostStart=gEnv.now;
    uint64_t next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000);
    gEnv.now=boostStart+299*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && next==boostStart+300*Ms);
    gEnv.now=boostStart+300*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1);

    // 2. Quiet past idleMs: enters full slumber; slumber must not schedule 16 ms touch polling.
    gEnv.now+=600*Ms;
    dcvs.serviceTick(gEnv.now);
    gEnv.now+=600*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerSlumber);
    CHECK(next>=gEnv.now+500*Ms);

    // 3. Input while asleep: sm8750_gpu_input_boost wakes DCVS and pre-wakes GPU at 734 MHz before any Metal submit.
    uint32_t misses;
    uint64_t quiet,times;
    bool reachable;
    erhai_gpu_set_policy(2);
    erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
    const auto adaptiveWakes=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==adaptiveWakes);
    gEnv.now+=Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerSlumber);
    erhai_gpu_set_policy(0);
    erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
    const uint32_t wakesSlumber=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==wakesSlumber+1);
    gEnv.now+=1*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerActive && dcvs.khz(dcvs.level())==734000);

    // 4. Thermal/external ceiling still dominates touch boost.
    adreno830_dcvs_set_ceiling(525000);
    gEnv.now+=1*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==525000);
    adreno830_dcvs_set_ceiling(0);
    erhai_gpu_activity();
    erhai_gpu_set_policy(2);
    erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
    dcvs.noteSubmit();
    dcvs.noteSubmit();
    dcvs.noteFrame(gEnv.now,gEnv.now+Ms,gEnv.now+2*Ms,3*Ms);
    CHECK(erhai_gpu_activity()==((1ULL<<32)|2ULL));
    CHECK(!erhai_gpu_activity());
    erhai_gpu_set_policy(0);
    erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
}

static void testDeadlineProbe()
{
    constexpr uint64_t Ms=1000000ull;
    for(unsigned policy=0;policy<=4;++policy) {
        GovernedDesk g;
        uint32_t misses;
        uint64_t quiet,times;
        bool reachable;
        erhai_gpu_set_policy(policy);
        erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
        erhai_gpu_activity();
        const auto wakes=gEnv.wakes;
        gQueues.lowSent=1;
        g.dcvs.noteSubmit();
        CHECK(gEnv.wakes==wakes);
        CHECK(erhai_gpu_activity()==(policy>=2?1ULL:0ULL));
        gQueues.highSent=1;
        g.dcvs.noteSubmit();
        g.dcvs.noteSubmit();
        CHECK(gEnv.wakes==wakes+(policy>=3?1u:0u));
        CHECK(gOps.count("queues")==(policy>=3?2u:0u)); // Low, first High, no second scan while armed.
        CHECK(erhai_gpu_activity()==(policy>=2?2ULL:0ULL));

        // A late frame spanning a clock vote needs the clock history.
        const auto since=gEnv.now;
        const auto initial=g.dcvs.level();
        gEnv.now+=4*Ms;
        g.dcvs.requestBoost(734000,20);
        g.dcvs.serviceTick(gEnv.now);
        CHECK(g.dcvs.level()!=initial);
        gEnv.now+=6*Ms;
        g.dcvs.noteFrame(since,gEnv.now,since+8*Ms,8*Ms);
        erhai_gpu_set_policy(0);
        erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
        CHECK(misses==(policy>=3?1u:0u));
        erhai_gpu_activity();
    }

    A830ClockHistory history;
    history.record(0,160000);
    history.record(4*Ms,342000);
    history.record(8*Ms,734000);
    CHECK(history.average(2*Ms,6*Ms)==251000);
    CHECK(history.average(0,10*Ms)==347600);
    CHECK(history.average(4*Ms,8*Ms)==342000);
    CHECK(!history.average(8*Ms,8*Ms));
    for(unsigned i=1;i<=16;++i)history.record((8+i)*Ms,525000);
    CHECK(!history.average(0,25*Ms));
    CHECK(history.average(10*Ms,25*Ms)==525000);

    // Switching alone is not work on either ring. Low completions cannot
    // reset a stalled desktop deadline, even when High wraps through zero.
    A830QueueProgress queues{12,12,3,5};
    CHECK(!queues.desktop() && queues.compute());
    queues.lowDone=5;
    CHECK(!queues.desktop() && !queues.compute());
    queues={UINT32_MAX,1,6,9};
    A830Burst shifted;
    shifted.observe(Ms,10,12,8*Ms,0,false);
    CHECK(shifted.nextProbe(0,8*Ms)==5*Ms);
    shifted.observe(5*Ms,10,12,8*Ms,950,true);
    CHECK(shifted.boost);
    CHECK(shifted.nextProbe(5*Ms,8*Ms)==9*Ms);
    shifted.observe(6*Ms,11,12,8*Ms,950,false);
    CHECK(!shifted.boost && shifted.nextProbe(5*Ms,8*Ms)==10*Ms);

    A830Burst stalled;
    CHECK(queues.desktop());
    stalled.observe(0,queues.highDone,queues.highSent,8*Ms,950,true);
    ++queues.lowDone;
    stalled.observe(4*Ms,queues.highDone,queues.highSent,8*Ms,950,true);
    CHECK(stalled.boost);
    queues.highDone=1;
    CHECK(!queues.desktop() && queues.compute());

    A830Burst b;
    b.observe(0,4,5,8*Ms,1000,true);
    b.observe(4*Ms,4,5,8*Ms,1000,true);
    CHECK(!b.boost); // one job, still within the refresh
    b.observe(5*Ms,4,6,8*Ms,200,true);
    CHECK(!b.boost); // queued but not busy
    b.observe(6*Ms,4,6,8*Ms,950,true);
    CHECK(b.boost);
    b.observe(7*Ms,5,6,8*Ms,950,false);
    CHECK(!b.boost);
    b.observe(15*Ms,5,6,8*Ms,950,true);
    CHECK(b.boost);
    b.observe(16*Ms,6,6,8*Ms,950,false);
    CHECK(!b.pending && !b.boost);
}

static void testProbeRearm()
{
    constexpr uint64_t Ms=1000000ull;
    for(unsigned policy:{3u,4u}) {
        GovernedDesk g;
        uint32_t misses;
        uint64_t quiet,times;
        bool reachable;
        erhai_gpu_set_policy(policy);
        erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
        gQueues={UINT32_MAX,0,0,0};
        g.dcvs.noteSubmit();
        const auto next=g.dcvs.serviceTick(gEnv.now);
        CHECK(next==gEnv.now+8*Ms); // Half of the initial 16 ms window.
        const auto reads=gOps.count("queues"),wakes=gEnv.wakes;
        ++gQueues.highDone;
        ++gQueues.highSent;
        g.dcvs.noteSubmit();
        CHECK(gOps.count("queues")==reads && gEnv.wakes==wakes);

        bool submitted=false;
        const auto submitDuringScan=[&](const std::string &op) {
            if(op!="queues" || submitted)return;
            submitted=true;
            ++gQueues.highSent;
            g.dcvs.noteSubmit();
        };
        // An empty snapshot racing a new High submission must not lose the wake.
        ++gQueues.highDone;
        gOps.during=submitDuringScan;
        gEnv.now=next;
        const auto retry=g.dcvs.serviceTick(gEnv.now);
        gOps.during=nullptr;
        CHECK(submitted && gEnv.wakes==wakes+1 && retry<=gEnv.now+Ms);
        CHECK(gOps.count("queues")==reads+2);

        // After recovery two submitters may see the probe disarmed. Only one wins.
        gQueues={};
        g.recovery.report(A830FaultHfi,0);
        g.dcvs.serviceTick(gEnv.now);
        CHECK(g.recovery.stats().recoveries==1);
        const auto after=gEnv.wakes;
        submitted=false;
        gOps.during=submitDuringScan;
        ++gQueues.highSent;
        g.dcvs.noteSubmit();
        gOps.during=nullptr;
        CHECK(submitted && gEnv.wakes==after+1);

        // Idle wakes are independent even if the first submission already armed the probe.
        gQueues={};
        gEnv.now+=80*Ms;
        g.dcvs.serviceTick(gEnv.now);
        CHECK(g.dcvs.isIdle());
        const auto idleWakes=gEnv.wakes;
        ++gQueues.highSent;
        g.dcvs.noteSubmit();
        g.dcvs.noteSubmit();
        CHECK(gEnv.wakes==idleWakes+2);
        erhai_gpu_set_policy(0);
        erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
        erhai_gpu_activity();
    }
}

static void gpuPolicy(unsigned mode)
{
    uint32_t misses;
    uint64_t quiet,times;
    bool reachable;
    erhai_gpu_set_policy(mode);
    erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
}

static void testServiceWakes()
{
    // Like assert_wait_deadline, the channel accepts a wake only after registration.
    struct Channel {
        A830PowerEnv env=gPowerEnv;
        Adreno830ServiceEvent service;
        const void *registered=nullptr;
        std::function<void()> beforeRegister,afterCheck;
    } channel;
    auto &env=channel.env;
    env.context=&channel;
    env.wake=[](void *p) {
        auto &c=*static_cast<Channel *>(p);
        ++gEnv.wakes;
        c.service.wake(c.env);
    };
    env.wakeEvent=[](void *p,const void *event) {
        auto &c=*static_cast<Channel *>(p);
        if(c.registered==event)c.registered=nullptr;
    };
    env.waitEvent=[](void *p,const void *event,bool (*ready)(void *),void *arg,uint64_t deadline) {
        auto &c=*static_cast<Channel *>(p);
        if(c.beforeRegister)c.beforeRegister();
        c.registered=event;
        if(!ready(arg)) {
            if(c.afterCheck)c.afterCheck();
            if(c.registered)gEnv.now=deadline;
        }
        c.registered=nullptr;
    };
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830DcvsConfig config;
    config.acd=true;
    initBin2(power,recovery,dcvs,config,env);
    const uint64_t start=gEnv.now,period=1000000000ull/144;
    const auto normal=dcvs.serviceTick(start);
    gpuPolicy(3);
    channel.service.wait(env,normal);
    CHECK(gEnv.now==start);
    dcvs.noteFrame(start,start,start,period);
    channel.beforeRegister=[&] {++gQueues.highSent;dcvs.noteSubmit();};
    channel.service.wait(env,dcvs.serviceTick(start));
    CHECK(gQueues.highSent==1 && gEnv.now==start);
    channel.beforeRegister=nullptr;
    const auto probe=dcvs.serviceTick(start);
    CHECK(probe==start+period/2);

    for(unsigned off:{0u,2u}) {
        const auto before=gEnv.wakes;
        gpuPolicy(off);
        CHECK(gEnv.wakes==before+1);
        gpuPolicy(3);
        CHECK(gEnv.wakes==before+2);
        gpuPolicy(4);
        dcvs.noteInput();
        CHECK(gEnv.wakes==before+2);
        ++gQueues.highSent;
        dcvs.noteSubmit();
        CHECK(gEnv.wakes==before+3);
        channel.service.wait(env,probe);
        CHECK(gEnv.now==start);
    }

    // The old queue snapshot can re-arm after both transitions. Its deadline must not delay the fresh scan.
    gOps.during=[&](const std::string &op) {
        if(op=="queues") {gQueues={};gpuPolicy(0);gpuPolicy(3);}
    };
    const auto stale=dcvs.serviceTick(start);
    gOps.during=nullptr;
    channel.service.wait(env,stale);
    CHECK(gEnv.now==start && dcvs.serviceTick(start)==normal);

    channel.afterCheck=[] {adreno830_dcvs_set_ceiling(342000);};
    channel.service.wait(env,normal);
    channel.afterCheck=nullptr;
    dcvs.serviceTick(start);
    CHECK(gEnv.now==start && dcvs.khz(dcvs.ceiling())==342000);
    channel.beforeRegister=[&] {recovery.report(A830FaultHfi,0);};
    channel.service.wait(env,normal);
    channel.beforeRegister=nullptr;
    CHECK(gEnv.now==start && recovery.pending());
    const auto next=dcvs.serviceTick(start);
    CHECK(recovery.stats().recoveries==1 && power.phase()==A830PowerActive);
    channel.service.wait(env,next);
    CHECK(gEnv.now==next);
    adreno830_dcvs_set_ceiling(0);
    gpuPolicy(0);
    erhai_gpu_activity();
}

static void testAdaptiveScreenWake()
{
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830PowerConfig pc;
    pc.screenSlumber=A830SlumberCxKeep;
    initBin2(power,recovery,dcvs,{},gPowerEnv,pc);
    gpuPolicy(3);
    for(unsigned off:{1u,0u}) {
        const auto before=gEnv.wakes;
        pagani_screen_state=off;
        dcvs.noteInput();
        dcvs.serviceTick(gEnv.now);
        CHECK(gEnv.wakes==before+1 && power.screenOff()==bool(off));
    }
    gpuPolicy(0);
}

static void testQuietRelease()
{
    A830Governor frames;
    CHECK(!frames.frame(600000,600000,100,190,150,100));
    frames.window(200,600000,150,true);
    for (unsigned start=200;start<=300;start+=100) {
        frames.frame(600000,600000,start,start+10,start+100,100);
        frames.window(start+100,600000,150,true);
    }
    CHECK(frames.khz()==120000);
    CHECK(frames.frame(300000,600000,400,480,450,100));
    CHECK(!frames.frame(300000,600000,500,590,520,100));
    A830Governor compute;
    compute.window(0,600000,950,true,true);
    compute.window(1,600000,150,true,true);
    compute.window(2,600000,150,true,true);
    CHECK(compute.khz()==760000);
    compute.window(3,600000,150,true,true);
    CHECK(compute.khz()==120000);

    A830Governor stock, trial;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned busy = i ? 150 : 950;
        stock.window(i, 600000, busy);
        trial.window(i, 600000, busy, true);
        if (i < 2) CHECK(trial.khz() == 760000);
    }
    CHECK(stock.khz() == 1200000);
    CHECK(trial.khz() == 120000);
    trial.window(3, 600000, 950, true);
    CHECK(trial.khz() == 760000);
    trial.pause(true);
    stock.pause();
    CHECK(trial.khz() == A830Governor::ResumeKhz && stock.khz() == 2400000);
    trial.window(4, 525000, 900, true);
    CHECK(trial.khz() == 630000);
    trial.window(5, 630000, 1000, true);
    CHECK(trial.khz() == 1120000);
    unsigned cause=0;
    trial.khz(&cause);
    CHECK(cause == A830Governor::Sustained);
    trial.window(6, 840000, 1000, true);
    CHECK(trial.khz() >= 1100000);
    A830Governor easing;
    easing.window(0,600000,950,true);
    easing.window(1,600000,600,true);
    easing.window(2,600000,600,true);
    CHECK(easing.khz()==760000);
    uint32_t newestWork,newestFrame;
    easing.windowVotes(newestWork,newestFrame);
    CHECK(newestWork==480000 && !newestFrame && easing.khz()>newestWork);
    easing.window(3,600000,600,true);
    CHECK(easing.khz()==480000);
    easing.windowVotes(newestWork,newestFrame);
    CHECK(easing.khz()==newestWork && !newestFrame);
    easing.window(4,600000,900,true);
    CHECK(easing.khz()==720000);
    // Two on-time display windows can shed a burst. A recoverable miss
    // followed by an on-time frame in the same window must block release.
    for(unsigned miss=0;miss<2;++miss) {
        A830Governor display;
        display.window(0,900000,950,true);
        if(miss)display.frame(900000,1100000,10,105,100,100);
        display.frame(900000,1100000,120,160,210,100);
        display.window(220,900000,600,true);
        CHECK(display.windowRecoverable()==bool(miss));
        CHECK(display.windowVotes(newestWork,newestFrame)==bool(miss));
        display.frame(900000,1100000,230,270,320,100);
        display.window(330,900000,600,true);
        CHECK(display.khz()==(miss?1140000u:720000u));
    }
    // A later on-time frame must not erase a recoverable miss even if
    // the window clock has already risen above the original frame vote.
    for(unsigned scenario=0;scenario<3;++scenario) {
        A830Governor g;
        g.window(0,900000,950,true);
        const unsigned ran=scenario==2?600000:900000;
        const unsigned top=scenario==0?900000:1100000;
        const unsigned due=scenario==1?60:100;
        CHECK(g.frame(ran,top,10,105,due,100)==(scenario==2));
        g.frame(900000,top,120,160,210,100);
        g.window(220,900000,600,true);
        CHECK(g.windowVotes(newestWork,newestFrame) && newestFrame<900000);
        CHECK(g.windowRecoverable()==(scenario==2));
        g.frame(900000,top,230,270,320,100);
        g.window(330,900000,600,true);
        CHECK(!g.windowRecoverable());
        CHECK(g.khz()==(scenario==2?1140000u:720000u));
    }
    // A late streak can outlive the only miss a faster clock could fix.
    A830Governor streak;
    streak.window(0,900000,950,true);
    CHECK(streak.frame(600000,1100000,10,105,100,100));
    streak.window(110,900000,600,true);
    CHECK(streak.windowRecoverable());
    CHECK(!streak.frame(900000,900000,120,215,210,100));
    streak.window(220,900000,600,true);
    CHECK(!streak.windowRecoverable() && streak.khz()==1140000);
    streak.frame(900000,900000,230,270,320,100);
    streak.window(330,900000,600,true);
    CHECK(streak.khz()==720000);
    A830Governor staleFrame;
    staleFrame.frame(900000,1100000,10,105,110,100);
    staleFrame.window(115,900000,600,true);
    CHECK(staleFrame.khz()==940500);
    for(unsigned i=1;i<=2;++i) {
        staleFrame.frame(900000,1100000,i*100+20,i*100+60,i*100+110,100);
        staleFrame.window(i*100+115,900000,600,true);
    }
    CHECK(staleFrame.khz()==720000);
    A830Governor sustained;
    sustained.window(0,900000,1000,true);
    sustained.window(1,900000,1000,true);
    for(unsigned i=1;i<=2;++i) {
        sustained.frame(900000,1100000,i*100,i*100+40,i*100+90,100);
        sustained.window(i*100+95,900000,600,true);
    }
    CHECK(sustained.khz()==1600000);
    A830Governor burst;
    burst.window(0,900000,1000,true);
    burst.window(1,900000,1000,true);
    burst.window(2,900000,150,true);
    burst.window(3,900000,150,true);
    CHECK(burst.khz()==1600000);
    burst.window(4,900000,150,true);
    CHECK(burst.khz()==180000);
    A830Governor grid;
    grid.frame(525000,1100000,10,20,90,100);
    grid.window(100,525000,100,true);
    CHECK(!grid.frame(525000,1100000,200,230,210,100));
    grid.window(240,525000,100,true);
    // 10 ns is unreachable. A phase change to 100 ns would ask for
    // more than the existing 110 ns budget.
    CHECK(grid.khz() == 157499);
    A830Governor light;
    // First deadline impossible, but the next refresh yields a high request.
    CHECK(!light.frame(300000, 1100000, 100, 300, 120, 100));
    light.window(310, 300000, 150, true);
    CHECK(light.khz() == 330000);
    CHECK(light.frame(300000, 1100000, 320, 400, 360, 100));
    // The unreachable 825 MHz vote must not inherit the 660 MHz vote's
    // urgency, even with an on-time third frame resetting the late streak.
    CHECK(!light.frame(300000, 1100000, 410, 710, 430, 100));
    CHECK(!light.frame(300000, 1100000, 720, 730, 790, 100));
    light.window(800, 300000, 150, true);
    CHECK(light.khz() == 660000);
}

static void testJointWorkTargets()
{
    constexpr uint64_t base=1000000000ULL;
    for(bool adaptive:{false,true}) {
        A830Governor g;
        g.shown(base);
        g.shown(base-1); // An old completion on a different display.
        g.window(base+A830Governor::AloneNs,400000,450,adaptive);
        CHECK(g.khz()==240000);
        g.window(base+A830Governor::AloneNs+1,400000,450,adaptive);
        CHECK(g.khz()==400000);
        for(unsigned busy:{900u,900u,1000u}) {
            g.window(base+80000000,400000,busy,adaptive);
            CHECK(g.khz()==800000); // Work already gets the full gain without frames.
        }
        g.resetPolicy();
        g.shown(base+85000000);
        g.window(base+86000000,400000,900,adaptive);
        CHECK(g.khz()==(adaptive?480000u:800000u));
        g.window(base+87000000,400000,900,adaptive);
        CHECK(g.khz()==(adaptive?576000u:800000u));
        g.resetPolicy();
        g.window(base+88000000,400000,150,false);
        CHECK(g.khz()==80000);
    }
    // Mixed-clock frames still build cadence. One UI frame costs two
    // slow-frame credits. Relax the next sparse deadline exactly once.
    A830Governor video;
    video.window(1,300000,400,true);
    for(unsigned i=1;i<=11;++i)CHECK(!video.frame(0,1100000,i*200,i*200+80,i*200+40,100));
    CHECK(video.frame(300000,1100000,2300,2380,2340,100));
    CHECK(!video.frame(300000,1100000,2500,2580,2540,100));
    video.window(2600,300000,950,true);
    CHECK(video.frame(300000,1100000,2700,2780,2740,100));
}

static void testRecoveryClockHistory()
{
    constexpr uint64_t Ms=1000000;
    for(unsigned profile:{0u,2u,3u}) {
        GovernedDesk g;
        gpuPolicy(profile);
        gHw.busyTicks=uint64_t(A830_XO_HZ)/100;
        g.dcvs.serviceTick(gEnv.now);
        gEnv.now+=20*Ms;
        g.power.lock();
        CHECK(g.power.beginRecovery()==kIOReturnSuccess);
        // Even recovery at the same clock ends the previous history interval.
        gHw.busyTicks=0;
        g.power.endRecovery(true,g.power.votedLevel(),g.power.votedBus());
        g.power.unlock();
        const uint64_t start=gEnv.now;
        CHECK(g.power.activeSince()==start);
        uint32_t misses;
        uint64_t quiet,times;
        bool reachable;
        gEnv.now+=2*Ms;
        g.dcvs.noteFrame(start,gEnv.now,start+Ms,Ms);
        erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
        CHECK(!misses); // no reliable frequency until service sees the restart
        g.dcvs.serviceTick(gEnv.now);
        CHECK(!g.dcvs.stats().windows && !g.dcvs.stats().busyNs);
        gEnv.now+=2*Ms;
        g.dcvs.noteFrame(start+2*Ms,gEnv.now,start+3*Ms,Ms);
        erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
        CHECK(misses==unsigned(profile!=0) && !times);
        // A 1 ms busy interval in the next 16 ms window counts exactly once.
        gHw.busyTicks=uint64_t(A830_XO_HZ)/1000;
        gEnv.now+=14*Ms;
        g.dcvs.serviceTick(gEnv.now);
        CHECK(g.dcvs.stats().windows==1 && g.dcvs.stats().busyNs==Ms);
        gpuPolicy(0);
    }
}

static void testFeedbackDoesNotChangePolicy()
{
    GovernedDesk g;
    gpuPolicy(3);
    erhai_gpu_activity();
    const auto before=gEnv.wakes;
    uint32_t misses;
    uint64_t quiet,times;
    bool reachable;
    erhai_gpu_feedback(&misses,&quiet,&reachable,&times);
    g.dcvs.noteFrame(1,2,0,0);
    g.dcvs.noteInput();
    CHECK(!erhai_gpu_activity() && gEnv.wakes==before);
    g.dcvs.noteSubmit();
    CHECK(erhai_gpu_activity()==1);
    gpuPolicy(0);
}

int main()
{
    testJointWorkTargets();
    testFeedbackDoesNotChangePolicy();
    testRecoveryClockHistory();
    testDeadlineProbe();
    testProbeRearm();
    testServiceWakes();
    testAdaptiveScreenWake();
    testQuietRelease();
    testOppMaxPublication();
    testFullTableAndAcd();
    testVoteFailures();
    testSuspendFailures();
    testSlumberAfterFailure();
    testThermalVoteRounding();
    testWaitedWork();
    testDisplayedFrames();
    testIdleAndResume();
    testIdleRace();
    testOutOfOrderSubmit();
    testInputPrewakeAndBoost();
    std::printf("PASS: six fused tables to their tops (1100 MHz on bin 2), 342 MHz without ACD, no thermal decision of the DCVS's own, "
                "refused and unanswered votes, suspend failures, slumber after a failure, displayed frames, idle and resume, "
                "input pre-wake and boost\n");
}
