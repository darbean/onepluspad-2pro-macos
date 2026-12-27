// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Barriers.h"
#import "FrameTrace.h"
#import "Queue.h"
#import "Upkeep.h"

#include <memory>
#include <pthread.h>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoFence, AdrenoResidencySet;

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
};

// The commands between two events: a submission waits before it starts and signals once it is done.
struct Segment {
    VkCommandBuffer _Nullable commands;
    std::vector<adreno::EventPoint> waits, signals;
};

@interface AdrenoCommandBuffer : _MTLCommandBuffer <MTLCommandBufferSPI> {
@public
    AdrenoDevice *__unsafe_unretained _device;
    Hazards _hazards;
    Upkeep _upkeep;
    std::vector<Segment> _segments;
    std::vector<std::pair<AdrenoFence *, Units>> _updatedFences;            // and the units that did
    std::vector<AdrenoResidencySet *> _residencySets;
    NSError *_Nullable _failure;                       // the first thing that could not be encoded; none of the work runs
    uint64_t _value;                                   // of the queue, once this is done; zero until it is submitted
    bool _traceFrame, _traceStages;
    uint32_t _drawSlots;
    bool _probeDraws;
    std::unique_ptr<FrameStores> _frameStores;
    uint64_t _passPixels, _submitStart, _firstJob;
    uint32_t _passes, _targetWidth, _targetHeight, _contributors, _batchIndex;
    pthread_t _Nullable _waiter;                       // who commits this and does not go on before it is scheduled
}
- (instancetype)initWithQueue:(AdrenoQueue *)queue device:(AdrenoDevice *)device retainedReferences:(BOOL)retained;

- (VkCommandBuffer)commands;                           // to record in, outside any render pass
- (void)fail:(NSString *)reason;                       // may be called on any thread
- (void)failWithoutMemoryFor:(NSString *)what;         // the same
- (void)failWith:(NSError *)error;                     // the same

- (void)updateFence:(AdrenoFence *)fence after:(Units)units;
- (void)waitForFence:(AdrenoFence *)fence before:(Units)units;

- (size_t)stageOrdinal;
- (void)beginStage:(VkCommandBuffer)commands;
- (adreno::RenderDecision)finishRendering:(VkCommandBuffer)commands;
- (void)endStage:(VkCommandBuffer)commands info:(const FrameStage &)stage;
- (void)close;                                         // before it is submitted
// Whether its scheduled handlers may run on this thread: a client's may want a lock that whoever commits holds.
- (bool)mayHandleHere;
- (void)finishWithError:(nullable NSError *)error queue:(const adreno::Queue *)queue;     // once the GPU is done with it
@end

NSError *commandBufferError(MTLCommandBufferError code, NSString *text);

NS_ASSUME_NONNULL_END
