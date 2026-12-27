// SPDX-License-Identifier: BSD-2-Clause-Patent
// SkyLight overlay space used to present panels above the login/lock UI.
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface VKeyOverlaySpace : NSObject

@property (nonatomic, readonly) BOOL active;

- (BOOL)activateWithWindows:(NSArray<NSNumber *> *)windowNumbers;
- (void)addWindows:(NSArray<NSNumber *> *)windowNumbers;
- (void)deactivateWithWindows:(NSArray<NSNumber *> *)windowNumbers;

@end

NS_ASSUME_NONNULL_END
