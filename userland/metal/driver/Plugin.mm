// SPDX-License-Identifier: BSD-2-Clause-Patent
// The class the system finds by the accelerator's MetalPluginClassName. IOGPU.framework loads this bundle, makes one for each
// accelerator and gives Metal the device its initializer returns.
#import "Device.h"

#include <os/log.h>
#include <stdlib.h>

__attribute__((visibility("default")))
@interface TurnipMetalDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

namespace {

// Core Animation consults its own preferences when choosing IOSurface layouts.
// Match the Native Metal trial for both the compositor and application surfaces.
// Set the environment at bundle load, before accelerator discovery. Do not
// call CoreFoundation under the loader lock or change existing surface layouts.
__attribute__((constructor)) static void requestPlainFramebuffer() {
    if (!strcmp(getprogname(), "WindowServer")) {
        // Diagnostic build only. Keep this request local to the compositor process.
        if (setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1) != 0)
            os_log_error(OS_LOG_DEFAULT, "TurnipMetal: failed to request plain compositor framebuffers");
    }
}

void requestPlainSurfaces() {
    CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    if (!strcmp(getprogname(), "WindowServer")) {
        const char *flag = getenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION");
        os_log(OS_LOG_DEFAULT, "TurnipMetal: WindowServer before device creation, plain framebuffer flag=%{public}d",
               flag && !strcmp(flag, "1"));
    }
}

}  // namespace

@implementation TurnipMetalDevice

- (id)initWithAcceleratorPort:(io_service_t)port {
    static AdrenoDevice *device;
    static NSMutableArray *shells = [NSMutableArray array];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        requestPlainSurfaces();
        device = [[AdrenoDevice alloc] initWithAccelerator:port];
        if (!device) os_log_error(OS_LOG_DEFAULT, "Adreno Metal: no device in %{public}s", getprogname());
    });
    // The superclass has no user client to open, and its dealloc would close one, so this object is never let go.
    @synchronized(shells) { [shells addObject:self]; }
    return (id)device;
}

@end
