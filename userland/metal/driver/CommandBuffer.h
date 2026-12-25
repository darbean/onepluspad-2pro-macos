// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Barriers.h"
#import "Queue.h"
#import "Upkeep.h"

#include <memory>
#include <pthread.h>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoFence, AdrenoResidencySet;

// The commands between two events: a submission waits before it starts and signals once it is done.
struct Segment {
    VkCommandBuffer _Nullable commands;
    uint32_t timing = UINT32_MAX;
    std::vector<adreno::EventPoint> waits, signals;
};

// Diagnostic prefix only. View handles stay local to the command buffer.
struct EncodedPasses {
    static constexpr unsigned Limit = 120; // 20 chunks cover the observed 115-pass launch.
    struct Entry {
        VkImageView firstColor;
        uint32_t width, height, layers;
        VkRect2D rect;
        unsigned active, surfaces, loads, stores, clears, resolves;
    } entries[Limit];
    unsigned count = 0;
    void report(uint64_t idNumber, uint64_t start, uint64_t end) const;
};

// Logical texels encoded by this command buffer, independent of compression.
struct EncodedArea {
    bool enabled;
    uint64_t passes, targets, rendered, loads, stores, clears, resolves, blits;
    void copy(VkExtent3D size, uint32_t layers) {
        blits += uint64_t(size.width) * size.height * size.depth * layers;
    }
};

@interface AdrenoCommandBuffer : _MTLCommandBuffer <MTLCommandBufferSPI> {
@public
    AdrenoDevice *__unsafe_unretained _device;
    Hazards _hazards;
    EncodedArea _encodedArea;
    std::unique_ptr<EncodedPasses> _encodedPasses;
    Upkeep _upkeep;
    std::vector<Segment> _segments;
    std::vector<std::pair<AdrenoFence *, Units>> _updatedFences;            // and the units that did
    std::vector<AdrenoResidencySet *> _residencySets;
    NSError *_Nullable _failure;                       // the first thing that could not be encoded; none of the work runs
    uint64_t _value;                                   // of the queue, once this is done; zero until it is submitted
    pthread_t _Nullable _waiter;                       // who commits this and does not go on before it is scheduled
}
- (instancetype)initWithQueue:(AdrenoQueue *)queue device:(AdrenoDevice *)device retainedReferences:(BOOL)retained;

- (VkCommandBuffer)commands;                           // to record in, outside any render pass
- (void)fail:(NSString *)reason;                       // may be called on any thread
- (void)failWithoutMemoryFor:(NSString *)what;         // the same
- (void)failWith:(NSError *)error;                     // the same

- (void)updateFence:(AdrenoFence *)fence after:(Units)units;
- (void)waitForFence:(AdrenoFence *)fence before:(Units)units;

- (void)close;                                         // before it is submitted
// Whether its scheduled handlers may run on this thread: a client's may want a lock that whoever commits holds.
- (bool)mayHandleHere;
- (void)finishWithError:(nullable NSError *)error;     // once the GPU is done with it
@end

NSError *commandBufferError(MTLCommandBufferError code, NSString *text);

NS_ASSUME_NONNULL_END
