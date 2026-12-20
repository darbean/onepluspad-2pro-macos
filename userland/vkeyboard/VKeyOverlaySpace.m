// SPDX-License-Identifier: BSD-2-Clause-Patent
// Moves the keyboard panels into a SkyLight absolute-level space above the
// lock screen (300) and SecurityAgent (200) so they remain visible at login.
#import "VKeyOverlaySpace.h"
#import <CoreGraphics/CoreGraphics.h>
#import <dlfcn.h>

// kSLSSpaceAbsoluteLevelNotificationCenterAtScreenLock is 300; 400 sits above it.
static const int kVKeyOverlaySpaceLevel = 400;

typedef int (*SLSMainConnectionIDFn)(void);
typedef int (*SLSSpaceCreateFn)(int cid, int flags, int options);
typedef CGError (*SLSSpaceSetAbsoluteLevelFn)(int cid, int sid, int level);
typedef CGError (*SLSShowSpacesFn)(int cid, CFArrayRef spaces);
typedef CGError (*SLSSpaceAddWindowsAndRemoveFromSpacesFn)(int cid, int sid, CFArrayRef windows, int flags);
typedef void (*SLSMoveWindowsToManagedSpaceFn)(int cid, CFArrayRef windows, uint64_t sid);
typedef CGError (*SLSRemoveWindowsFromSpacesFn)(int cid, CFArrayRef windows, CFArrayRef spaces);
typedef uint32_t (*SLSGetActiveSpaceFn)(int cid);
typedef CGError (*SLSSpaceDestroyFn)(int cid, int sid);

@implementation VKeyOverlaySpace {
    SLSMainConnectionIDFn _mainConnectionID;
    SLSSpaceCreateFn _spaceCreate;
    SLSSpaceSetAbsoluteLevelFn _setAbsoluteLevel;
    SLSShowSpacesFn _showSpaces;
    SLSSpaceAddWindowsAndRemoveFromSpacesFn _addWindows;
    SLSMoveWindowsToManagedSpaceFn _moveWindows;
    SLSRemoveWindowsFromSpacesFn _removeWindows;
    SLSGetActiveSpaceFn _getActiveSpace;
    SLSSpaceDestroyFn _spaceDestroy;
    int _cid;
    int _sid;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        void *sky = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY | RTLD_LOCAL);
        if (sky) {
            _mainConnectionID = (SLSMainConnectionIDFn)dlsym(sky, "SLSMainConnectionID");
            _spaceCreate = (SLSSpaceCreateFn)dlsym(sky, "SLSSpaceCreate");
            _setAbsoluteLevel = (SLSSpaceSetAbsoluteLevelFn)dlsym(sky, "SLSSpaceSetAbsoluteLevel");
            _showSpaces = (SLSShowSpacesFn)dlsym(sky, "SLSShowSpaces");
            _addWindows = (SLSSpaceAddWindowsAndRemoveFromSpacesFn)dlsym(
                sky, "SLSSpaceAddWindowsAndRemoveFromSpaces");
            _moveWindows = (SLSMoveWindowsToManagedSpaceFn)dlsym(sky, "SLSMoveWindowsToManagedSpace");
            _removeWindows = (SLSRemoveWindowsFromSpacesFn)dlsym(sky, "SLSRemoveWindowsFromSpaces");
            _getActiveSpace = (SLSGetActiveSpaceFn)dlsym(sky, "SLSGetActiveSpace");
            _spaceDestroy = (SLSSpaceDestroyFn)dlsym(sky, "SLSSpaceDestroy");
        }
    }
    return self;
}

- (BOOL)active {
    return _sid != 0;
}

static NSArray<NSNumber *> *VKeyFilteredWindows(NSArray<NSNumber *> *windows) {
    NSMutableArray<NSNumber *> *out = [NSMutableArray array];
    for (NSNumber *number in windows) {
        if ([number unsignedIntValue] != 0) [out addObject:number];
    }
    return out;
}

// SkyLight expects 32-bit CFNumber values (matching uint32_t window/space IDs).
static CFArrayRef VKeyCreateInt32Array(NSArray<NSNumber *> *numbers) {
    CFMutableArrayRef array = CFArrayCreateMutable(kCFAllocatorDefault, (CFIndex)numbers.count,
                                                   &kCFTypeArrayCallBacks);
    for (NSNumber *number in numbers) {
        int32_t value = (int32_t)[number unsignedIntValue];
        CFNumberRef ref = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
        CFArrayAppendValue(array, ref);
        CFRelease(ref);
    }
    return array;
}

- (BOOL)activateWithWindows:(NSArray<NSNumber *> *)windowNumbers {
    if (!_mainConnectionID || !_spaceCreate || !_setAbsoluteLevel || !_showSpaces || !_addWindows) {
        return NO;
    }
    int cid = _mainConnectionID();
    if (cid <= 0) return NO;
    if (!_sid) {
        int sid = _spaceCreate(cid, 1, 0);
        if (!sid) return NO;
        _cid = cid;
        _sid = sid;
        _setAbsoluteLevel(_cid, _sid, kVKeyOverlaySpaceLevel);
    }
    NSArray<NSNumber *> *windows = VKeyFilteredWindows(windowNumbers);
    CFArrayRef spaceList = VKeyCreateInt32Array(@[@(_sid)]);
    _showSpaces(_cid, spaceList);
    if (windows.count > 0) {
        CFArrayRef windowList = VKeyCreateInt32Array(windows);
        _addWindows(_cid, _sid, windowList, 7);
        CFRelease(windowList);
        _showSpaces(_cid, spaceList);
    }
    CFRelease(spaceList);
    return YES;
}

- (void)addWindows:(NSArray<NSNumber *> *)windowNumbers {
    if (!_sid || windowNumbers.count == 0) return;
    NSArray<NSNumber *> *windows = VKeyFilteredWindows(windowNumbers);
    if (windows.count == 0) return;
    CFArrayRef spaceList = VKeyCreateInt32Array(@[@(_sid)]);
    CFArrayRef windowList = VKeyCreateInt32Array(windows);
    _showSpaces(_cid, spaceList);
    _addWindows(_cid, _sid, windowList, 7);
    _showSpaces(_cid, spaceList);
    CFRelease(windowList);
    CFRelease(spaceList);
}

- (void)deactivateWithWindows:(NSArray<NSNumber *> *)windowNumbers {
    if (!_sid) return;
    NSArray<NSNumber *> *windows = VKeyFilteredWindows(windowNumbers);
    if (windows.count > 0) {
        uint32_t activeSpace = _getActiveSpace ? _getActiveSpace(_cid) : 0;
        if (activeSpace && _moveWindows) {
            CFArrayRef windowList = VKeyCreateInt32Array(windows);
            _moveWindows(_cid, windowList, activeSpace);
            CFRelease(windowList);
        } else if (_removeWindows) {
            CFArrayRef windowList = VKeyCreateInt32Array(windows);
            CFArrayRef spaceList = VKeyCreateInt32Array(@[@(_sid)]);
            _removeWindows(_cid, windowList, spaceList);
            CFRelease(spaceList);
            CFRelease(windowList);
        }
    }
    if (_spaceDestroy) _spaceDestroy(_cid, _sid);
    _sid = 0;
}

@end
