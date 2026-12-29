// SPDX-License-Identifier: BSD-2-Clause-Patent
// ErhaiVKeyboard entry point and menu bar controller.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <unistd.h>
#import "VKeyHidBridge.h"
#import "VKeyPanelController.h"
#import "../osk/ScreenshotKeys.h"

static BOOL sessionDictionaryBool(CFDictionaryRef dictionary, CFStringRef key) {
    if (!dictionary) return NO;
    CFTypeRef value = CFDictionaryGetValue(dictionary, key);
    if (!value) return NO;
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
        return CFBooleanGetValue((CFBooleanRef)value) ? YES : NO;
    }
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        int number = 0;
        if (CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &number)) return number != 0 ? YES : NO;
    }
    return NO;
}

static BOOL screenIsLocked(void) {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session) return NO;
    const BOOL locked = sessionDictionaryBool(session, CFSTR("CGSSessionScreenIsLocked"));
    CFRelease(session);
    return locked;
}

@interface VKeyAppDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@end

@implementation VKeyAppDelegate {
    VKeyHidBridge *_bridge;
    VKeyPanelController *_panels;
    NSStatusItem *_statusItem;
    NSMenu *_menu;
    BOOL _autoPopup;
    BOOL _silenceOnExternal;
    BOOL _sessionActive;
    BOOL _loginWindowSession;
    BOOL _screenLocked;
    BOOL _displayAsleep;
    NSUInteger _presentationGeneration;
    id _screenObserver;
    id _themeObserver;
    id _appActivateObserver;
    id _spaceObserver;
    id _sessionActiveObserver;
    id _sessionInactiveObserver;
    id _screenLockObserver;
    id _screenUnlockObserver;
    id _willSleepObserver;
    id _didWakeObserver;
    id _screensSleepObserver;
    id _screensWakeObserver;
}

- (BOOL)presentationActive {
    return _loginWindowSession || _screenLocked;
}

- (void)cancelPresentationReassert {
    _presentationGeneration++;
}

- (void)refreshLockKeyboard {
    if (![self presentationActive] || _displayAsleep) return;
    if (!_bridge.hidConnected) return;
    if (_bridge.hasExternalKeyboard && _silenceOnExternal) return;
    [_panels handleEditableFocus:YES secure:YES autoPopupEnabled:YES newFocus:YES];
}

- (void)schedulePresentationReassert {
    [self cancelPresentationReassert];
    if (_displayAsleep || ![self presentationActive]) return;
    const NSUInteger generation = _presentationGeneration;
    const int64_t delaysMs[3] = {150, 500, 1200};
    __weak typeof(self) weakSelf = self;
    for (int i = 0; i < 3; ++i) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delaysMs[i] * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) s = weakSelf;
            if (!s || s->_displayAsleep || s->_presentationGeneration != generation || ![s presentationActive]) return;
            [s->_panels refreshLoginOverlay];
            [s refreshLockKeyboard];
        });
    }
}

- (void)updatePresentation {
    const BOOL presentation = [self presentationActive];
    [_panels setLoginPresentation:presentation];
    if (_displayAsleep || !_sessionActive) {
        [self cancelPresentationReassert];
        [_bridge stop];
        [_panels teardown];
        [self rebuildMenu];
        return;
    }
    if (presentation) {
        [_bridge start];
        [_panels handleExternalKeyboard:_bridge.hasExternalKeyboard silenceEnabled:_silenceOnExternal];
        [self refreshLockKeyboard];
        [self schedulePresentationReassert];
    } else {
        [self cancelPresentationReassert];
        [_bridge start];
        [_panels handleExternalKeyboard:_bridge.hasExternalKeyboard silenceEnabled:_silenceOnExternal];
        [_bridge refreshFrontmostApp];
    }
    [self rebuildMenu];
}

- (void)handleDisplaySleep {
    _displayAsleep = YES;
    [self cancelPresentationReassert];
    [_bridge stop];
    [_panels teardown];
    [self rebuildMenu];
}

- (void)handleDisplayWake {
    _displayAsleep = NO;
    _screenLocked = screenIsLocked();
    [self updatePresentation];
}

- (void)handleScreenshotKeys {
    if (!_sessionActive || _displayAsleep || !_bridge.hidConnected) return;
    // The IOKit message can precede the lock notification. LoginWindow may have no session dictionary.
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    const BOOL onConsole = session ? sessionDictionaryBool(session, kCGSessionOnConsoleKey) : _loginWindowSession;
    const BOOL locked = _screenLocked || sessionDictionaryBool(session, CFSTR("CGSSessionScreenIsLocked"));
    const BOOL loginDone = sessionDictionaryBool(session, kCGSessionLoginDoneKey);
    if (session) CFRelease(session);
    switch (vkey_button_action(onConsole, _loginWindowSession, locked, loginDone)) {
        case VKeyButtonsIgnore:
            return;
        case VKeyButtonsShow:
            if (locked && !_screenLocked) {
                _screenLocked = YES;
                [self updatePresentation];
            }
            if (_panels.visible) [_panels raiseIfVisible];
            else [_panels show];
            return;
        case VKeyButtonsScreenshot:
            [_panels clearKeys];
            [_bridge sendScreenshotShortcut];
            return;
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    _sessionActive = YES;
    _displayAsleep = NO;
    _loginWindowSession = getuid() == 0;  // launchd runs the LoginWindow agent as root.
    _screenLocked = screenIsLocked();
    NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
    _autoPopup = [ud objectForKey:@"VKeyAutoPopup"] ? [ud boolForKey:@"VKeyAutoPopup"] : YES;
    _silenceOnExternal = [ud objectForKey:@"VKeySilenceExternal"] ? [ud boolForKey:@"VKeySilenceExternal"] : YES;

    _bridge = [VKeyHidBridge new];
    _panels = [[VKeyPanelController alloc] initWithBridge:_bridge];

    __weak typeof(self) weakSelf = self;
    watchScreenshotKeys(^{ [weakSelf handleScreenshotKeys]; });
    _bridge.onStateChanged = ^ {
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        [s rebuildMenu];
        if ([s presentationActive]) [s refreshLockKeyboard];
    };
    _bridge.onExternalKeyboardChanged = ^(BOOL connected) {
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        [s->_panels handleExternalKeyboard:connected silenceEnabled:s->_silenceOnExternal];
        if ([s presentationActive]) [s refreshLockKeyboard];
    };
    _bridge.onEditableFocusChanged = ^(BOOL editable, BOOL secure, BOOL newFocus) {
        __strong typeof(weakSelf) s = weakSelf;
        if (s) [s->_panels handleEditableFocus:editable secure:secure autoPopupEnabled:s->_autoPopup newFocus:newFocus];
    };
    _bridge.onInputSourceChanged = ^(NSString *badge) {
        __strong typeof(weakSelf) s = weakSelf;
        if (s) [s->_panels updateInputBadge:badge];
    };
    _panels.onSettingsChanged = ^ {
        [weakSelf rebuildMenu];
    };

    if (!_loginWindowSession) {
        _statusItem = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
        NSStatusBarButton *btn = _statusItem.button;
        if (btn) {
            NSImage *img = [NSImage imageWithSystemSymbolName:@"keyboard" accessibilityDescription:@"虚拟键盘"];
            if (img) {
                img.template = YES;
                btn.image = img;
            } else {
                btn.title = @"KB";
            }
        }
        _menu = [[NSMenu alloc] initWithTitle:@"ErhaiVKeyboard"];
        _menu.delegate = self;
        _statusItem.menu = _menu;
    }

    _screenObserver = [NSNotificationCenter.defaultCenter
        addObserverForName:NSApplicationDidChangeScreenParametersNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification * _Nonnull n) {
        (void)n;
        __strong typeof(weakSelf) s = weakSelf;
        if (s) [s->_panels handleScreenParametersChanged];
    }];

    _themeObserver = [NSDistributedNotificationCenter.defaultCenter
        addObserverForName:@"AppleInterfaceThemeChangedNotification"
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification * _Nonnull n) {
        (void)n;
        __strong typeof(weakSelf) s = weakSelf;
        if (s) [s->_panels handleScreenParametersChanged];
    }];

    NSNotificationCenter *wsNC = NSWorkspace.sharedWorkspace.notificationCenter;
    _sessionActiveObserver = [wsNC addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (!s) return;
            s->_sessionActive = YES;
            s->_screenLocked = screenIsLocked();
            [s updatePresentation];
        }];
    _sessionInactiveObserver = [wsNC addObserverForName:NSWorkspaceSessionDidResignActiveNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (!s) return;
            s->_sessionActive = NO;
            [s updatePresentation];
        }];
    _screenLockObserver = [NSDistributedNotificationCenter.defaultCenter
        addObserverForName:@"com.apple.screenIsLocked" object:nil queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (!s || s->_screenLocked) return;
            s->_screenLocked = YES;
            [s updatePresentation];
        }];
    _screenUnlockObserver = [NSDistributedNotificationCenter.defaultCenter
        addObserverForName:@"com.apple.screenIsUnlocked" object:nil queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (!s) return;
            s->_screenLocked = NO;
            [s updatePresentation];
        }];
    _willSleepObserver = [wsNC addObserverForName:NSWorkspaceWillSleepNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (s) [s handleDisplaySleep];
        }];
    _screensSleepObserver = [wsNC addObserverForName:NSWorkspaceScreensDidSleepNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (s) [s handleDisplaySleep];
        }];
    _didWakeObserver = [wsNC addObserverForName:NSWorkspaceDidWakeNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (s) [s handleDisplayWake];
        }];
    _screensWakeObserver = [wsNC addObserverForName:NSWorkspaceScreensDidWakeNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            (void)n;
            __strong typeof(weakSelf) s = weakSelf;
            if (s) [s handleDisplayWake];
        }];
    _appActivateObserver = [wsNC addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                             object:nil
                                              queue:[NSOperationQueue mainQueue]
                                         usingBlock:^(NSNotification * _Nonnull n) {
        (void)n;
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        if ([s presentationActive]) {
            [s refreshLockKeyboard];
            return;
        }
        [s->_panels raiseIfVisible];
        [s->_bridge refreshFrontmostApp];
    }];
    _spaceObserver = [wsNC addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                       object:nil
                                        queue:[NSOperationQueue mainQueue]
                                   usingBlock:^(NSNotification * _Nonnull n) {
        (void)n;
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        if ([s presentationActive]) [s->_panels refreshLoginOverlay];
        else [s->_panels raiseIfVisible];
    }];

    [self updatePresentation];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return NO;
}

- (void)applicationWillTerminate:(NSNotification *)note {
    (void)note;
    [self cancelPresentationReassert];
    if (_screenObserver) [NSNotificationCenter.defaultCenter removeObserver:_screenObserver];
    if (_themeObserver) [NSDistributedNotificationCenter.defaultCenter removeObserver:_themeObserver];
    NSNotificationCenter *wsNC = NSWorkspace.sharedWorkspace.notificationCenter;
    if (_appActivateObserver) [wsNC removeObserver:_appActivateObserver];
    if (_spaceObserver) [wsNC removeObserver:_spaceObserver];
    if (_sessionInactiveObserver) [wsNC removeObserver:_sessionInactiveObserver];
    if (_sessionActiveObserver) [wsNC removeObserver:_sessionActiveObserver];
    if (_screenLockObserver) [NSDistributedNotificationCenter.defaultCenter removeObserver:_screenLockObserver];
    if (_screenUnlockObserver) [NSDistributedNotificationCenter.defaultCenter removeObserver:_screenUnlockObserver];
    if (_willSleepObserver) [wsNC removeObserver:_willSleepObserver];
    if (_didWakeObserver) [wsNC removeObserver:_didWakeObserver];
    if (_screensSleepObserver) [wsNC removeObserver:_screensSleepObserver];
    if (_screensWakeObserver) [wsNC removeObserver:_screensWakeObserver];
    [_bridge stop];
    [_panels teardown];
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    (void)menu;
    [self rebuildMenu];
}

- (NSMenuItem *)item:(NSString *)title action:(nullable SEL)sel tag:(NSInteger)tag state:(BOOL)on {
    NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:sel keyEquivalent:@""];
    it.target = sel ? self : nil;
    it.tag = tag;
    it.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    it.enabled = (sel != NULL);
    return it;
}

- (void)rebuildMenu {
    if (!_menu) return;
    [_menu removeAllItems];
    [_menu addItem:[self item:(_panels.visible ? @"隐藏虚拟键盘" : @"显示虚拟键盘")
                       action:@selector(toggleKeyboard:) tag:0 state:NO]];
    [_menu addItem:[NSMenuItem separatorItem]];

    [_menu addItem:[self item:@"停靠全宽 (Docked)" action:@selector(selectMode:)
                          tag:VKeyModeDocked state:(_panels.mode == VKeyModeDocked)]];
    [_menu addItem:[self item:@"悬浮迷你 (Floating)" action:@selector(selectMode:)
                          tag:VKeyModeFloating state:(_panels.mode == VKeyModeFloating)]];
    [_menu addItem:[self item:@"分隔键盘 (Split)" action:@selector(selectMode:)
                          tag:VKeyModeSplit state:(_panels.mode == VKeyModeSplit)]];
    [_menu addItem:[NSMenuItem separatorItem]];

    [_menu addItem:[self item:@"外观：跟随系统" action:@selector(selectTheme:)
                          tag:VKeyThemeAuto state:(_panels.theme == VKeyThemeAuto)]];
    [_menu addItem:[self item:@"外观：浅色玻璃" action:@selector(selectTheme:)
                          tag:VKeyThemeLight state:(_panels.theme == VKeyThemeLight)]];
    [_menu addItem:[self item:@"外观：深色玻璃" action:@selector(selectTheme:)
                          tag:VKeyThemeDark state:(_panels.theme == VKeyThemeDark)]];
    [_menu addItem:[NSMenuItem separatorItem]];

    [_menu addItem:[self item:@"输入时自动弹出" action:@selector(toggleAutoPopup:) tag:0 state:_autoPopup]];
    [_menu addItem:[self item:@"按键音效（可选）" action:@selector(toggleKeySound:) tag:0 state:_panels.keySoundEnabled]];
    if (!_bridge.accessibilityTrusted) {
        [_menu addItem:[self item:@"授权辅助功能（开启自动弹出）…" action:@selector(requestAX:) tag:0 state:NO]];
    }
    [_menu addItem:[self item:@"隐藏时显示右下角呼出胶囊" action:@selector(toggleCapsule:)
                          tag:0 state:_panels.showCapsuleWhenHidden]];
    [_menu addItem:[self item:@"连接实体键盘时自动关闭" action:@selector(toggleSilence:)
                          tag:0 state:_silenceOnExternal]];
    [_menu addItem:[NSMenuItem separatorItem]];

    [_menu addItem:[self item:_bridge.statusSummary action:NULL tag:0 state:NO]];
    [_menu addItem:[self item:(_bridge.hasExternalKeyboard ? @"实体键盘：已连接" : @"实体键盘：未连接")
                       action:NULL tag:0 state:NO]];
    if (_bridge.accessibilityTrusted) {
        [_menu addItem:[self item:@"辅助功能：已授权" action:NULL tag:0 state:NO]];
    }
    [_menu addItem:[self item:@"重置卡键" action:@selector(clearKeys:) tag:0 state:NO]];
    [_menu addItem:[NSMenuItem separatorItem]];
    [_menu addItem:[self item:@"退出 ErhaiVKeyboard" action:@selector(terminateApp:) tag:0 state:NO]];
}

- (void)toggleKeyboard:(id)sender { (void)sender; [_panels toggle]; }
- (void)selectMode:(NSMenuItem *)sender { _panels.mode = (VKeyMode)sender.tag; }
- (void)selectTheme:(NSMenuItem *)sender { _panels.theme = (VKeyTheme)sender.tag; }
- (void)toggleAutoPopup:(id)sender {
    (void)sender;
    _autoPopup = !_autoPopup;
    [NSUserDefaults.standardUserDefaults setBool:_autoPopup forKey:@"VKeyAutoPopup"];
    if (_autoPopup) [_bridge refreshFrontmostApp];
    [self rebuildMenu];
}
- (void)toggleKeySound:(id)sender {
    (void)sender;
    _panels.keySoundEnabled = !_panels.keySoundEnabled;
    [self rebuildMenu];
}
- (void)toggleCapsule:(id)sender {
    (void)sender;
    _panels.showCapsuleWhenHidden = !_panels.showCapsuleWhenHidden;
}
- (void)toggleSilence:(id)sender {
    (void)sender;
    _silenceOnExternal = !_silenceOnExternal;
    [NSUserDefaults.standardUserDefaults setBool:_silenceOnExternal forKey:@"VKeySilenceExternal"];
    [_panels handleExternalKeyboard:_bridge.hasExternalKeyboard silenceEnabled:_silenceOnExternal];
}
- (void)requestAX:(id)sender { (void)sender; [_bridge requestAccessibilityPermission]; }
- (void)clearKeys:(id)sender { (void)sender; [_panels clearKeys]; }
- (void)terminateApp:(id)sender { (void)sender; [NSApp terminate:nil]; }

@end

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        static VKeyAppDelegate *delegate;  // NSApplication does not retain its delegate.
        delegate = [VKeyAppDelegate new];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
