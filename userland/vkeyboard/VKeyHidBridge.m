// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "VKeyHidBridge.h"
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <IOKit/IOMessage.h>
#import <mach/mach_time.h>
#import "ErhaiVirtualKeyboardReport.h"
#import "../osk/OskPolicy.h"
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDDevice.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hid/IOHIDManager.h>
#import <QuartzCore/QuartzCore.h>
#import <unistd.h>

typedef struct {
    uint8_t hid;
    uint8_t extraMods;
    uint64_t gen;
    NSTimeInterval pressedAt;
    BOOL releasing;
} ActiveKeySlot;

static const NSTimeInterval kVKeyMinimumKeyHold = 0.022;

@interface VKeyHidBridge () {
    IOHIDUserDeviceRef _device;
    IONotificationPortRef _coverPort;
    io_iterator_t _coverMatches;
    io_service_t _cover;
    io_object_t _coverInterest;
    id _accessibilityObserver;
    IOHIDManagerRef _extKbdMgr;
    NSMutableSet<NSValue *> *_extKbds;
    BOOL _coverAttached;
    BOOL _wanted;
    BOOL _restartScheduled;

    uint8_t _baseMods;
    ActiveKeySlot _slots[6];
    size_t _slotCount;
    uint64_t _slotGen;
    IOReturn _lastReportErr;

    NSTimer *_releaseTimer;
    BOOL _lastEditable;
    BOOL _lastSecure;
    id _tisObserver;
    id _mouseMonitor;
    AXObserverRef _axObserver;
    pid_t _axPid;
    AXUIElementRef _axAppElem;
    AXUIElementRef _lastFocusedElem;
    pid_t _lastFocusPid;
    NSTimer *_focusPollTimer;
    NSString *_lastLoggedRole;
    NSTimeInterval _clickAt;
    CGPoint _clickPoint;
}
- (void)coverMatched:(io_iterator_t)iterator;
- (void)coverChanged:(natural_t)type;
- (void)addExtKbd:(IOHIDDeviceRef)dev;
- (void)removeExtKbd:(IOHIDDeviceRef)dev;
- (void)refreshFrontmostAppForced:(BOOL)force;
- (void)evaluateFocusNowForce:(BOOL)force;

- (void)scheduleDeviceRestart;
@property (nonatomic, readwrite) BOOL hidConnected;
@property (nonatomic, readwrite) BOOL hasExternalKeyboard;
@property (nonatomic, readwrite) BOOL accessibilityTrusted;
@property (nonatomic, readwrite) uint32_t injectCount;
@end

static uint32_t hidUintProp(IOHIDDeviceRef dev, CFStringRef key) {
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
    int32_t out = 0;
    CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &out);
    return (uint32_t)out;
}

static BOOL hidBoolProp(IOHIDDeviceRef dev, CFStringRef key) {
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)v);
}

static NSString *hidStringProp(IOHIDDeviceRef dev, CFStringRef key) {
    CFTypeRef value = IOHIDDeviceGetProperty(dev, key);
    return value && CFGetTypeID(value) == CFStringGetTypeID()
         ? (__bridge NSString *)value : nil;
}

static BOOL isExternalKeyboard(IOHIDDeviceRef dev) {
    NSString *transport = hidStringProp(dev, CFSTR(kIOHIDTransportKey));
    NSString *product = hidStringProp(dev, CFSTR(kIOHIDProductKey));
    return erhai_osk_is_external_keyboard_ex(hidBoolProp(dev, CFSTR(kIOHIDBuiltInKey)),
        product.UTF8String, hidUintProp(dev, CFSTR(kIOHIDVendorIDKey)),
        hidUintProp(dev, CFSTR(kIOHIDProductIDKey)), transport.UTF8String,
        hidUintProp(dev, CFSTR(kIOHIDPrimaryUsagePageKey)),
        hidUintProp(dev, CFSTR(kIOHIDPrimaryUsageKey)));
}

static void onCoverMatched(void *ctx, io_iterator_t iterator) {
    [(__bridge VKeyHidBridge *)ctx coverMatched:iterator];
}

static void onCoverChanged(void *ctx, io_service_t service, natural_t type, void *argument) {
    (void)service; (void)argument;
    [(__bridge VKeyHidBridge *)ctx coverChanged:type];
}

static void onExtMatched(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef dev) {
    (void)sender;
    if (result == kIOReturnSuccess) [(__bridge VKeyHidBridge *)ctx addExtKbd:dev];
}

static void onExtRemoved(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef dev) {
    (void)result; (void)sender;
    [(__bridge VKeyHidBridge *)ctx removeExtKbd:dev];
}

@implementation VKeyHidBridge

- (instancetype)init {
    self = [super init];
    if (self) {
        _extKbds = [NSMutableSet set];
    }
    return self;
}

- (void)dealloc {
    [self stop];
}

- (NSString *)statusSummary {
    if (self.hidConnected) return [NSString stringWithFormat:@"虚拟 HID 已连接（已发送 %u）", self.injectCount];
    if (_lastReportErr) return [NSString stringWithFormat:@"虚拟 HID 报告失败 (%#x)", (unsigned)_lastReportErr];
    return @"虚拟 HID 不可用";
}

- (void)start {
    _wanted = YES;
    if (_device) return;
    _restartScheduled = NO;
    NSDictionary *properties = @{
        @(kIOHIDReportDescriptorKey): [NSData dataWithBytes:erhai_keyboard_descriptor length:sizeof erhai_keyboard_descriptor],
        @(kIOHIDProductKey): @ERHAI_VKEYBOARD_PRODUCT,
        @(kIOHIDTransportKey): @"Virtual",
        @(kIOHIDBuiltInKey): @YES,
    };
    IOHIDUserDeviceRef device = IOHIDUserDeviceCreateWithProperties(kCFAllocatorDefault,
        (__bridge CFDictionaryRef)properties, IOHIDUserDeviceOptionsCreateOnActivate);
    if (!device) {
        fprintf(stderr, "ErhaiVKeyboard: failed to create virtual HID device, retrying\n");
        [self scheduleDeviceRestart];
        return;
    }
    IOHIDUserDeviceSetDispatchQueue(device, dispatch_get_main_queue());
    IOHIDUserDeviceSetCancelHandler(device, ^{ CFRelease(device); });
    IOHIDUserDeviceActivate(device);
    _device = device;
    _lastReportErr = kIOReturnSuccess;
    [self clearAllKeys];
    if (!_device) return;
    self.hidConnected = YES;

    __weak typeof(self) weakSelf = self;
    if (!_coverPort) {
        _coverPort = IONotificationPortCreate(kIOMainPortDefault);
        if (_coverPort) {
            IONotificationPortSetDispatchQueue(_coverPort, dispatch_get_main_queue());
            if (IOServiceAddMatchingNotification(_coverPort, kIOFirstMatchNotification,
                    IOServiceMatching("ErhaiKeyboard"), onCoverMatched, (__bridge void *)self,
                    &_coverMatches) == KERN_SUCCESS) [self coverMatched:_coverMatches];
        }
    }

    if (!_extKbdMgr) {
        _extKbdMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (_extKbdMgr) {
            NSDictionary *match = @{
                @(kIOHIDDeviceUsagePageKey): @(0x01),
                @(kIOHIDDeviceUsageKey): @(0x06),
            };
            IOHIDManagerSetDeviceMatching(_extKbdMgr, (__bridge CFDictionaryRef)match);
            IOHIDManagerRegisterDeviceMatchingCallback(_extKbdMgr, onExtMatched, (__bridge void *)self);
            IOHIDManagerRegisterDeviceRemovalCallback(_extKbdMgr, onExtRemoved, (__bridge void *)self);
            IOHIDManagerScheduleWithRunLoop(_extKbdMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
            IOHIDManagerOpen(_extKbdMgr, kIOHIDOptionsTypeNone);
            NSSet *devices = CFBridgingRelease(IOHIDManagerCopyDevices(_extKbdMgr));
            for (id entry in devices) [self addExtKbd:(__bridge IOHIDDeviceRef)entry];
        }
    }

    if (!_tisObserver) {
        _tisObserver = [[NSDistributedNotificationCenter defaultCenter]
            addObserverForName:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            __strong typeof(weakSelf) s = weakSelf;
            if (s && s.onInputSourceChanged) {
                s.onInputSourceChanged([s currentInputSourceBadge]);
            }
        }];
    }

    self.accessibilityTrusted = AXIsProcessTrusted();
    [self refreshExternalKeyboardState];
    [self refreshFrontmostAppForced:YES];

    if (!_accessibilityObserver) {
        _accessibilityObserver = [NSDistributedNotificationCenter.defaultCenter
            addObserverForName:@"com.apple.accessibility.api" object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
                (void)note;
                [weakSelf refreshFrontmostAppForced:YES];
            }];
    }

    // Re-evaluate focus shortly after a global click/tap (web views, Electron,
    // Spotlight, and some Cocoa fields focus asynchronously after mouseDown).
    // The click location is hit-tested against the AX tree so only clicks on
    // editable fields request an automatic popup; programmatic focus changes
    // and keyboard navigation must not open the keyboard.
    if (!_mouseMonitor) {
        _mouseMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown
                                                               handler:^(NSEvent * _Nonnull ev) {
            __strong typeof(weakSelf) s = weakSelf;
            if (!s) return;
            // Touch emulation can move the cursor back before this handler runs.
            CGEventRef event = ev.CGEvent;
            if (!event) { s->_clickAt = 0; return; }
            // Re-read the cover before suppressing a tap after detachment.
            if (s->_coverAttached) [s coverChanged:kIOMessageServicePropertyChange];
            s->_clickPoint = CGEventGetLocation(event);
            s->_clickAt = CACurrentMediaTime();
            const int64_t delaysMs[4] = {40, 120, 260, 520};
            for (int i = 0; i < 4; ++i) {
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delaysMs[i] * NSEC_PER_MSEC),
                               dispatch_get_main_queue(), ^{
                    [weakSelf evaluateFocusNowForce:(i == 0)];
                });
            }
        }];
    }

    // Some apps and web views do not emit reliable AX focus notifications.
    // Poll gently as a safety net so auto-popup never gets stuck.
    if (!_focusPollTimer) {
        __weak typeof(self) weakSelf2 = self;
        NSTimer *timer = [NSTimer timerWithTimeInterval:0.4 repeats:YES block:^(NSTimer *timer) {
            (void)timer;
            __strong typeof(weakSelf2) s = weakSelf2;
            if (!s || !s->_device) return;
            [s refreshFrontmostAppForced:NO];
        }];
        timer.tolerance = 0.06;
        [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];
        _focusPollTimer = timer;
    }

    if (self.onStateChanged) self.onStateChanged();
}

- (void)scheduleDeviceRestart {
    if (_restartScheduled) return;
    _restartScheduled = YES;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(450 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        s->_restartScheduled = NO;
        if (s->_wanted && !s->_device) [s start];
    });
}

- (void)detachAxObserver {
    if (_axObserver && _axAppElem) {
        AXObserverRemoveNotification(_axObserver, _axAppElem, kAXFocusedUIElementChangedNotification);
        AXObserverRemoveNotification(_axObserver, _axAppElem, kAXFocusedWindowChangedNotification);
        AXObserverRemoveNotification(_axObserver, _axAppElem, kAXApplicationActivatedNotification);
        AXObserverRemoveNotification(_axObserver, _axAppElem, kAXSelectedTextChangedNotification);
    }
    if (_axObserver) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(_axObserver), kCFRunLoopDefaultMode);
        CFRelease(_axObserver);
        _axObserver = NULL;
    }
    if (_axAppElem) {
        CFRelease(_axAppElem);
        _axAppElem = NULL;
    }
    _axPid = 0;
}

- (void)closeDevice {
    [_releaseTimer invalidate];
    _releaseTimer = nil;
    _slotCount = 0;
    _baseMods = 0;
    if (!_device) return;
    IOHIDUserDeviceRef device = _device;
    _device = NULL;
    self.hidConnected = NO;
    IOHIDUserDeviceCancel(device);
}

- (void)stop {
    _wanted = NO;
    [self detachAxObserver];
    if (_tisObserver) [NSDistributedNotificationCenter.defaultCenter removeObserver:_tisObserver];
    if (_accessibilityObserver) [NSDistributedNotificationCenter.defaultCenter removeObserver:_accessibilityObserver];
    _tisObserver = nil;
    _accessibilityObserver = nil;
    if (_mouseMonitor) [NSEvent removeMonitor:_mouseMonitor];
    _mouseMonitor = nil;
    if (_focusPollTimer) [_focusPollTimer invalidate];
    _focusPollTimer = nil;
    if (_lastFocusedElem) CFRelease(_lastFocusedElem);
    _lastFocusedElem = NULL;
    _lastFocusPid = 0;
    [_releaseTimer invalidate];
    _releaseTimer = nil;
    [self clearAllKeys];
    [self closeDevice];
    if (_extKbdMgr) {
        IOHIDManagerUnscheduleFromRunLoop(_extKbdMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOHIDManagerClose(_extKbdMgr, kIOHIDOptionsTypeNone);
        CFRelease(_extKbdMgr);
        _extKbdMgr = NULL;
    }
    if (_coverInterest) IOObjectRelease(_coverInterest);
    if (_cover) IOObjectRelease(_cover);
    if (_coverMatches) IOObjectRelease(_coverMatches);
    if (_coverPort) IONotificationPortDestroy(_coverPort);
    _coverInterest = _cover = _coverMatches = 0;
    _coverPort = NULL;
    [_extKbds removeAllObjects];
    _coverAttached = NO;
    self.hasExternalKeyboard = NO;
    _lastEditable = _lastSecure = NO;
    _lastLoggedRole = nil;
    _clickAt = 0;
}

- (void)coverMatched:(io_iterator_t)iterator {
    for (io_service_t service; (service = IOIteratorNext(iterator));) {
        if (_cover) {
            IOObjectRelease(service);
            continue;
        }
        _cover = service;
        IOServiceAddInterestNotification(_coverPort, service, kIOGeneralInterest,
            onCoverChanged, (__bridge void *)self, &_coverInterest);
    }
    [self coverChanged:kIOMessageServicePropertyChange];
}

- (void)coverChanged:(natural_t)type {
    if (type == kIOMessageServiceIsTerminated) {
        if (_coverInterest) IOObjectRelease(_coverInterest);
        if (_cover) IOObjectRelease(_cover);
        _coverInterest = _cover = 0;
    } else if (type != kIOMessageServicePropertyChange) {
        return;
    }
    CFTypeRef value = _cover ? IORegistryEntryCreateCFProperty(_cover,
        CFSTR("erhai-keyboard-attached"), kCFAllocatorDefault, 0) : NULL;
    _coverAttached = value && CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value);
    if (value) CFRelease(value);
    [self refreshExternalKeyboardState];
}

- (void)addExtKbd:(IOHIDDeviceRef)dev {
    if (!isExternalKeyboard(dev)) return;
    [_extKbds addObject:[NSValue valueWithPointer:dev]];
    [self refreshExternalKeyboardState];
}

- (void)removeExtKbd:(IOHIDDeviceRef)dev {
    [_extKbds removeObject:[NSValue valueWithPointer:dev]];
    [self refreshExternalKeyboardState];
}

- (void)refreshExternalKeyboardState {
    BOOL has = _coverAttached || (_extKbds.count > 0);
    if (has != self.hasExternalKeyboard) {
        self.hasExternalKeyboard = has;
        if (self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(has);
        if (self.onStateChanged) self.onStateChanged();
    }
}

- (BOOL)sendReport:(const uint8_t *)bytes length:(CFIndex)length {
    if (!_device) return NO;
    IOReturn err = IOHIDUserDeviceHandleReportWithTimeStamp(_device, mach_absolute_time(), bytes, length);
    _lastReportErr = err;
    if (err == kIOReturnSuccess) {
        self.injectCount++;
        return YES;
    }
    fprintf(stderr, "ErhaiVKeyboard: HID report failed (%#x), recreating virtual device\n", (unsigned)err);
    [self closeDevice];
    if (self.onStateChanged) self.onStateChanged();
    [self scheduleDeviceRestart];
    return NO;
}

- (void)flushKeyState {
    uint8_t keys[6] = {0};
    uint8_t mods = _baseMods;
    for (size_t i = 0; i < _slotCount; ++i) {
        keys[i] = _slots[i].hid;
        mods |= _slots[i].extraMods;
    }
    [_releaseTimer invalidate];
    _releaseTimer = nil;
    uint8_t report[ERHAI_KEYBOARD_SIZE];
    erhai_keyboard_report(mods, keys, report);
    if ([self sendReport:report length:sizeof report] && (_slotCount || mods)) {
        // Preserve the prototype's lost-touch deadline without a permanent polling timer.
        __weak typeof(self) weakSelf = self;
        _releaseTimer = [NSTimer timerWithTimeInterval:3.5 repeats:NO block:^(NSTimer *timer) {
            (void)timer;
            [weakSelf clearAllKeys];
        }];
        [NSRunLoop.mainRunLoop addTimer:_releaseTimer forMode:NSRunLoopCommonModes];
    }
}

- (void)setBaseModifiers:(uint8_t)mods {
    if (_baseMods == mods) return;
    _baseMods = mods;
    [self flushKeyState];
}

- (void)pressHidKey:(uint8_t)hid extraMods:(uint8_t)extraMods {
    if (hid == VHID_NONE) return;
    for (size_t i = 0; i < _slotCount; ++i) {
        if (_slots[i].hid != hid) continue;
        if (!_slots[i].releasing) return;
        // Finish the previous quick tap's release first so two rapid taps remain distinct.
        memmove(&_slots[i], &_slots[i + 1], (_slotCount - i - 1) * sizeof(ActiveKeySlot));
        _slotCount -= 1;
        [self flushKeyState];
        break;
    }
    NSTimeInterval now = CACurrentMediaTime();
    if (_slotCount < 6) {
        _slots[_slotCount++] = (ActiveKeySlot){hid, extraMods, ++_slotGen, now, NO};
    } else {
        // Evict oldest slot on >6KRO.
        memmove(&_slots[0], &_slots[1], 5 * sizeof(ActiveKeySlot));
        _slots[5] = (ActiveKeySlot){hid, extraMods, ++_slotGen, now, NO};
    }
    [self flushKeyState];
}

- (void)releaseHidKey:(uint8_t)hid {
    if (hid == VHID_NONE) return;
    for (size_t i = 0; i < _slotCount; ++i) {
        if (_slots[i].hid != hid) continue;
        if (_slots[i].releasing) return;
        NSTimeInterval elapsed = CACurrentMediaTime() - _slots[i].pressedAt;
        if (elapsed >= kVKeyMinimumKeyHold) {
            memmove(&_slots[i], &_slots[i + 1], (_slotCount - i - 1) * sizeof(ActiveKeySlot));
            _slotCount -= 1;
            [self flushKeyState];
            return;
        }
        _slots[i].releasing = YES;
        uint64_t gen = _slots[i].gen;
        int64_t delayNs = (int64_t)((kVKeyMinimumKeyHold - elapsed) * NSEC_PER_SEC);
        __weak typeof(self) weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayNs), dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) s = weakSelf;
            if (!s) return;
            for (size_t j = 0; j < s->_slotCount; ++j) {
                if (s->_slots[j].gen == gen && s->_slots[j].hid == hid) {
                    memmove(&s->_slots[j], &s->_slots[j + 1], (s->_slotCount - j - 1) * sizeof(ActiveKeySlot));
                    s->_slotCount -= 1;
                    [s flushKeyState];
                    break;
                }
            }
        });
        return;
    }
}

- (void)tapHidKey:(uint8_t)hid extraMods:(uint8_t)extraMods {
    if (hid == VHID_NONE) return;
    [self pressHidKey:hid extraMods:extraMods];
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(28 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        [weakSelf releaseHidKey:hid];
    });
}

- (void)tapConsumer:(uint16_t)usage {
    if (!usage || usage > 0x3ff) return;
    uint8_t report[ERHAI_CONSUMER_SIZE];
    erhai_consumer_report(usage, report);
    if ([self sendReport:report length:sizeof report]) {
        __weak typeof(self) weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(28 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) s = weakSelf;
            if (!s || !s->_device) return;
            uint8_t release[ERHAI_CONSUMER_SIZE];
            erhai_consumer_report(0, release);
            [s sendReport:release length:sizeof release];
        });
    }
}

- (void)clearAllKeys {
    _baseMods = 0;
    _slotCount = 0;
    [self flushKeyState];
}

- (void)cycleInputSource {
    NSDictionary *filter = @{
        (__bridge NSString *)kTISPropertyInputSourceCategory: (__bridge NSString *)kTISCategoryKeyboardInputSource,
        (__bridge NSString *)kTISPropertyInputSourceIsSelectCapable: @YES,
        (__bridge NSString *)kTISPropertyInputSourceIsEnabled: @YES,
    };
    CFArrayRef rawList = TISCreateInputSourceList((__bridge CFDictionaryRef)filter, false);
    if (!rawList) return;
    NSMutableArray *sources = [NSMutableArray array];
    CFIndex rawCount = CFArrayGetCount(rawList);
    for (CFIndex i = 0; i < rawCount; ++i) {
        TISInputSourceRef item = (TISInputSourceRef)CFArrayGetValueAtIndex(rawList, i);
        CFStringRef typ = TISGetInputSourceProperty(item, kTISPropertyInputSourceType);
        if (typ && (CFStringCompare(typ, kTISTypeKeyboardLayout, 0) == kCFCompareEqualTo ||
                    CFStringCompare(typ, kTISTypeKeyboardInputMode, 0) == kCFCompareEqualTo)) {
            [sources addObject:(__bridge id)item];
        }
    }
    CFRelease(rawList);

    OSStatus err = noErr;
    if (sources.count > 1) {
        TISInputSourceRef cur = TISCopyCurrentKeyboardInputSource();
        CFStringRef curID = cur ? TISGetInputSourceProperty(cur, kTISPropertyInputSourceID) : NULL;
        NSUInteger curIdx = 0;
        if (curID) {
            for (NSUInteger i = 0; i < sources.count; ++i) {
                TISInputSourceRef item = (__bridge TISInputSourceRef)sources[i];
                CFStringRef itemID = TISGetInputSourceProperty(item, kTISPropertyInputSourceID);
                if (itemID && CFStringCompare(curID, itemID, 0) == kCFCompareEqualTo) {
                    curIdx = i;
                    break;
                }
            }
        }
        if (cur) CFRelease(cur);
        TISInputSourceRef next = (__bridge TISInputSourceRef)sources[(curIdx + 1) % sources.count];
        err = TISSelectInputSource(next);
        if (err != noErr) {
            fprintf(stderr, "ErhaiVKeyboard: TISSelectInputSource failed (%d), falling back to Ctrl+Space\n", (int)err);
            [self tapHidKey:VHID_SPACE extraMods:VKEY_MOD_LCTRL];
        }
    } else {
        fprintf(stderr, "ErhaiVKeyboard: only %lu enabled keyboard input source(s)\n", (unsigned long)sources.count);
    }

    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(40 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (s && s.onInputSourceChanged) {
            s.onInputSourceChanged([s currentInputSourceBadge]);
        }
    });
}

- (NSString *)currentInputSourceBadge {
    TISInputSourceRef cur = TISCopyCurrentKeyboardInputSource();
    if (!cur) return @"EN";
    CFStringRef sid = TISGetInputSourceProperty(cur, kTISPropertyInputSourceID);
    NSString *idStr = sid ? (__bridge NSString *)sid : @"";
    NSString *badge = @"EN";
    if ([idStr containsString:@"Pinyin"] || [idStr containsString:@"SCIM"] || [idStr containsString:@"TCIM"]) {
        badge = @"中";
    } else if ([idStr containsString:@"Kotoeri"] || [idStr containsString:@"Japanese"]) {
        badge = @"あ";
    } else if ([idStr containsString:@"Korean"] || [idStr containsString:@"Hangul"]) {
        badge = @"한";
    }
    CFRelease(cur);
    return badge;
}

static void onAxFocusChanged(AXObserverRef observer, AXUIElementRef element, CFStringRef notification, void *refcon) {
    (void)observer; (void)element;
    VKeyHidBridge *self = (__bridge VKeyHidBridge *)refcon;
    BOOL force = !(notification && CFEqual(notification, kAXSelectedTextChangedNotification));
    dispatch_async(dispatch_get_main_queue(), ^{
        [self evaluateFocusNowForce:force];
    });
}

static BOOL isSingleElementEditable(AXUIElementRef el, NSString **outRole) {
    if (!el) return NO;
    CFTypeRef role = NULL;
    NSString *roleStr = nil;
    if (AXUIElementCopyAttributeValue(el, kAXRoleAttribute, &role) == kAXErrorSuccess && role) {
        if (CFGetTypeID(role) == CFStringGetTypeID()) roleStr = [(__bridge NSString *)role copy];
    }
    if (outRole && !*outRole) *outRole = roleStr;
    BOOL editable = NO;
    if ([roleStr isEqualToString:@"AXTextField"] ||
        [roleStr isEqualToString:@"AXTextArea"] ||
        [roleStr isEqualToString:@"AXSearchField"] ||
        [roleStr isEqualToString:@"AXComboBox"]) {
        editable = YES;
    }
    if (!editable) {
        CFTypeRef sub = NULL;
        if (AXUIElementCopyAttributeValue(el, kAXSubroleAttribute, &sub) == kAXErrorSuccess && sub) {
            if (CFGetTypeID(sub) == CFStringGetTypeID()) {
                NSString *ss = (__bridge NSString *)sub;
                if ([ss isEqualToString:@"AXSearchField"] ||
                    [ss isEqualToString:@"AXSecureTextField"] ||
                    [ss isEqualToString:@"AXTextInput"]) {
                    editable = YES;
                }
            }
            CFRelease(sub);
        }
    }
    if (!editable) {
        CFTypeRef ed = NULL;
        if (AXUIElementCopyAttributeValue(el, CFSTR("AXEditable"), &ed) == kAXErrorSuccess && ed) {
            if (CFGetTypeID(ed) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)ed)) {
                editable = YES;
            }
            CFRelease(ed);
        }
    }
    if (!editable && roleStr &&
        ![roleStr isEqualToString:@"AXSlider"] &&
        ![roleStr isEqualToString:@"AXCheckBox"] &&
        ![roleStr isEqualToString:@"AXRadioButton"] &&
        ![roleStr isEqualToString:@"AXPopUpButton"] &&
        ![roleStr isEqualToString:@"AXScrollBar"] &&
        ![roleStr isEqualToString:@"AXSplitGroup"] &&
        ![roleStr isEqualToString:@"AXSplitter"] &&
        ![roleStr isEqualToString:@"AXWebArea"]) {
        Boolean settable = false;
        if (AXUIElementIsAttributeSettable(el, kAXValueAttribute, &settable) == kAXErrorSuccess && settable) {
            editable = YES;
        }
        if (!editable &&
            AXUIElementIsAttributeSettable(el, kAXSelectedTextRangeAttribute, &settable) == kAXErrorSuccess &&
            settable &&
            ([roleStr isEqualToString:@"AXGroup"] || [roleStr isEqualToString:@"AXStaticText"] ||
             [roleStr isEqualToString:@"AXUnknown"])) {
            editable = YES;
        }
    }
    if (role) CFRelease(role);
    return editable;
}

static BOOL isElementEditable(AXUIElementRef el, NSString **outRole) {
    if (!el) return NO;
    // Walk up at most 3 ancestors to catch contenteditable wrappers (e.g. Safari/Chrome/Electron).
    AXUIElementRef cur = el;
    CFRetain(cur);
    BOOL result = NO;
    for (int depth = 0; depth < 4 && cur; ++depth) {
        if (isSingleElementEditable(cur, depth == 0 ? outRole : NULL)) {
            result = YES;
            break;
        }
        CFTypeRef parent = NULL;
        if (AXUIElementCopyAttributeValue(cur, kAXParentAttribute, &parent) != kAXErrorSuccess || !parent) {
            break;
        }
        CFRelease(cur);
        cur = (AXUIElementRef)parent;
    }
    if (cur) CFRelease(cur);
    return result;
}

// Both AX and CGEvent use global coordinates with a top-left origin.
// Recheck after focus settles. A browser can hit a child or a wrapper
// while its focused text control already exposes the correct bounds.
static BOOL clickedField(CGPoint point, AXUIElementRef focused, BOOL secure) {
    if (!focused && !secure) return NO;
    if (focused) {
        CFTypeRef pos = NULL, size = NULL;
        CGRect rect = CGRectZero;
        BOOL known = AXUIElementCopyAttributeValue(focused, kAXPositionAttribute, &pos) == kAXErrorSuccess &&
            pos && CFGetTypeID(pos) == AXValueGetTypeID() &&
            AXValueGetValue((AXValueRef)pos, kAXValueCGPointType, &rect.origin) &&
            AXUIElementCopyAttributeValue(focused, kAXSizeAttribute, &size) == kAXErrorSuccess &&
            size && CFGetTypeID(size) == AXValueGetTypeID() &&
            AXValueGetValue((AXValueRef)size, kAXValueCGSizeType, &rect.size);
        if (pos) CFRelease(pos);
        if (size) CFRelease(size);
        if (known && !CGRectIsEmpty(rect)) return CGRectContainsPoint(rect, point);
    }
    AXUIElementRef sys = AXUIElementCreateSystemWide(), hit = NULL;
    if (!sys) return NO;
    AXError err = AXUIElementCopyElementAtPosition(sys, point.x, point.y, &hit);
    CFRelease(sys);
    if (err != kAXErrorSuccess || !hit) return NO;
    BOOL matched = (focused && CFEqual(hit, focused)) || isElementEditable(hit, NULL);
    CFRelease(hit);
    return matched;
}

- (void)requestAccessibilityPermission {
    NSDictionary *opts = @{(__bridge NSString *)kAXTrustedCheckOptionPrompt: @YES};
    BOOL trusted = AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    if (trusted != self.accessibilityTrusted) {
        self.accessibilityTrusted = trusted;
        if (self.onStateChanged) self.onStateChanged();
    }
    if (trusted) {
        [self refreshFrontmostAppForced:YES];
    } else {
        NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
        if (url) [NSWorkspace.sharedWorkspace openURL:url];
    }
}

- (void)refreshFrontmostApp {
    [self refreshFrontmostAppForced:YES];
}

- (void)refreshFrontmostAppForced:(BOOL)force {
    if (!_device) return;
    BOOL trusted = AXIsProcessTrusted();
    if (trusted != self.accessibilityTrusted) {
        self.accessibilityTrusted = trusted;
        if (self.onStateChanged) self.onStateChanged();
    }
    if (!trusted) {
        [self detachAxObserver];
        [self evaluateFocusNowForce:force];
        return;
    }
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    pid_t pid = front ? front.processIdentifier : 0;
    if (pid <= 0 || pid == getpid()) {
        [self evaluateFocusNowForce:force];
        return;
    }
    if (pid != _axPid) {
        [self detachAxObserver];
        AXObserverRef obs = NULL;
        if (AXObserverCreate(pid, onAxFocusChanged, &obs) == kAXErrorSuccess && obs) {
            AXUIElementRef appEl = AXUIElementCreateApplication(pid);
            if (appEl) {
                // Ask Chromium/Electron/WebKit apps to populate their AX tree (public AX attribute).
                AXUIElementSetAttributeValue(appEl, CFSTR("AXManualAccessibility"), kCFBooleanTrue);
                AXUIElementSetAttributeValue(appEl, CFSTR("AXEnhancedUserInterface"), kCFBooleanTrue);
                AXObserverAddNotification(obs, appEl, kAXFocusedUIElementChangedNotification, (__bridge void *)self);
                AXObserverAddNotification(obs, appEl, kAXFocusedWindowChangedNotification, (__bridge void *)self);
                AXObserverAddNotification(obs, appEl, kAXApplicationActivatedNotification, (__bridge void *)self);
                AXObserverAddNotification(obs, appEl, kAXSelectedTextChangedNotification, (__bridge void *)self);
                CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), kCFRunLoopDefaultMode);
                _axObserver = obs;
                _axAppElem = appEl;
                _axPid = pid;
            } else {
                CFRelease(obs);
            }
        }
    }
    [self evaluateFocusNowForce:force];
}

- (void)evaluateFocusNow {
    [self evaluateFocusNowForce:NO];
}

- (void)evaluateFocusNowForce:(BOOL)force {
    if (!_device) return;
    BOOL trusted = AXIsProcessTrusted();
    if (trusted != self.accessibilityTrusted) {
        self.accessibilityTrusted = trusted;
        if (self.onStateChanged) self.onStateChanged();
    }
    BOOL secure = IsSecureEventInputEnabled();
    BOOL editable = secure;
    NSString *roleStr = nil;
    AXUIElementRef focused = NULL;
    if (!editable && trusted) {
        AXUIElementRef sys = AXUIElementCreateSystemWide();
        if (sys) {
            CFTypeRef f = NULL;
            if (AXUIElementCopyAttributeValue(sys, kAXFocusedUIElementAttribute, &f) == kAXErrorSuccess && f) {
                focused = (AXUIElementRef)f;
            }
            CFRelease(sys);
        }
        if (!focused && _axAppElem) {
            CFTypeRef f = NULL;
            if (AXUIElementCopyAttributeValue(_axAppElem, kAXFocusedUIElementAttribute, &f) == kAXErrorSuccess && f) {
                focused = (AXUIElementRef)f;
            }
        }
        if (focused) {
            editable = isElementEditable(focused, &roleStr);
        }
    }

    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    pid_t pid = front ? front.processIdentifier : 0;
    BOOL focusChanged = NO;
    if (focused) {
        BOOL sameElement = _lastFocusedElem && CFEqual(_lastFocusedElem, focused);
        if (!sameElement || pid != _lastFocusPid) focusChanged = YES;
        if (_lastFocusedElem) CFRelease(_lastFocusedElem);
        _lastFocusedElem = (AXUIElementRef)CFRetain(focused);
        _lastFocusPid = pid;
        CFRelease(focused);
    } else if (_lastFocusedElem) {
        CFRelease(_lastFocusedElem);
        _lastFocusedElem = NULL;
        _lastFocusPid = 0;
        focusChanged = YES;
    } else if (pid != _lastFocusPid) {
        _lastFocusPid = pid;
        focusChanged = YES;
    }

    BOOL roleChanged = !((roleStr == nil && _lastLoggedRole == nil) ||
                         (roleStr && _lastLoggedRole && [roleStr isEqualToString:_lastLoggedRole]));
    if (roleChanged || editable != _lastEditable || secure != _lastSecure || focusChanged) {
        _lastLoggedRole = roleStr;
        fprintf(stderr, "ErhaiVKeyboard: focus role=%s editable=%d secure=%d focusChanged=%d\n",
                roleStr ? roleStr.UTF8String : "(none)", editable ? 1 : 0, secure ? 1 : 0,
                focusChanged ? 1 : 0);
    }
    BOOL userClicked = editable && trusted && _clickAt > 0 &&
                       CACurrentMediaTime() - _clickAt < 0.75 &&
                       clickedField(_clickPoint, _lastFocusedElem, secure);
    if (userClicked) _clickAt = 0;
    BOOL changed = userClicked || (editable != _lastEditable) || (secure != _lastSecure) ||
                   focusChanged || (force && editable);
    _lastEditable = editable;
    _lastSecure = secure;
    if (changed && self.onEditableFocusChanged) {
        self.onEditableFocusChanged(editable, secure, userClicked);
    }
}

@end
