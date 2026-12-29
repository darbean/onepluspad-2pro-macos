// SPDX-License-Identifier: BSD-2-Clause-Patent
// Manages non-activating Liquid Glass keyboard panels (Docked, Floating, Split),
// key callout popup, and floating summon capsule.
#import <AppKit/AppKit.h>
#import "VKeyHidBridge.h"
#import "VKeyTypes.h"

NS_ASSUME_NONNULL_BEGIN

@interface VKeyPanelController : NSObject

@property (nonatomic, readonly) BOOL visible;
@property (nonatomic) VKeyMode mode;
@property (nonatomic) VKeyTheme theme;
@property (nonatomic) VKeyLayer layerKind;
@property (nonatomic) VKeyShortcutPage shortcutPage;
@property (nonatomic) BOOL showCapsuleWhenHidden;
@property (nonatomic) BOOL keySoundEnabled;
@property (nonatomic, copy, nullable) void (^onSettingsChanged)(void);

- (instancetype)initWithBridge:(VKeyHidBridge *)bridge;

- (void)show;
- (void)clearKeys;
- (void)hideManual:(BOOL)manual;
- (void)toggle;
- (void)cycleMode;
- (void)raiseIfVisible;
- (void)updateInputBadge:(NSString *)badge;
- (void)handleScreenParametersChanged;
- (void)handleEditableFocus:(BOOL)editable secure:(BOOL)secure autoPopupEnabled:(BOOL)autoPopup newFocus:(BOOL)newFocus;
- (void)handleExternalKeyboard:(BOOL)connected silenceEnabled:(BOOL)silence;
- (void)setLoginPresentation:(BOOL)login;
- (void)refreshLoginOverlay;
- (void)teardown;

@end

NS_ASSUME_NONNULL_END
