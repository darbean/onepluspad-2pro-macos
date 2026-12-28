/* SPDX-License-Identifier: MIT */
#ifndef A830_GOVERNOR_H
#define A830_GOVERNOR_H
#include <stdint.h>

/* The lowest GPU clock that keeps up, in kHz. Two things ask for one:
 *   the work: a window of time in which the GPU was busy for a share of it needs the clock that makes the share BusyTarget;
 *   the display: a frame worked on from since to done needs the clock that makes it for the first refresh any clock makes. A load whose
 *     frames take 9 ms shows at 60 Hz with the GPU 60 % busy, so the first rule alone leaves it there.
 * A video's frames come at every other refresh and leave the GPU idle for longer than one: no clock shows more of them, so each may take a
 * whole refresh, whenever it began.
 * Neither depends on the clock it was measured at: raising the clock does not raise what is asked for. What was asked in the last Windows
 * windows holds. Times are ns. */
class A830Governor {
public:
    enum : uint32_t {
        BusyTarget=750,                                /* permille: above it fewer seconds of a 120 Hz load reach 115 fps */
        BusySlow=450,                                  /* of the slow frames': below half, where the same work fits in one refresh */
        BusyFull=900,                                  /* the window says nothing about how much more there is */
        FrameMargin=1100,
        Windows=6,                                     /* outlasts the pause that counts as idle: what a load asked for is there when it resumes */
        LateFrames=8,                                  /* in a row, for all the clock did */
        SlowFrames=8,                                  /* in a row, two refreshes apart or more */
        ResumeKhz=700000,                              /* the desktop's full frame, 4 million cycles, inside a 120 Hz refresh */
    };
    static constexpr uint64_t GiveUpNs=1000000000;

    // GPU kHz votes fit in 31 bits. Keep a miss even if a later frame is on time.
    static constexpr uint64_t Miss=1ULL<<63;

    /* A window closed. */
    void window(uint64_t now,uint32_t khz,uint32_t busy_permille,bool adaptive=false,bool computePending=false)
    {
        resuming_=false;
        __atomic_store_n(&light_,adaptive && busy_permille<BusySlow,__ATOMIC_RELEASE);
        const uint64_t votes=__atomic_exchange_n(&frame_,0ULL,__ATOMIC_ACQ_REL);
        uint32_t frame=uint32_t(votes);
        if(__atomic_load_n(&late_,__ATOMIC_ACQUIRE)>=LateFrames) {
            deaf_until_=now+GiveUpNs;
            __atomic_store_n(&late_,0u,__ATOMIC_RELEASE);
            for(Ask &ask:asks_)ask.frame=0;
        }
        __atomic_store_n(&deaf_,now<deaf_until_,__ATOMIC_RELEASE);
        const bool slow=busy_permille<500 && __atomic_load_n(&slow_,__ATOMIC_ACQUIRE)>=SlowFrames;
        __atomic_store_n(&unhurried_,slow,__ATOMIC_RELEASE);
        const uint32_t target=slow?BusySlow:BusyTarget;
        // Under light load, a long queue interval alone is weak evidence.
        // Preserve the full vote for a deadline the GPU could have met.
        const uint32_t reachable=uint32_t((votes&~Miss)>>32);
        if(adaptive && busy_permille<BusySlow && khz) {
            const uint32_t margin=uint32_t(uint64_t(khz)*FrameMargin/1000);
            if(frame>margin)frame=reachable>margin?reachable:margin;
        }
        // Extend quiet release to two display windows with the
        // same headroom as compute release. Frame votes include FrameMargin.
        // Sustained work always needs three windows of headroom.
        missed_=votes&Miss;
        // Only a miss recoverable at the allowed ceiling can veto release.
        // The late streak spans windows and still controls deadline deferral.
        recoverable_=reachable!=0;
        const bool spare=adaptive && khz && !recoverable_ && frame<=khz;
        const bool quiet=spare && busy_permille<BusySlow;
        const bool display=spare && busy_permille<650 && frame;
        if(spare && busy_permille<650) {
            if(headroom_<3)++headroom_;
            const bool lightPair=quiet && previousQuiet_;
            const bool pacedPair=display && previousDisplay_;
            const unsigned slot=next_%Windows;
            for(unsigned i=0;i<Windows;++i) {
                if(i==(slot+Windows-1)%Windows)continue;
                Ask &old=asks_[i];
                if(lightPair || pacedPair)old.frame=0;
                // A paced desktop cannot retire compute votes on the other ring.
                if(((lightPair || pacedPair) && !computePending && !old.sustained) ||
                   (headroom_==3 && i!=(slot+Windows-2)%Windows))old.work=0;
            }
        } else headroom_=0;
        previousQuiet_=quiet;
        previousDisplay_=display;
        const bool full=adaptive && busy_permille>=BusyFull;
        // Two saturated windows: project the next proportional step now.
        uint32_t work=uint32_t(uint64_t(khz)*busy_permille/target);
        if(!adaptive && busy_permille>=BusyFull)work=khz*2;
        if(full && full_)work=uint32_t(uint64_t(work)*busy_permille/target);
        asks_[next_++%Windows]={work,frame,full && full_};
        full_=full;
    }
    /* A frame the display wanted by due, or else a period later. From one thread at a time, any. */
    bool frame(uint32_t khz,uint32_t top_khz,uint64_t since,uint64_t done,uint64_t due,uint64_t period,bool sparse=false)
    {
        if(done<=since || !period || !top_khz)return false;
        const uint64_t originalDue=due;
        const bool prior=last_ && since>last_;
        const bool apart=since-last_>=period*3/2;
        last_=since;
        const uint32_t slow=apart?__atomic_load_n(&slow_,__ATOMIC_ACQUIRE)+1:0;
        __atomic_store_n(&slow_,slow<SlowFrames?slow:uint32_t(SlowFrames),__ATOMIC_RELEASE);
        const bool paced=sparse && prior && apart && __atomic_load_n(&light_,__ATOMIC_ACQUIRE);
        if(slow>=SlowFrames && __atomic_load_n(&unhurried_,__ATOMIC_ACQUIRE) && due<since+period)due=since+period;
        const uint64_t cycles=khz*(done-since),soonest=since+cycles/top_khz+1;
        uint64_t by=__atomic_load_n(&deaf_,__ATOMIC_ACQUIRE)?due+period:due;
        if(by<soonest)by+=(soonest-by+period-1)/period*period;
        // Round on the original vsync grid first. Moving its origin can
        // otherwise pull an already deferred deadline forward.
        if(paced && by<since+period)by=due=since+period;
        const uint32_t late=__atomic_load_n(&late_,__ATOMIC_ACQUIRE);
        __atomic_store_n(&late_,done<=due?0:late || by==due?late+1:0,__ATOMIC_RELEASE);
        uint64_t ask=cycles/(by-since)*FrameMargin/1000;
        if(ask>top_khz)ask=top_khz;
        const bool reachable=done>originalDue && khz<top_khz && soonest<=originalDue && by==originalDue;
        // Publish both maxima together. If window() closes concurrently,
        // recompute against the empty window rather than reviving old votes.
        uint64_t old=__atomic_load_n(&frame_,__ATOMIC_RELAXED);
        for(;;) {
            const uint64_t all=ask>uint32_t(old)?ask:uint32_t(old);
            const uint64_t priorUrgent=(old&~Miss)>>32;
            const uint64_t urgent=reachable && ask>priorUrgent?ask:priorUrgent;
            const uint64_t next=(urgent<<32)|all|(old&Miss)|(done>originalDue?Miss:0);
            if(next==old || __atomic_compare_exchange_n(&frame_,&old,next,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))break;
        }
        return reachable;
    }
    /* The GPU went idle: the next work starts at twice what the last asked for, until a window has measured it (Linux msm_devfreq_active).
     * An animation opens with its heaviest frame, so never below ResumeKhz. */
    void pause(bool adaptive=false)
    {
        resuming_=true;
        previousQuiet_=previousDisplay_=full_=false;
        headroom_=0;
        __atomic_store_n(&light_,false,__ATOMIC_RELEASE);
        // Keep the first-frame floor, without replaying the previous workload.
        if(adaptive) {
            for(Ask &ask:asks_)ask={};
            __atomic_store_n(&frame_,0ULL,__ATOMIC_RELEASE);
        }
    }
    // Called by the DCVS writer immediately after window(). Keep raw votes
    // separate from the peak that survives across the history ring.
    bool windowRecoverable() const { return recoverable_; }
    bool windowVotes(uint32_t &work,uint32_t &frame) const
    {
        const Ask &last=asks_[(next_-1u)%Windows];
        work=last.work;
        frame=last.frame;
        return missed_;
    }
    enum Reason : unsigned { Floor, Work, Frame, Resume, Sustained, Touch, Explicit, Ceiling, Fixed, Backlog };
    uint32_t khz(unsigned *reason=nullptr) const
    {
        uint32_t most=0;
        unsigned why=Floor;
        for(const Ask &ask:asks_) {
            if(ask.work>most){most=ask.work;why=ask.sustained?Sustained:Work;}
            if(ask.frame>most){most=ask.frame;why=Frame;}
        }
        if(reason)*reason=resuming_?Resume:why;
        return !resuming_?most:most*2>ResumeKhz?most*2:ResumeKhz;
    }

private:
    bool full_=false,light_=false,missed_=false,recoverable_=false;
    struct Ask {uint32_t work,frame;bool sustained;} asks_[Windows]={};
    uint32_t next_=0,headroom_=0;
    bool resuming_=false, previousQuiet_=false,previousDisplay_=false;
    uint64_t frame_=0;                                 /* low: all frames, high: reachable missed deadlines */
    uint32_t late_=0;                                  /* frames in a row that a higher clock was to bring in time and that were late */
    uint64_t last_=0;                                  /* when the last frame began */
    uint32_t slow_=0;                                  /* frames in a row far apart, up to SlowFrames */
    bool unhurried_=false;                             /* they are, and the GPU idles for more than a refresh between them */
    bool deaf_=false;                                  /* it did not: they get a refresh more for now */
    uint64_t deaf_until_=0;
};
// One writer (DCVS), one bounded snapshot on the display path. Never spin
// in the frame callback if it interrupted publication of a vote.
class A830ClockHistory {
    static constexpr unsigned Size=16;
    struct Step {uint64_t time;uint32_t khz;} steps_[Size]={};
    uint64_t sequence_=0;
public:
    void record(uint64_t time,uint32_t khz) {
        const uint64_t seq=__atomic_fetch_add(&sequence_,1ULL,__ATOMIC_ACQ_REL);
        Step &step=steps_[(seq/2)%Size];
        __atomic_store_n(&step.time,time,__ATOMIC_RELAXED);
        __atomic_store_n(&step.khz,khz,__ATOMIC_RELAXED);
        __atomic_store_n(&sequence_,seq+2,__ATOMIC_RELEASE);
    }
    uint32_t average(uint64_t since,uint64_t done) const {
        const uint64_t seq=__atomic_load_n(&sequence_,__ATOMIC_ACQUIRE);
        if((seq&1) || done<=since || done-since>A830Governor::GiveUpNs)return 0;
        uint64_t end=done,sum=0;
        for(unsigned i=0;i<Size && i<seq/2;++i) {
            const Step &step=steps_[(seq/2-1-i)%Size];
            const uint64_t t=__atomic_load_n(&step.time,__ATOMIC_RELAXED);
            if(t>=end)continue;
            const uint32_t clock=__atomic_load_n(&step.khz,__ATOMIC_RELAXED);
            if(!clock)return 0;
            const uint64_t begin=t>since?t:since;
            sum+=(end-begin)*clock;
            end=begin;
            if(end==since)break;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return end==since && seq==__atomic_load_n(&sequence_,__ATOMIC_RELAXED)?uint32_t(sum/(done-since)):0;
    }
};

// Check a pending fence halfway through the refresh budget. A short
// submission or a stalled but non-busy GPU alone cannot request a floor.
// Desktop completions wrap. The second pair represents all runnable application jobs.
// A switch keeps power on but is not a queued frame.
struct A830QueueProgress {
    uint32_t highDone=0,highSent=0,lowDone=0,lowSent=0;
    bool desktop() const {return int32_t(highSent-highDone)>0;}
    bool compute() const {return int32_t(lowSent-lowDone)>0;}
};

struct A830Burst {
    uint64_t since=0;
    uint32_t retired=0;
    bool pending=false,boost=false;
    // Tie the first two samples to High progress, even when the last
    // ordinary sample was out of phase with the display.
    uint64_t nextProbe(uint64_t last,uint64_t period) const {
        if(last<since+period/2)return since+period/2;
        if(last<since+period)return since+period;
        return last+period/2;
    }
    void observe(uint64_t now,uint32_t done,uint32_t sent,uint64_t period,uint32_t busy,bool sampled) {
        if(done==sent){*this={};return;}
        if(!pending || retired!=done) {
            since=now;retired=done;pending=true;boost=false;
        }
        if(sampled)boost=busy>=A830Governor::BusyTarget && now>=since &&
            now-since>=period/2 && (sent-done>1 || now-since>=period);
    }
};
#endif
