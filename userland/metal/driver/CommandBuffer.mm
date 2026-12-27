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
#include <cstring>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <sys/sysctl.h>

namespace {

// This experiment is local to a single cold launch, including the control arm.
enum class Presentation { Normal, Scheduled, Completed };

Presentation presentation() {
    static const Presentation arm = [] {
        if (strcmp(getprogname(), "Telegram")) return Presentation::Normal;
        const char *test = getenv("ERHAI_TELEGRAM_PRESENT");
        if (!test) return Presentation::Normal;
        CFBundleRef app = CFBundleGetMainBundle();
        CFStringRef identifier = app ? CFBundleGetIdentifier(app) : nullptr;
        if (!identifier || !CFEqual(identifier, CFSTR("ru.keepcoder.Telegram"))) return Presentation::Normal;
        if (strcmp(test, "scheduled") && strcmp(test, "completed")) return Presentation::Normal;
        os_log_info(OS_LOG_DEFAULT, "ErhaiPresent arm=%{public}s", test);
        return !strcmp(test, "scheduled") ? Presentation::Scheduled : Presentation::Completed;
    }();
    return arm;
}

os_log_t frameLog() {
    static os_log_t log = os_log_create("org.erhai.metal", "frame");
    return log;
}

// Two GPU timestamps for each command buffer in flight.
class Timestamps {
public:
    static constexpr uint32_t none = UINT32_MAX;
    static constexpr uint32_t pairs = 2048;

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
    os_unfair_lock _lock = OS_UNFAIR_LOCK_INIT;
    VkQueryPool _pool = VK_NULL_HANDLE;
    std::vector<uint32_t> _free;
};
Timestamps &timestamps() {
    static auto *all = new Timestamps;
    return *all;
}

// Diagnostic queries must never exhaust the pairs Metal needs for GPUStartTime.
Timestamps &stageTimes() {
    static auto *all = new Timestamps;
    return *all;
}

bool tracingGPU() {
    int on = 0;
    size_t size = sizeof on;
    return !sysctlbyname("machdep.erhai_trace_gpu_on", &on, &size, nullptr, 0) && on == 1;
}

std::span<const DrawItem> probeItems(const FrameStage &s) {
    if (s.items.size() != s.draws) return {};
    const auto &r = s.choice;
    size_t first = 0, total = 0;
    for (size_t i = 0; i < r.work.size(); ++i) {
        if (i == r.probeRun) first = total;
        total += r.work[i].draws;
    }
    const auto &work = r.work[r.probeRun];
    if (total != s.draws || r.probeAfter >= work.draws) return {};
    const auto items = std::span(s.items).subspan(first, work.draws);
    uint64_t pixels = 0;
    uint32_t full = 0, sources = 0, blends = 0;
    for (const auto &item : items) {
        pixels += item.pixels;
        full += item.full;
        sources |= item.sources;
        blends |= item.blends;
    }
    if (pixels != work.pixels || full != work.full || sources != work.sources || blends != work.blends) return {};
    return items;
}

struct TimedStage {
    uint32_t pair;
    FrameStage info;
};

}  // namespace

NSError *commandBufferError(MTLCommandBufferError code, NSString *text) {
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: text}];
}

@implementation AdrenoCommandBuffer {
    std::vector<TimedStage> _stages;
    adreno::RenderQueries _phases;
    unsigned _phaseArm;
    uint32_t _openStage;
    bool _incomplete;
    uint32_t _times;                                   // the first of its two queries
    bool _clientHandles;                               // it has scheduled handlers of the client's
}

- (instancetype)initWithQueue:(AdrenoQueue *)queue device:(AdrenoDevice *)device retainedReferences:(BOOL)retained {
    if (!(self = [super initWithQueue:queue retainedReferences:retained])) return nil;
    _device = device;
    (void)presentation();
    static const bool desktop = !strcmp(getprogname(), "WindowServer");
    _traceFrame = desktop && os_log_debug_enabled(frameLog());
    // ALL_COMMANDS drains the GPU. Leave seven of eight buffers uninstrumented on average for comparison.
    _traceStages = _traceFrame && arc4random_uniform(8) == 0 && tracingGPU();
    _openStage = Timestamps::none;
    if (_traceStages) _frameStores = std::make_unique<FrameStores>();
    _upkeep.begin(device);
    // Interleave stage-only controls, loop, tile and draw-run markers. Each marker drains the GPU.
    if (_traceStages) _phaseArm = arc4random_uniform(4);
    if (_phaseArm == 3 && arc4random_uniform(2)) _phaseArm = 4;
    if (_phaseArm && device->_gpu->hostQueryReset) {
        const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * Timestamps::pairs};
        VkQueryPool pool;
        if (vkCreateQueryPool(device->_gpu->handle, &info, nullptr, &pool) == VK_SUCCESS) {
            _upkeep.retain(pool);
            vkResetQueryPool(device->_gpu->handle, pool, 0, info.queryCount);
            _phases = {pool, 0, _phaseArm >= 2};
            if (_phaseArm >= 3) _drawSlots = info.queryCount;
            // The seventh logical run dominated the ten-tile compositor samples. Keep arm 3 as control.
            _probeDraws = _phaseArm == 4;
            if (_probeDraws) _phases.probeRun = 6;
        }
    }
    _times = Timestamps::none;
    return self;
}

- (void)dealloc {
    if (_times != Timestamps::none) timestamps().give(_times);
    for (const auto &stage : _stages) stageTimes().give(stage.pair);
    if (_traceStages && _openStage != Timestamps::none) stageTimes().give(_openStage);
}

- (size_t)stageOrdinal { return _stages.size(); }

// Only the primary encoder writes queries, including when its draws were encoded in parallel.
- (void)beginStage:(VkCommandBuffer)commands {
    if (_incomplete) return;
    _openStage = stageTimes().take(_device->_gpu);
    if (_openStage == Timestamps::none) {
        _incomplete = true;
        return;
    }
    vkCmdResetQueryPool(commands, stageTimes().pool(), _openStage, 2);
    vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stageTimes().pool(), _openStage);
}

- (adreno::RenderDecision)finishRendering:(VkCommandBuffer)commands {
    if (_openStage == Timestamps::none) return adreno::finishRendering(commands);
    const auto choice = adreno::finishRendering(commands, _phases);
    _phases.first += choice.count;
    return choice;
}

- (void)endStage:(VkCommandBuffer)commands info:(const FrameStage &)stage {
    if (_openStage == Timestamps::none) return;
    vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stageTimes().pool(), _openStage + 1);
    _stages.push_back({_openStage, stage});
    _openStage = Timestamps::none;
}

- (void)logStages:(uint64_t)identity {
    unsigned ordinal = 0;
    std::vector<uint64_t> marks;
    for (const auto &stage : _stages) {
        uint64_t ticks[2];
        if (vkGetQueryPoolResults(_device->_gpu->handle, stageTimes().pool(), stage.pair, 2, sizeof ticks, ticks,
                                  sizeof ticks[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || ticks[1] < ticks[0]) {
            _incomplete = true;
            break;
        }
        const FrameStage &s = stage.info;
        if (_phaseArm && !strcmp(s.kind, "render")) {
            const auto &r = s.choice;
            RenderPhases p;
            marks.resize(r.count);
            const bool detailed = _phases.split && r.mode && !strcmp(r.mode, "gmem");
            const bool valid = r.mode && r.count && !r.overflow &&
                vkGetQueryPoolResults(_device->_gpu->handle, _phases.pool, r.first, r.count, r.count * sizeof(uint64_t),
                                      marks.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                p.decode(ticks[0], ticks[1], marks.data(), r.count, r.tiles, detailed, r.kinds,
                         r.probeAfter ? r.probeRun : UINT32_MAX);
            os_log_debug(frameLog(), "ErhaiPhase q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                         "n=%{public}u arm=%{public}u tiles=%{public}u count=%{public}u overflow=%{public}u valid=%{public}u "
                         "setup=%{public}llu prepare=%{public}llu body=%{public}llu tileEnd=%{public}llu tail=%{public}llu",
                         identity, _value, _batchIndex, _submitStart, ordinal, _phaseArm, r.tiles, r.count,
                         unsigned(r.overflow), unsigned(valid), p.setup, p.prepare, p.body, p.tileEnd, p.tail);
            if (_drawSlots && detailed)
                os_log_debug(frameLog(), "ErhaiDraw q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                             "n=%{public}u runs=%{public}u entries=%{public}u lead=%{public}llu flush=%{public}llu "
                             "m0=%{public}llu m1=%{public}llu m2=%{public}llu m3=%{public}llu "
                             "m4=%{public}llu m5=%{public}llu m6=%{public}llu m7=%{public}llu "
                             "probe=%{public}u after=%{public}u items=%{public}u prefix=%{public}llu probed=%{public}llu",
                             identity, _value, _batchIndex, _submitStart, ordinal, unsigned(r.kinds.size()), p.entries, p.lead, p.run[8],
                             p.run[0], p.run[1], p.run[2], p.run[3], p.run[4], p.run[5], p.run[6], p.run[7],
                             r.probeRun, r.probeAfter, r.probeAfter ? r.work[r.probeRun].draws : 0u, p.prefix, p.probed);
            if (valid && r.probeAfter) {
                const auto items = probeItems(s);
                for (unsigned i = 0; i < items.size(); ++i) {
                    const auto &d = items[i];
                    os_log_debug(frameLog(), "ErhaiItem q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                                 "n=%{public}u item=%{public}u pipe=%{public}u planes=%{public}u width=%{public}u "
                                 "height=%{public}u format=%{public}u filters=%{public}u sources=%{public}u blends=%{public}u "
                                 "views=%{public}u full=%{public}u x=%{public}u y=%{public}u w=%{public}u h=%{public}u "
                                 "clipPx=%{public}llu topology=%{public}u flags=%{public}u count=%{public}u instances=%{public}u",
                                 identity, _value, _batchIndex, _submitStart, ordinal, i, d.pipeline, d.planes, d.width,
                                 d.height, d.format, d.filters, d.sources, d.blends, d.views, d.full, d.x, d.y, d.w, d.h,
                                 d.pixels, d.topology, d.flags, d.count, d.instances);
                }
            }
            if (valid && p.groups) {
                uint64_t pixels = 0;
                uint32_t draws = 0, full = 0;
                for (size_t i = 0; i < r.kinds.size(); ++i) {
                    if (r.kinds[i] != RenderPhases::texturedBlend) continue;
                    pixels += r.work[i].pixels;
                    draws += r.work[i].draws;
                    full += r.work[i].full;
                }
                const auto &w = r.work[p.hot];
                os_log_debug(frameLog(), "ErhaiHot q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                             "n=%{public}u groups=%{public}u m6Draws=%{public}u m6Full=%{public}u m6Px=%{public}llu "
                             "at=%{public}u ticks=%{public}llu tile=%{public}u peak=%{public}llu "
                             "draws=%{public}u full=%{public}u clipPx=%{public}llu prior=%{public}llu sources=%{public}u blends=%{public}u",
                             identity, _value, _batchIndex, _submitStart, ordinal, p.groups, draws, full, pixels,
                             p.hot, p.hotTicks, p.peakTile, p.peakTicks, w.draws, w.full, w.pixels, w.prior, w.sources, w.blends);
            }
        }
        os_log_debug(frameLog(), "ErhaiStage q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                     "n=%{public}u kind=%{public}s begin=%{public}llu end=%{public}llu mode=%{public}s "
                     "scissor=%{public}d,%{public}d,%{public}u,%{public}u area=%{public}d,%{public}d,%{public}u,%{public}u "
                     "draws=%{public}u fetch=%{public}u blend=%{public}u samples=%{public}u layers=%{public}u "
                     "load=%{public}u store=%{public}u resolve=%{public}u temp=%{public}u copies=%{public}llu bytes=%{public}llu "
                     "grid=%{public}llu fullDraws=%{public}u loadFrom=%{public}llu fragmentFrom=%{public}llu historyShort=%{public}u "
                     "clipPx=%{public}llu fetchPx=%{public}llu blendPx=%{public}llu texturePx=%{public}llu "
                     "fullFetch=%{public}u fullBlend=%{public}u fullTexture=%{public}u textureFrom=%{public}llu declaredFrom=%{public}llu "
                     "reason=%{public}s",
                     identity, _value, _batchIndex, _submitStart, ordinal, s.kind, ticks[0], ticks[1],
                     s.choice.mode ?: "unknown", s.scissor.offset.x, s.scissor.offset.y, s.scissor.extent.width, s.scissor.extent.height,
                     s.area.offset.x, s.area.offset.y, s.area.extent.width, s.area.extent.height,
                     s.draws, s.fetches, s.blends, s.samples, s.layers, s.loads, s.stores, s.resolves, s.temporary, s.copies, s.bytes,
                     s.coverage.cells, s.coverage.fullDraws, s.loadFrom, s.fragmentFrom, unsigned(s.historyShort),
                     s.coverage.pixels, s.coverage.fetchPixels, s.coverage.blendPixels, s.coverage.texturePixels,
                     s.coverage.fullFetch, s.coverage.fullBlend, s.coverage.fullTexture, s.sources.textureFrom, s.sources.declaredFrom,
                     s.choice.reason ?: "unlabelled");
        ++ordinal;
    }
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
    _frameStores.reset();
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
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    const Presentation arm = presentation();
    if (arm == Presentation::Normal) {
        PRESENT(presentDrawable:drawable)
        return;
    }
    static std::atomic<uint64_t> requests{0};
    const uint64_t serial = ++requests;
    const bool defer = arm == Presentation::Completed;
    os_log_info(OS_LOG_DEFAULT, "ErhaiPresent plain=%{public}llu defer=%{public}d t=%{public}llu",
                serial, int(defer), mach_absolute_time());
    if ([drawable respondsToSelector:@selector(addPresentedHandler:)] && [drawable respondsToSelector:@selector(presentedTime)]) {
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            os_log_info(OS_LOG_DEFAULT, "ErhaiPresent shown=%{public}llu time=%{public}.9f", serial, shown.presentedTime);
        }];
    }
    id<MTLDrawable> pending = defer ? drawable : nil;
    if (!defer) PRESENT(presentDrawable:drawable)
    [self addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        const MTLCommandBufferStatus status = buffer.status;
        if (pending && status == MTLCommandBufferStatusCompleted) [pending present];
        os_log_info(OS_LOG_DEFAULT, "ErhaiPresent done=%{public}llu status=%{public}ld t=%{public}llu",
                    serial, long(status), mach_absolute_time());
    }];
}
#define OTHER_PRESENT(...) { \
    if (presentation() != Presentation::Normal) \
        os_log_info(OS_LOG_DEFAULT, "ErhaiPresent mixed=%{public}s", sel_getName(_cmd)); \
    PRESENT(__VA_ARGS__) \
}
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(NSDictionary *)options OTHER_PRESENT(presentDrawable:drawable options:options)
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time OTHER_PRESENT(presentDrawable:drawable atTime:time)
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
    OTHER_PRESENT(presentDrawable:drawable afterMinimumDuration:duration)

- (bool)mayHandleHere { return !_clientHandles || _waiter == pthread_self(); }

- (void)finishWithError:(NSError *)error queue:(const adreno::Queue *)queue {
    [self waitUntilScheduled];                         // whose handlers may be running elsewhere
    uint64_t start = mach_absolute_time(), end = start, ticks[2];
    const bool measured = _times != Timestamps::none && !error && !_failure &&
        vkGetQueryPoolResults(_device->_gpu->handle, timestamps().pool(), _times, 2, sizeof ticks, ticks, sizeof ticks[0],
                              VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    if (measured) {
        start = adreno::hostTime(_device->_gpu, ticks[0]);
        end = adreno::hostTime(_device->_gpu, ticks[1]);
    }
    if (_traceFrame && _submitStart) {
        if (tracingGPU()) {
            if (_traceStages && measured) [self logStages:adreno::queueIdentity(queue)];
            // First and last can differ. A batch can also contain part of the next command buffer.
            os_log_debug(frameLog(), "ErhaiFrame q=%{public}llu first=%{public}llu last=%{public}llu index=%{public}u "
                              "parts=%{public}u submit=%{public}llu valid=%{public}u start=%{public}llu end=%{public}llu "
                              "ticks=%{public}llu passes=%{public}u pixels=%{public}llu w=%{public}u h=%{public}u "
                              "sampled=%{public}u stages=%{public}u partial=%{public}u origin=%{public}llu arm=%{public}u",
                         adreno::queueIdentity(queue), _firstJob, _value, _batchIndex, _contributors, _submitStart,
                         unsigned(measured), start, end, measured && ticks[1] > ticks[0] ? ticks[1] - ticks[0] : 0ULL,
                         _passes, _passPixels, _targetWidth, _targetHeight, unsigned(_traceStages), unsigned(_stages.size()),
                         unsigned(_incomplete || _openStage != Timestamps::none), measured ? ticks[0] : 0ULL, _phaseArm);
        }
    }
    for (const auto &stage : _stages) stageTimes().give(stage.pair);
    _stages.clear();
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
