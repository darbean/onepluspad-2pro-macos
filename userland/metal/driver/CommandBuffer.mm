// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CommandBuffer.h"
#import "BlitEncoder.h"
#import "ComputeEncoder.h"
#import "Events.h"
#import "ParallelRenderEncoder.h"
#import "RenderEncoder.h"
#import "ResidencySet.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <stdio.h>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>

// Diagnostic launches only. Redirect stderr to a regular file. A process
// can load the bundle without ever submitting a timed command buffer.
static int areaSink() {
    // Pin the checked file for this process even if the client redirects stderr later.
    static const int sink = [] {
        const char *value = std::getenv("TURNIP_METAL_AREA_STDERR");
        if (!value || value[0] != '1' || value[1]) return -1;
        int fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
        if (fd < 0) return -1;
        struct stat info;
        if (fstat(fd, &info) || !S_ISREG(info.st_mode)) {
            close(fd);
            return -1;
        }
        dprintf(fd, "EncodedArea pid %d enabled\n", getpid());
        return fd;
    }();
    return sink;
}

static os_log_t segmentLog() {
    static os_log_t log = os_log_create("org.erhai.TurnipMetal", "EncodedSegment");
    return log;
}

static os_log_t passLog() {
    static os_log_t log = os_log_create("org.erhai.TurnipMetal", "EncodedPass");
    return log;
}

// Six rows fit in a debug message even with ten-digit dimensions.
// tools/metal-passes.py checks the prefix against the uncapped count.
void EncodedPasses::report(uint64_t idNumber, uint64_t start, uint64_t end) const {
    if (!count) return;
    const unsigned limit = std::min(count, Limit);
    for (unsigned i = 0; i < limit;) {
        char rows[768];
        const unsigned base = i;
        size_t used = 0;
        for (; i < limit && i < base + 6; ++i) {
            const auto &p = entries[i];
            unsigned first = 0;
            if (p.firstColor) {
                while (entries[first].firstColor != p.firstColor) ++first;
                ++first; // One-based first occurrence; zero means no color.
            }
            const int n = snprintf(rows + used, sizeof rows - used,
                                   " %u,%u,%u,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                                   p.width, p.height, p.layers, p.rect.offset.x, p.rect.offset.y,
                                   p.rect.extent.width, p.rect.extent.height, first, p.active, p.surfaces,
                                   p.loads, p.stores, p.clears, p.resolves);
            if (n < 0 || size_t(n) >= sizeof rows - used) return;
            used += size_t(n);
        }
        os_log_debug(passLog(), "v2 %{public}llu %{public}llu %{public}llu %{public}u %{public}u%{public}s",
                     idNumber, start, end, count, base, rows);
    }
}

static os_log_t areaLog() {
    static os_log_t log = os_log_create("org.erhai.TurnipMetal", "EncodedArea");
    return log;
}

namespace {

// Two GPU timestamps for each command buffer in flight.
class Timestamps {
public:
    static constexpr uint32_t none = UINT32_MAX;

    uint32_t take(adreno::Device *gpu) {
        os_unfair_lock_lock(&_lock);
        if (!_pool) {
            const VkQueryPoolCreateInfo info = {
                .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_TIMESTAMP,
                .queryCount = 2 * pairs,
            };
            if (vkCreateQueryPool(gpu->handle, &info, nullptr, &_pool) == VK_SUCCESS)
                for (uint32_t i = 0; i < pairs; i++) _free.push_back(2 * i);
        }
        const uint32_t pair = _free.empty() ? none : _free.back();
        if (pair != none) _free.pop_back();
        os_unfair_lock_unlock(&_lock);
        return pair;
    }
    void give(uint32_t pair) {
        os_unfair_lock_lock(&_lock);
        _free.push_back(pair);
        os_unfair_lock_unlock(&_lock);
    }
    VkQueryPool pool() const { return _pool; }

private:
    static constexpr uint32_t pairs = 2048;
    os_unfair_lock _lock = OS_UNFAIR_LOCK_INIT;
    VkQueryPool _pool = VK_NULL_HANDLE;
    std::vector<uint32_t> _free;
};
Timestamps &timestamps() {
    static auto *all = new Timestamps;
    return *all;
}

// Never consume a client's normal timing slots for diagnostics.
Timestamps &segmentTimes() {
    static auto *all = new Timestamps;
    return *all;
}

void releaseSegmentTimes(const std::vector<Segment> &segments) {
    for (const auto &part : segments)
        if (part.timing != Timestamps::none) segmentTimes().give(part.timing);
}

// A pair on a segment brackets the gap before it. Use the existing
// command-buffer endpoints for the first and last commands.
void reportSegments(adreno::Device *gpu, const std::vector<Segment> &segments, uint64_t serial,
                    uint64_t start, uint64_t end, bool timed) {
    uint64_t resume = start;
    bool available = timed;
    for (size_t i = 0; i < segments.size(); ++i) {
        const auto &part = segments[i];
        uint64_t begin = 0, finish = 0;
        unsigned status = 0; // 0 event-only, 1 timed, 2 unavailable
        if (part.commands) {
            begin = resume;
            const bool known = available;
            size_t next = i + 1;
            while (next < segments.size() && !segments[next].commands) ++next;
            if (next == segments.size()) {
                finish = end;
                available = timed;
            } else {
                uint64_t ticks[2];
                const uint32_t pair = segments[next].timing;
                available = pair != Timestamps::none &&
                    vkGetQueryPoolResults(gpu->handle, segmentTimes().pool(), pair, 2, sizeof ticks, ticks,
                                          sizeof ticks[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
                if (available) {
                    finish = adreno::hostTime(gpu, ticks[0]);
                    resume = adreno::hostTime(gpu, ticks[1]);
                }
            }
            status = known && available && finish >= begin ? 1 : 2;
            if (status == 2) begin = finish = 0;
        }
        os_log_debug(segmentLog(), "v1 %{public}llu %{public}zu %{public}zu %{public}zu %{public}zu "
                     "%{public}u %{public}llu %{public}llu", serial, i, segments.size(),
                     part.waits.size(), part.signals.size(), status, begin, finish);
    }
}

}  // namespace

NSError *commandBufferError(MTLCommandBufferError code, NSString *text) {
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: text}];
}

@implementation AdrenoCommandBuffer {
    uint32_t _times;                                   // the first of its two queries
    bool _traceSegments;
    bool _clientHandles;                               // it has scheduled handlers of the client's
}

- (instancetype)initWithQueue:(AdrenoQueue *)queue device:(AdrenoDevice *)device retainedReferences:(BOOL)retained {
    if (!(self = [super initWithQueue:queue retainedReferences:retained])) return nil;
    _device = device;
    _upkeep.begin(device);
    _traceSegments = os_log_type_enabled(segmentLog(), OS_LOG_TYPE_DEBUG);
    if (os_log_type_enabled(passLog(), OS_LOG_TYPE_DEBUG))
        _encodedPasses.reset(new (std::nothrow) EncodedPasses{});
    _encodedArea.enabled = areaSink() >= 0 || os_log_type_enabled(areaLog(), OS_LOG_TYPE_DEBUG);
    _times = Timestamps::none;
    return self;
}

- (void)dealloc {
    if (_traceSegments) releaseSegmentTimes(_segments);
    if (_times != Timestamps::none) timestamps().give(_times);
}

- (id<MTLDevice>)device { return _device; }

- (VkCommandBuffer)commands {
    if (_segments.empty() || !_segments.back().signals.empty()) _segments.emplace_back();
    VkCommandBuffer &commands = _segments.back().commands;
    if (commands) return commands;
    commands = adreno::begin(_device->_gpu, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    _upkeep.retain(commands);
    if (_times == Timestamps::none && (_times = timestamps().take(_device->_gpu)) != Timestamps::none) {
        vkCmdResetQueryPool(commands, timestamps().pool(), _times, 2);
        vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, timestamps().pool(), _times);
    }
    if (_traceSegments && commands && _segments.size() > 1) {
        // Earlier segments stay open until close(). Skip pure event segments.
        for (size_t i = _segments.size() - 1; i; --i) {
            VkCommandBuffer prior = _segments[i - 1].commands;
            if (!prior) continue;
            auto &times = segmentTimes();
            auto &pair = _segments.back().timing;
            pair = times.take(_device->_gpu);
            if (pair != Timestamps::none) {
                vkCmdResetQueryPool(prior, times.pool(), pair, 1);
                vkCmdWriteTimestamp2(prior, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, times.pool(), pair);
                vkCmdResetQueryPool(commands, times.pool(), pair + 1, 1);
                vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, times.pool(), pair + 1);
            }
            break;
        }
    }
    return commands;
}

- (void)failWith:(NSError *)error {
    logRefusal(error.localizedDescription);
    @synchronized(self) { _failure = _failure ?: error; }
}
- (void)fail:(NSString *)reason { [self failWith:commandBufferError(MTLCommandBufferErrorInvalidResource, reason)]; }
- (void)failWithoutMemoryFor:(NSString *)what {
    const bool lost = adreno::lost(_device->_gpu);     // which gives nobody memory
    [self failWith:commandBufferError(lost ? MTLCommandBufferErrorDeviceRemoved : MTLCommandBufferErrorOutOfMemory,
                                      [@"out of memory for " stringByAppendingString:what])];
}

- (void)refuse:(SEL)method { [self fail:NSStringFromSelector(method)]; }

// Nothing here is protected content's own, so what asks for its protection is drawn like the rest.
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)options {}

- (void)close {
    VkCommandBuffer last = VK_NULL_HANDLE;
    for (const Segment &segment : _segments)
        if (segment.commands) last = segment.commands;
    if (!last && _segments.empty()) _segments.emplace_back();
    if (_times != Timestamps::none)
        vkCmdWriteTimestamp2(last, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timestamps().pool(), _times + 1);
    // What later command buffers find in memory is what this one left there, so no hazard reaches from one into the next.
    Barrier everything;
    everything.add(everyUnit, everyUnit);
    for (const Segment &segment : _segments) {
        if (!segment.commands) continue;
        record(segment.commands, everything);
        if (vkEndCommandBuffer(segment.commands) != VK_SUCCESS) [self failWithoutMemoryFor:@"commands"];
    }
    if (_upkeep.lacksMemory()) [self failWithoutMemoryFor:@"arguments"];
    _hazards.forEach([&](AdrenoMemory *memory, bool) { if (memory->_givenUp) [self failWithoutMemoryFor:@"a resource that was purgeable"]; });
    // From here until it is done, and no longer, or their owners would find no surface free for the next frame.
    _hazards.forEach([](AdrenoMemory *memory, bool) { if (memory->_surface) IOSurfaceIncrementUseCount(memory->_surface); });
}

// ---- handlers of the client's that run once it is scheduled

- (void)addScheduledHandler:(MTLCommandBufferHandler)handler {
    _clientHandles = true;
    [super addScheduledHandler:handler];
}
// The base class presents in such a handler too, but one that wants nothing of the client's.
#define PRESENT(...) { const bool clientHandles = _clientHandles; [super __VA_ARGS__]; _clientHandles = clientHandles; }
- (void)presentDrawable:(id<MTLDrawable>)drawable PRESENT(presentDrawable:drawable)
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(NSDictionary *)options PRESENT(presentDrawable:drawable options:options)
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time PRESENT(presentDrawable:drawable atTime:time)
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
    PRESENT(presentDrawable:drawable afterMinimumDuration:duration)

- (bool)mayHandleHere { return !_clientHandles || _waiter == pthread_self(); }

- (void)finishWithError:(NSError *)error {
    [self waitUntilScheduled];                         // whose handlers may be running elsewhere
    uint64_t start = mach_absolute_time(), end = start, ticks[2];
    bool timed = false;
    if (_times != Timestamps::none && !error && !_failure &&
        vkGetQueryPoolResults(_device->_gpu->handle, timestamps().pool(), _times, 2, sizeof ticks, ticks, sizeof ticks[0],
                              VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        start = adreno::hostTime(_device->_gpu, ticks[0]);
        end = adreno::hostTime(_device->_gpu, ticks[1]);
        timed = end >= start;
    }
    if (_encodedPasses || _traceSegments) {
        static std::atomic<uint64_t> serial{0};
        const uint64_t idNumber = serial.fetch_add(1, std::memory_order_relaxed);
        if (_traceSegments) {
            // A refused final submission may follow an accepted prefix.
            // Do not recycle diagnostic slots while its writes may be pending.
            if (!error && !_failure) {
                reportSegments(_device->_gpu, _segments, idNumber, start, end, timed);
                releaseSegmentTimes(_segments);
            }
            _traceSegments = false;
        }
        if (timed && _encodedPasses) _encodedPasses->report(idNumber, start, end);
        _encodedPasses.reset();
    }
    if (_encodedArea.enabled) {
        const auto &a = _encodedArea;
        if (areaSink() >= 0) {
            const char *status = error || _failure ? "failed" : timed ? "gpu" :
                                 _times == Timestamps::none ? "no-query" : "invalid-query";
            dprintf(areaSink(), "EncodedArea pid %d %s %llu %llu passes %llu targets %llu rendered %llu "
                         "loads %llu stores %llu clears %llu resolves %llu blits %llu\n",
                         getpid(), status, timed ? start : 0ULL, timed ? end : 0ULL, a.passes, a.targets,
                         a.rendered, a.loads, a.stores, a.clears, a.resolves, a.blits);
        } else if (timed) {
            os_log_debug(areaLog(), "gpu %{public}llu %{public}llu passes %{public}llu targets %{public}llu "
                         "rendered %{public}llu loads %{public}llu stores %{public}llu clears %{public}llu "
                         "resolves %{public}llu blits %{public}llu",
                         start, end, a.passes, a.targets, a.rendered, a.loads, a.stores, a.clears, a.resolves, a.blits);
        }
    }
    // A client may keep the command buffer long after; what it used is free from here on.
    _hazards.forEach([](AdrenoMemory *memory, bool) { if (memory->_surface) IOSurfaceDecrementUseCount(memory->_surface); });
    _upkeep.release();
    _hazards.clear();
    _segments.clear();
    _updatedFences.clear();
    _residencySets.clear();
    [(AdrenoQueue *)self.commandQueue commandBufferDidComplete:self startTime:start completionTime:end error:_failure ?: error];
}

- (void)waitUntilCompleted {
    [self waitUntilScheduled];
    if (_value) [(AdrenoQueue *)self.commandQueue waitForValue:_value];
    [super waitUntilCompleted];
}

// ---- encoders

- (id<MTLBlitCommandEncoder>)blitCommandEncoder { return [[AdrenoBlitEncoder alloc] initWithCommandBuffer:self]; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor { return self.blitCommandEncoder; }

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
    return [[AdrenoComputeEncoder alloc] initWithCommandBuffer:self dispatchType:type];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder { return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial]; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor {
    return [self computeCommandEncoderWithDispatchType:descriptor.dispatchType];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor {
    return [[AdrenoRenderEncoder alloc] initWithCommandBuffer:self descriptor:descriptor];
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor {
    return [[AdrenoParallelRenderEncoder alloc] initWithCommandBuffer:self renderPassDescriptor:descriptor];
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    [self fail:@"resourceStateCommandEncoder: this GPU has no sparse textures"];
    return nil;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    [self fail:@"accelerationStructureCommandEncoder: this GPU has no ray tracing"];
    return nil;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:
    (MTLAccelerationStructurePassDescriptor *)descriptor {
    return self.accelerationStructureCommandEncoder;
}

// ---- events and fences

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (_segments.empty() || _segments.back().commands || !_segments.back().signals.empty()) _segments.emplace_back();
    _segments.back().waits.push_back({((AdrenoEvent *)event)->_event, value});
    _upkeep.retain((id)event);
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (_segments.empty()) _segments.emplace_back();
    _segments.back().signals.push_back({((AdrenoEvent *)event)->_event, value});
    _upkeep.retain((id)event);
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint64_t)agents {
    [self encodeSignalEvent:event value:value];
}
- (void)encodeSignalEventScheduled:(id<MTLSharedEvent>)event value:(uint64_t)value {
    [super addScheduledHandler:^(id<MTLCommandBuffer>) { event.signaledValue = value; }];
}
REFUSED_OBJECT(debugCommandEncoder)
REFUSED(encodeConditionalAbortEvent:(id<MTLEvent>)event)
REFUSED(encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout)

- (void)updateFence:(AdrenoFence *)fence after:(Units)units {
    const auto known = std::ranges::find(_updatedFences, fence, &std::pair<AdrenoFence *, Units>::first);
    if (known == _updatedFences.end()) _updatedFences.push_back({fence, units});
    else known->second |= units;
}

- (void)waitForFence:(AdrenoFence *)fence before:(Units)units {
    for (const auto &[updated, by] : _updatedFences)
        if (updated == fence) _hazards.wait(by, units);
}

// ---- what a command buffer is asked besides

- (void)useResidencySet:(id<MTLResidencySet>)set {
    @synchronized(self) { _residencySets.push_back((AdrenoResidencySet *)set); }
}
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:sets[i]];
}

- (void)commitWithDeadline:(uint64_t)deadline { [self commit]; }
- (void)setResponsibleTaskIDs:(const uint32_t *)tasks count:(uint32_t)count {}
- (void)addPurgedHeap:(id<MTLHeap>)heap {}
- (void)addPurgedResource:(id<MTLResource>)resource {}

@end
