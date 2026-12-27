// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CommandBuffer.h"
#import "BlitEncoder.h"
#import "ComputeEncoder.h"
#import "Events.h"
#import "ParallelRenderEncoder.h"
#import "RenderEncoder.h"

#include <atomic>
#include <cstring>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>
#include <objc/runtime.h>
#include <stdlib.h>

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

}  // namespace

@implementation AdrenoCommandBuffer {
    AdrenoDevice *__unsafe_unretained _device;
    uint64_t _value;                                   // of the queue, once this is done; zero until it is submitted
    bool _clientHandles;                               // it has scheduled handlers of the client's
}

- (instancetype)initWithQueue:(AdrenoQueue *)queue device:(AdrenoDevice *)device retainedReferences:(BOOL)retained {
    if (!(self = [super initWithQueue:queue retainedReferences:retained])) return nil;
    _device = device;
    (void)presentation();
    _recording = std::make_unique<Recording>(device);
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (void)refuse:(SEL)method { _recording->refuse(method); }

// Nothing here is protected content's own, so what asks for its protection is drawn like the rest.
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)options {}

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

// ---- the work of the queue

- (void)forEachRecording:(NS_NOESCAPE void (^)(Recording &))visit { visit(*_recording); }
- (void)wasSubmittedAs:(uint64_t)value since:(uint64_t)start error:(NSError *)refusal {
    _value = value;
    [(AdrenoQueue *)self.commandQueue tellScheduled:self since:start error:refusal ?: _recording->failure()];
}
- (void)finishWithError:(NSError *)error {
    [self waitUntilScheduled];                         // whose handlers may be running elsewhere
    const auto [start, end] = _recording->finish(!error);
    [(AdrenoQueue *)self.commandQueue commandBufferDidComplete:self startTime:start completionTime:end error:_recording->failure() ?: error];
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
    _recording->fail(@"resourceStateCommandEncoder: this GPU has no sparse textures");
    return nil;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    _recording->fail(@"accelerationStructureCommandEncoder: this GPU has no ray tracing");
    return nil;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:
    (MTLAccelerationStructurePassDescriptor *)descriptor {
    return self.accelerationStructureCommandEncoder;
}

// ---- events

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value { _recording->waitForEvent((AdrenoEvent *)event, value); }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value { _recording->signalEvent((AdrenoEvent *)event, value); }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint64_t)agents {
    [self encodeSignalEvent:event value:value];
}
- (void)encodeSignalEventScheduled:(id<MTLSharedEvent>)event value:(uint64_t)value {
    [super addScheduledHandler:^(id<MTLCommandBuffer>) { event.signaledValue = value; }];
}
REFUSED_OBJECT(debugCommandEncoder)
REFUSED(encodeConditionalAbortEvent:(id<MTLEvent>)event)
// The HUD, which gives up after a moment on a Mac. It always signals what it waits for.
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout {
    [self encodeWaitForEvent:event value:value];
}

// ---- what a command buffer is asked besides

- (void)useResidencySet:(id<MTLResidencySet>)set { _recording->use((AdrenoResidencySet *)set); }
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:sets[i]];
}

- (void)commitWithDeadline:(uint64_t)deadline { [self commit]; }
- (void)setResponsibleTaskIDs:(const uint32_t *)tasks count:(uint32_t)count {}
- (void)addPurgedHeap:(id<MTLHeap>)heap {}
- (void)addPurgedResource:(id<MTLResource>)resource {}

@end
