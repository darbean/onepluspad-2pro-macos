// SPDX-License-Identifier: BSD-2-Clause-Patent
// What is encoded for one command buffer, of Metal 3 or of Metal 4: the commands, what they need and wait for, and why they cannot run.
#pragma once
#import "Barriers.h"
#import "Upkeep.h"

#import "FrameTrace.h"

#include <memory>
#include <os/lock.h>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoEvent, AdrenoFence, AdrenoResidencySet;

struct FrameStage {
    const char *kind;
    adreno::RenderDecision choice = {};
    VkRect2D scissor = {}, area = {};
    uint32_t draws = 0, fetches = 0, blends = 0, samples = 0, layers = 0;
    uint32_t loads = 0, stores = 0, resolves = 0, temporary = 0;
    uint64_t copies = 0, bytes = 0;
    ScissorCoverage coverage;
    FragmentSources sources;
    uint64_t loadFrom = 0, fragmentFrom = 0;
    bool historyShort = false;
    std::vector<DrawItem> items;
    std::unordered_map<uint32_t, adreno::FragmentStats> fragments;
};

// The commands between two events: a submission waits before it starts and signals once it is done.
struct Segment {
    VkCommandBuffer _Nullable commands;
    std::vector<adreno::EventPoint> waits, signals;
};

class Recording {
public:
    explicit Recording(AdrenoDevice *device);

    VkCommandBuffer commands();                        // to record in, outside any render pass
    void recordBarrier() { record(commands(), hazards.take()); }        // in front of the current scope

    // These may be called on any thread. The first thing that could not be encoded is the failure, and none of the work runs.
    void fail(NSString *reason);
    void failWithoutMemoryFor(NSString *what);
    void failWith(NSError *error);
    void refuse(SEL method) { fail(NSStringFromSelector(method)); }
    NSError *_Nullable failure() const { return _failure; }
    void use(AdrenoResidencySet *set);

    void waitForEvent(AdrenoEvent *event, uint64_t value);
    void waitBeforeAll(AdrenoEvent *event, uint64_t value);
    void signalEvent(AdrenoEvent *event, uint64_t value);
    void updateFence(AdrenoFence *fence, Units after);
    void waitForFence(AdrenoFence *fence, Units before);

    void close();                                      // before it is submitted
    const std::vector<Segment> &segments() const { return _segments; }
    const std::vector<AdrenoResidencySet *> &residencySets() const { return _residencySets; }

    // Diagnostic state belongs to one recording, also inside a Metal 4 commit.
    bool traceFrame = false, traceStages = false, probeDraws = false;
    uint32_t drawSlots = 0;
    std::unique_ptr<FrameStores> frameStores;
    uint64_t passPixels = 0;
    uint32_t passes = 0, targetWidth = 0, targetHeight = 0;
    void submitted(uint64_t identity, uint64_t first, uint64_t value, uint64_t when, uint32_t index, uint32_t contributors);
    size_t stageOrdinal() const { return _stages.size(); }
    void incomplete() { _incomplete = true; }
    void beginStage(VkCommandBuffer commands);
    adreno::RenderDecision finishRendering(VkCommandBuffer commands, std::span<const DrawItem> items);
    void endStage(VkCommandBuffer commands, FrameStage stage);

    struct Times { uint64_t start, end; };             // as mach_absolute_time
    Times finish(bool ran);                            // once the GPU is done with it, and it with what it used

    AdrenoDevice *__unsafe_unretained const device;
    Hazards hazards;
    Upkeep upkeep;
    uint32_t conversions = 0;                          // each of which left another compute pipeline and other push constants behind

private:
    struct TimedStage { uint32_t pair; FrameStage info; };
    std::vector<TimedStage> _stages;
    adreno::RenderQueries _phases;
    VkQueryPool _stagePool = VK_NULL_HANDLE;
    static constexpr uint32_t queryCount = 4096;       // capacity of the previous sampled pass trace
    uint32_t _openStage = UINT32_MAX, _phaseArm = 0, _batchIndex = 0, _contributors = 0;
    uint64_t _identity = 0, _submitStart = 0, _firstJob = 0, _value = 0;
    bool _incomplete = false, _refused = false;
    void logStages(uint64_t identity);
    void logFrame(bool measured, Times times, Times ticks);

    std::vector<Segment> _segments;
    std::vector<std::pair<AdrenoFence *, Units>> _updatedFences;        // and the units that did
    std::vector<AdrenoResidencySet *> _residencySets;
    NSError *_Nullable _failure = nil;
    Slice _times = {};                                 // the GPU's, when it starts and when it is done
    os_unfair_lock _lock = OS_UNFAIR_LOCK_INIT;
};

NSError *commandBufferError(MTLCommandBufferError code, NSString *text);

NS_ASSUME_NONNULL_END
