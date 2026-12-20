// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "VKeyView.h"
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <string.h>

@interface VKeyTouchRec : NSObject
@property (nonatomic) int keyIndex;
@property (nonatomic) VKeySpec spec;
@property (nonatomic) NSRect keyRect;
@property (nonatomic) NSPoint startPt;
@property (nonatomic) NSPoint lastPt;
@property (nonatomic) NSPoint lastScreenPt;
@property (nonatomic) NSTimeInterval startTime;
@property (nonatomic) BOOL flicked;
@property (nonatomic) NSUInteger layoutGen;
@property (nonatomic) BOOL isDraggingWindow;
@property (nonatomic) VKeyResizeEdge resizeEdges;
@property (nonatomic) BOOL trackpadMode;
@property (nonatomic) CGFloat accumX;
@property (nonatomic) CGFloat accumY;
@property (nonatomic, strong, nullable) NSTimer *repeatTimer;
@property (nonatomic, strong, nullable) NSTimer *holdTimer;
@end

@implementation VKeyTouchRec
- (void)invalidateTimers {
    [self.repeatTimer invalidate];
    self.repeatTimer = nil;
    [self.holdTimer invalidate];
    self.holdTimer = nil;
}
- (void)dealloc {
    [self invalidateTimers];
}
@end

typedef struct {
    BOOL down;
    NSTimeInterval downTime;
    BOOL releasing;
    NSTimeInterval releaseTime;
    BOOL flicked;
} VKeyAnimState;

static const NSTimeInterval kVKeyPressAnim = 0.075;
static const NSTimeInterval kVKeyReleaseAnim = 0.24;
static const NSTimeInterval kVKeyCalloutLifetime = 0.22;

static CGFloat vkeyClamp01(CGFloat v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static CGFloat vkeyEaseOutCubic(CGFloat t) {
    t = vkeyClamp01(t);
    CGFloat u = 1.0 - t;
    return 1.0 - u * u * u;
}

static CGFloat vkeyEaseOutBack(CGFloat t) {
    t = vkeyClamp01(t);
    const CGFloat c1 = 1.70158;
    const CGFloat c3 = c1 + 1.0;
    CGFloat u = t - 1.0;
    return 1.0 + c3 * u * u * u + c1 * u * u;
}

static NSColor *vkeyMixColor(NSColor *a, NSColor *b, CGFloat t) {
    if (t <= 0.001) return a;
    if (t >= 0.999) return b;
    return [a blendedColorWithFraction:t ofColor:b] ?: b;
}

@interface VKeyView () {
    VKeyLayout _layout;
    NSMutableDictionary<id<NSCopying>, VKeyTouchRec *> *_touches;
    NSTimeInterval _lastDirectTouchTime;
    BOOL _anyTrackpadMode;
    NSUInteger _layoutGen;
    NSTimer *_animTimer;
    VKeyAnimState _keyAnims[VKEY_MAX_KEYS];
    BOOL _hasKeyFlash;
    int _flashKeyIndex;
    NSRect _flashKeyRect;
    BOOL _flashFlicked;
    NSUInteger _flashLayoutGen;
    NSTimeInterval _flashStartTime;
    NSString *_flashLabel;
}
- (void)ensureAnimTimer;
- (void)animTick:(NSTimer *)timer;
- (BOOL)hasRunningAnimationsAt:(NSTimeInterval)now;
@end

static NSString *const kMouseTouchKey = @"__mouse__";

@implementation VKeyView

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _touches = [NSMutableDictionary dictionary];
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
        self.wantsRestingTouches = NO;
        self.wantsLayer = YES;
        self.layer.backgroundColor = NSColor.clearColor.CGColor;
    }
    return self;
}

- (void)dealloc {
    [_animTimer invalidate];
}

- (BOOL)isFlipped {
    return YES;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return YES;
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self rebuildLayout];
}

- (void)rebuildLayout {
    NSRect b = self.bounds;
    float w = (float)b.size.width;
    float h = (float)(b.size.height - self.handleHeight);
    if (h < 20.0f) h = 20.0f;
    float padX = self.mode == VKeyModeDocked ? 10.0f : (self.mode == VKeyModeFloating ? 11.0f : 7.0f);
    float padY = self.mode == VKeyModeDocked ? 8.0f : (self.mode == VKeyModeFloating ? 10.0f : 6.0f);
    float gapX = self.mode == VKeyModeDocked ? 6.0f : 4.5f;
    float gapY = self.mode == VKeyModeDocked ? 6.5f : 5.0f;
    vkey_build_layout(self.mode, self.side, self.layerKind, self.shortcutPage,
                      w, h, padX, padY, gapX, gapY, &_layout);
    for (size_t i = 0; i < _layout.count; ++i) {
        _layout.items[i].y += (float)self.handleHeight;
    }
    _layoutGen++;
    [self clearKeyFlash];
    memset(_keyAnims, 0, sizeof(_keyAnims));
    [_animTimer invalidate];
    _animTimer = nil;
    [self setNeedsDisplay:YES];
}

- (void)clearKeyFlash {
    _hasKeyFlash = NO;
    _flashKeyIndex = -1;
    _flashLabel = nil;
}

- (void)ensureAnimTimer {
    if (_animTimer) return;
    __weak typeof(self) weakSelf = self;
    NSTimer *timer = [NSTimer timerWithTimeInterval:1.0 / 60.0 repeats:YES block:^(NSTimer *t) {
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        [s animTick:t];
    }];
    timer.tolerance = 0.002;
    [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];
    _animTimer = timer;
}

- (BOOL)hasRunningAnimationsAt:(NSTimeInterval)now {
    size_t count = MIN(_layout.count, (size_t)VKEY_MAX_KEYS);
    for (size_t i = 0; i < count; ++i) {
        VKeyAnimState st = _keyAnims[i];
        if (st.down && (now - st.downTime) < kVKeyPressAnim) return YES;
        if (st.releasing && (now - st.releaseTime) < kVKeyReleaseAnim) return YES;
    }
    if (_hasKeyFlash && _flashLayoutGen == _layoutGen &&
        (now - _flashStartTime) < kVKeyCalloutLifetime) return YES;
    for (VKeyTouchRec *rec in _touches.allValues) {
        if (!rec.isDraggingWindow && rec.resizeEdges == VKeyResizeEdgeNone &&
            rec.keyIndex >= 0 && rec.layoutGen == _layoutGen &&
            (now - rec.startTime) < 0.09) return YES;
    }
    return NO;
}

- (void)animTick:(NSTimer *)timer {
    NSTimeInterval now = CACurrentMediaTime();
    if (![self hasRunningAnimationsAt:now]) {
        [timer invalidate];
        if (_animTimer == timer) _animTimer = nil;
        if (_hasKeyFlash && (now - _flashStartTime) >= kVKeyCalloutLifetime) {
            _hasKeyFlash = NO;
            _flashLabel = nil;
        }
    }
    [self setNeedsDisplay:YES];
}

- (BOOL)isKeyFlashing:(int)index {
    if (!_hasKeyFlash || _flashLayoutGen != _layoutGen || _flashKeyIndex != index) return NO;
    return (CACurrentMediaTime() - _flashStartTime) < kVKeyCalloutLifetime;
}

- (BOOL)isKeyPressed:(int)index {
    if (index >= 0 && index < VKEY_MAX_KEYS) {
        VKeyAnimState st = _keyAnims[index];
        if (st.down) return YES;
        if (st.releasing && (CACurrentMediaTime() - st.releaseTime) < 0.12) return YES;
    }
    for (VKeyTouchRec *rec in _touches.allValues) {
        if (!rec.isDraggingWindow && rec.resizeEdges == VKeyResizeEdgeNone &&
            rec.keyIndex == index && rec.layoutGen == _layoutGen) return YES;
    }
    return [self isKeyFlashing:index];
}

- (BOOL)isKeyFlicked:(int)index {
    if (index >= 0 && index < VKEY_MAX_KEYS) {
        VKeyAnimState st = _keyAnims[index];
        if (st.down || (st.releasing && (CACurrentMediaTime() - st.releaseTime) < kVKeyReleaseAnim)) {
            return st.flicked;
        }
    }
    for (VKeyTouchRec *rec in _touches.allValues) {
        if (!rec.isDraggingWindow && rec.keyIndex == index &&
            rec.layoutGen == _layoutGen && rec.flicked) return YES;
    }
    return _hasKeyFlash && _flashLayoutGen == _layoutGen && _flashKeyIndex == index &&
           _flashFlicked && (CACurrentMediaTime() - _flashStartTime) < kVKeyCalloutLifetime;
}

- (BOOL)isShiftActive:(uint8_t)mods {
    (void)mods;
    return [self.delegate vkeyShiftHeld] || [self.delegate vkeyShiftState] != VKeyShiftOff;
}

- (nullable VKeyTouchRec *)calloutTouch {
    VKeyTouchRec *best = nil;
    for (VKeyTouchRec *rec in _touches.allValues) {
        if (rec.isDraggingWindow || rec.resizeEdges != VKeyResizeEdgeNone ||
            rec.trackpadMode || rec.keyIndex < 0 || rec.spec.kind != VKeyKindChar ||
            rec.layoutGen != _layoutGen) continue;
        if (!rec.spec.label && !rec.spec.shiftLabel && !rec.spec.flickLabel) continue;
        if (!best || rec.startTime > best.startTime) best = rec;
    }
    return best;
}

- (NSString *)calloutTextForSpec:(VKeySpec)spec flicked:(BOOL)flicked {
    BOOL shiftHeld = [self.delegate vkeyShiftHeld];
    VKeyShiftState shiftState = [self.delegate vkeyShiftState];
    BOOL capsLocked = (shiftState == VKeyShiftLocked);
    BOOL useShift = (shiftHeld || shiftState != VKeyShiftOff) &&
                    (!capsLocked || shiftHeld || vkey_is_letter(spec.hid));
    const char *txt = flicked && spec.flickLabel ? spec.flickLabel
                    : (useShift && spec.shiftLabel ? spec.shiftLabel : spec.label);
    return txt ? [NSString stringWithUTF8String:txt] : nil;
}

- (void)flashKeyForRec:(nullable VKeyTouchRec *)rec {
    if (!rec || rec.isDraggingWindow || rec.resizeEdges != VKeyResizeEdgeNone ||
        rec.trackpadMode || rec.keyIndex < 0 || rec.layoutGen != _layoutGen) return;
    if (rec.spec.kind != VKeyKindChar && rec.spec.kind != VKeyKindAction &&
        rec.spec.kind != VKeyKindSpace && rec.spec.kind != VKeyKindShortcut) return;
    _hasKeyFlash = YES;
    _flashKeyIndex = rec.keyIndex;
    _flashKeyRect = rec.keyRect;
    _flashFlicked = rec.flicked;
    _flashLayoutGen = rec.layoutGen;
    _flashStartTime = CACurrentMediaTime();
    _flashLabel = rec.spec.kind == VKeyKindChar
                ? [self calloutTextForSpec:rec.spec flicked:rec.flicked] : nil;
    [self ensureAnimTimer];
}

- (VKeyResizeEdge)resizeEdgesAtPoint:(NSPoint)pt {
    if (self.mode != VKeyModeFloating) return VKeyResizeEdgeNone;
    NSRect b = self.bounds;
    const CGFloat edge = 10.0;
    const CGFloat corner = 18.0;
    BOOL nearL = pt.x <= edge;
    BOOL nearR = pt.x >= b.size.width - edge;
    BOOL nearT = pt.y <= edge;
    BOOL nearB = pt.y >= b.size.height - edge;
    // Generous bottom-left / bottom-right / top-left / top-right corner targets.
    if (pt.x <= corner && pt.y >= b.size.height - corner) return VKeyResizeEdgeLeft | VKeyResizeEdgeBottom;
    if (pt.x >= b.size.width - corner && pt.y >= b.size.height - corner) return VKeyResizeEdgeRight | VKeyResizeEdgeBottom;
    if (pt.x <= corner && pt.y <= corner) return VKeyResizeEdgeLeft | VKeyResizeEdgeTop;
    if (pt.x >= b.size.width - corner && pt.y <= corner) return VKeyResizeEdgeRight | VKeyResizeEdgeTop;
    VKeyResizeEdge e = VKeyResizeEdgeNone;
    if (nearL) e |= VKeyResizeEdgeLeft;
    if (nearR) e |= VKeyResizeEdgeRight;
    if (nearB) e |= VKeyResizeEdgeBottom;
    // Keep top center reserved for dragging the floating panel; only the very top 6pt rim resizes.
    if (nearT && pt.y <= 5.0 && (pt.x < b.size.width * 0.25 || pt.x > b.size.width * 0.75)) {
        e |= VKeyResizeEdgeTop;
    }
    return e;
}

- (void)beginContact:(id<NSCopying>)cid at:(NSPoint)pt {
    if (_touches[cid]) {
        // A digitizer slot can be recycled before its previous end event is
        // delivered.  Discard the stale record instead of reusing its key.
        [self endContact:cid cancelled:YES];
    }
    [self clearKeyFlash];
    [self setNeedsDisplay:YES];
    VKeyTouchRec *rec = [VKeyTouchRec new];
    rec.layoutGen = _layoutGen;
    rec.startPt = pt;
    rec.lastPt = pt;
    rec.startTime = CACurrentMediaTime();
    rec.keyIndex = -1;

    VKeyResizeEdge edges = [self resizeEdgesAtPoint:pt];
    if (edges != VKeyResizeEdgeNone) {
        rec.resizeEdges = edges;
        rec.lastScreenPt = self.window ? [self.window convertPointToScreen:[self convertPoint:pt toView:nil]] : pt;
        _touches[cid] = rec;
        [self setNeedsDisplay:YES];
        return;
    }

    if (self.handleHeight > 0 && pt.y <= self.handleHeight + 2.0) {
        rec.isDraggingWindow = YES;
        rec.lastScreenPt = self.window ? [self.window convertPointToScreen:[self convertPoint:pt toView:nil]] : pt;
        _touches[cid] = rec;
        [self setNeedsDisplay:YES];
        return;
    }

    int idx = vkey_hit_test(&_layout, (float)pt.x, (float)pt.y);
    if (idx < 0 || (size_t)idx >= _layout.count) return;
    rec.keyIndex = idx;
    rec.spec = _layout.items[idx].spec;
    rec.keyRect = NSMakeRect(_layout.items[idx].x, _layout.items[idx].y,
                             _layout.items[idx].w, _layout.items[idx].h);
    _touches[cid] = rec;
    if (idx >= 0 && idx < VKEY_MAX_KEYS) {
        VKeyAnimState *st = &_keyAnims[idx];
        if (!st->down) {
            st->down = YES;
            st->downTime = rec.startTime;
        }
        st->releasing = NO;
        st->releaseTime = 0;
        st->flicked = NO;
        [self ensureAnimTimer];
    }

    const VKeySpec spec = rec.spec;
    // Keys with flick-up delay their keyDown until lift or flick trigger so
    // swiping up doesn't emit the base letter first.
    BOOL hasFlick = (spec.kind == VKeyKindChar && spec.flickHid != VHID_NONE);
    if (spec.kind == VKeyKindSpace) {
        __weak typeof(self) weakSelf = self;
        __weak VKeyTouchRec *weakRec = rec;
        rec.holdTimer = [NSTimer scheduledTimerWithTimeInterval:0.35
                                                        repeats:NO
                                                          block:^(NSTimer * _Nonnull t) {
            (void)t;
            __strong typeof(weakSelf) s = weakSelf;
            __strong VKeyTouchRec *r = weakRec;
            if (!s || !r) return;
            r.trackpadMode = YES;
            s->_anyTrackpadMode = YES;
            [s setNeedsDisplay:YES];
        }];
    } else if (!hasFlick) {
        [self.delegate vkeyView:self keyDown:spec flicked:NO];
        if (spec.repeatable) {
            __weak typeof(self) weakSelf = self;
            __weak VKeyTouchRec *weakRec = rec;
            rec.holdTimer = [NSTimer scheduledTimerWithTimeInterval:0.42
                                                            repeats:NO
                                                              block:^(NSTimer * _Nonnull t) {
                (void)t;
                __strong typeof(weakSelf) s = weakSelf;
                __strong VKeyTouchRec *r = weakRec;
                if (!s || !r) return;
                r.repeatTimer = [NSTimer scheduledTimerWithTimeInterval:0.055
                                                                repeats:YES
                                                                  block:^(NSTimer * _Nonnull rt) {
                    (void)rt;
                    __strong typeof(weakSelf) s2 = weakSelf;
                    if (!s2) return;
                    [s2.delegate vkeyView:s2 keyUp:spec flicked:NO heldDuration:0.05];
                    [s2.delegate vkeyView:s2 keyDown:spec flicked:NO];
                }];
            }];
        }
    }

    [self setNeedsDisplay:YES];
}

- (void)moveContact:(id<NSCopying>)cid to:(NSPoint)pt {
    VKeyTouchRec *rec = _touches[cid];
    if (!rec) return;
    CGFloat dx = pt.x - rec.lastPt.x;
    CGFloat dy = pt.y - rec.lastPt.y;
    rec.lastPt = pt;

    if (rec.resizeEdges != VKeyResizeEdgeNone) {
        if (self.window) {
            NSPoint scrPt = [self.window convertPointToScreen:[self convertPoint:pt toView:nil]];
            NSPoint d = NSMakePoint(scrPt.x - rec.lastScreenPt.x, scrPt.y - rec.lastScreenPt.y);
            rec.lastScreenPt = scrPt;
            [self.delegate vkeyView:self didResizeEdges:rec.resizeEdges by:d];
        }
        return;
    }

    if (rec.isDraggingWindow) {
        if (self.window) {
            NSPoint scrPt = [self.window convertPointToScreen:[self convertPoint:pt toView:nil]];
            NSPoint d = NSMakePoint(scrPt.x - rec.lastScreenPt.x, scrPt.y - rec.lastScreenPt.y);
            rec.lastScreenPt = scrPt;
            [self.delegate vkeyView:self didDragWindowBy:d];
        }
        return;
    }

    if (rec.trackpadMode) {
        rec.accumX += dx;
        rec.accumY += dy;
        const CGFloat stepX = 14.0;
        const CGFloat stepY = 20.0;
        int sx = 0, sy = 0;
        while (rec.accumX >= stepX) { sx++; rec.accumX -= stepX; }
        while (rec.accumX <= -stepX) { sx--; rec.accumX += stepX; }
        while (rec.accumY >= stepY) { sy++; rec.accumY -= stepY; }
        while (rec.accumY <= -stepY) { sy--; rec.accumY += stepY; }
        if (sx != 0 || sy != 0) {
            [self.delegate vkeyView:self cursorDeltaStepsX:sx stepsY:sy];
        }
        return;
    }

    if (rec.keyIndex >= 0) {
        const VKeySpec spec = rec.spec;
        if (spec.kind == VKeyKindSpace) {
            if (hypot(pt.x - rec.startPt.x, pt.y - rec.startPt.y) > 12.0) {
                [rec.holdTimer invalidate];
                rec.holdTimer = nil;
            }
        } else if (spec.kind == VKeyKindChar && spec.flickHid != VHID_NONE) {
            // Require a deliberate upward flick (vertical > horizontal, >= 24 pt)
            // so fast horizontal rollover typing does not flash the flick symbol.
            CGFloat adx = fabs(pt.x - rec.startPt.x);
            CGFloat ady = fabs(pt.y - rec.startPt.y);
            BOOL wantFlick = (pt.y - rec.startPt.y) < -24.0 && ady > adx * 1.15;
            if (wantFlick != rec.flicked) {
                rec.flicked = wantFlick;
                if (rec.keyIndex >= 0 && rec.keyIndex < VKEY_MAX_KEYS) {
                    _keyAnims[rec.keyIndex].flicked = wantFlick;
                }
                [self ensureAnimTimer];
                [self setNeedsDisplay:YES];
            }
        }
    }
}

- (void)endContact:(id<NSCopying>)cid cancelled:(BOOL)cancelled {
    VKeyTouchRec *rec = _touches[cid];
    if (!rec) return;
    [rec invalidateTimers];
    [_touches removeObjectForKey:cid];

    if (rec.layoutGen == _layoutGen && rec.keyIndex >= 0 && rec.keyIndex < VKEY_MAX_KEYS) {
        BOOL stillDown = NO;
        for (VKeyTouchRec *other in _touches.allValues) {
            if (!other.isDraggingWindow && other.resizeEdges == VKeyResizeEdgeNone &&
                other.keyIndex == rec.keyIndex && other.layoutGen == _layoutGen) {
                stillDown = YES;
                break;
            }
        }
        if (!stillDown) {
            VKeyAnimState *st = &_keyAnims[rec.keyIndex];
            st->down = NO;
            st->releasing = YES;
            st->releaseTime = CACurrentMediaTime();
            st->flicked = rec.flicked;
            [self ensureAnimTimer];
        }
    }

    if (rec.trackpadMode) {
        BOOL stillTrackpad = NO;
        for (VKeyTouchRec *other in _touches.allValues) {
            if (other.trackpadMode) { stillTrackpad = YES; break; }
        }
        _anyTrackpadMode = stillTrackpad;
    } else if (!rec.isDraggingWindow && rec.resizeEdges == VKeyResizeEdgeNone && rec.keyIndex >= 0) {
        const VKeySpec spec = rec.spec;
        NSTimeInterval dur = CACurrentMediaTime() - rec.startTime;
        BOOL hasFlick = (spec.kind == VKeyKindChar && spec.flickHid != VHID_NONE);
        if (!cancelled) [self flashKeyForRec:rec];
        if (spec.kind == VKeyKindSpace) {
            if (!cancelled) {
                [self.delegate vkeyView:self keyDown:spec flicked:NO];
                [self.delegate vkeyView:self keyUp:spec flicked:NO heldDuration:dur];
            }
        } else if (hasFlick) {
            if (!cancelled) {
                [self.delegate vkeyView:self keyDown:spec flicked:rec.flicked];
                [self.delegate vkeyView:self keyUp:spec flicked:rec.flicked heldDuration:dur];
            }
        } else {
            [self.delegate vkeyView:self keyUp:spec flicked:NO heldDuration:dur];
        }
    }

    [self setNeedsDisplay:YES];
}

- (void)cancelAllTouches {
    NSArray *keys = [_touches.allKeys copy];
    for (id<NSCopying> k in keys) {
        [self endContact:k cancelled:YES];
    }
    [self clearKeyFlash];
    _anyTrackpadMode = NO;
    [self setNeedsDisplay:YES];
}

#pragma mark - Direct Multi-Touch (NSTouch)

- (void)finishTouchesInEvent:(NSEvent *)event {
    NSSet<NSTouch *> *ended = [event touchesMatchingPhase:(NSTouchPhaseEnded | NSTouchPhaseCancelled)
                                                    inView:self];
    for (NSTouch *t in ended) {
        if (t.type != NSTouchTypeDirect || !t.identity) continue;
        id<NSCopying> cid = (id<NSCopying>)t.identity;
        if (_touches[cid]) {
            [self endContact:cid cancelled:(t.phase & NSTouchPhaseCancelled) != 0];
        }
    }
}

- (void)handleTouchesEvent:(NSEvent *)event {
    _lastDirectTouchTime = CACurrentMediaTime();
    // Process all phases present in the event.  Fast typing can deliver an
    // ended touch together with a new began touch; handling only one phase per
    // callback would leave a stale record and a stuck callout.
    [self finishTouchesInEvent:event];
    NSSet<NSTouch *> *began = [event touchesMatchingPhase:NSTouchPhaseBegan inView:self];
    for (NSTouch *t in began) {
        if (t.type != NSTouchTypeDirect || !t.identity) continue;
        [self beginContact:(id<NSCopying>)t.identity at:[t locationInView:self]];
    }
    NSSet<NSTouch *> *moved = [event touchesMatchingPhase:NSTouchPhaseMoved inView:self];
    for (NSTouch *t in moved) {
        if (t.type != NSTouchTypeDirect || !t.identity) continue;
        [self moveContact:(id<NSCopying>)t.identity to:[t locationInView:self]];
    }
}

- (void)touchesBeganWithEvent:(NSEvent *)event { [self handleTouchesEvent:event]; }
- (void)touchesMovedWithEvent:(NSEvent *)event { [self handleTouchesEvent:event]; }
- (void)touchesEndedWithEvent:(NSEvent *)event { [self handleTouchesEvent:event]; }
- (void)touchesCancelledWithEvent:(NSEvent *)event { [self handleTouchesEvent:event]; }

#pragma mark - Mouse Fallback

- (void)mouseDown:(NSEvent *)event {
    if (_touches.count > 0 || (CACurrentMediaTime() - _lastDirectTouchTime) < 0.25) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self beginContact:kMouseTouchKey at:pt];
}

- (void)mouseDragged:(NSEvent *)event {
    if (!_touches[kMouseTouchKey]) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self moveContact:kMouseTouchKey to:pt];
}

- (void)mouseUp:(NSEvent *)event {
    (void)event;
    if (!_touches[kMouseTouchKey]) return;
    [self endContact:kMouseTouchKey cancelled:NO];
}

#pragma mark - Rendering

static NSImage *styledSfSymbol(NSString *name, CGFloat ptSize, NSFontWeight weight, NSColor *color) {
    static NSMutableDictionary<NSString *, NSImage *> *cache;
    if (!cache) cache = [NSMutableDictionary dictionary];
    NSColor *rgb = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    CGFloat r = 0.0, g = 0.0, b = 0.0, a = 1.0;
    if (rgb) [rgb getRed:&r green:&g blue:&b alpha:&a];
    NSString *key = [NSString stringWithFormat:@"%@|%.2f|%.1f|%d|%d|%d|%d",
                     name, (double)ptSize, (double)weight,
                     (int)lround(r * 255.0), (int)lround(g * 255.0),
                     (int)lround(b * 255.0), (int)lround(a * 255.0)];
    NSImage *styled = cache[key];
    if (styled) return styled;
    NSImage *img = [NSImage imageWithSystemSymbolName:name accessibilityDescription:nil];
    if (!img) return nil;
    NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight];
    cfg = [cfg configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:color]];
    styled = [img imageWithSymbolConfiguration:cfg] ?: img;
    if (cache.count > 256) [cache removeAllObjects];
    cache[key] = styled;
    return styled;
}

static BOOL drawSfSymbol(NSString *name, NSRect rect, CGFloat ptSize, NSFontWeight weight, NSColor *color) {
    NSImage *styled = styledSfSymbol(name, ptSize, weight, color);
    if (!styled) return NO;
    NSSize sz = styled.size;
    if (sz.width <= 0 || sz.height <= 0) return NO;
    CGFloat maxW = rect.size.width * 0.72;
    CGFloat maxH = rect.size.height * 0.68;
    CGFloat scale = MIN(1.0, MIN(maxW / sz.width, maxH / sz.height));
    NSSize dstSz = NSMakeSize(sz.width * scale, sz.height * scale);
    NSRect dst = NSMakeRect(NSMidX(rect) - dstSz.width * 0.5,
                            NSMidY(rect) - dstSz.height * 0.5,
                            dstSz.width, dstSz.height);
    [styled drawInRect:dst
              fromRect:NSZeroRect
             operation:NSCompositingOperationSourceOver
              fraction:1.0
        respectFlipped:YES
                 hints:nil];
    return YES;
}

- (void)drawCalloutInBounds:(NSRect)bounds dark:(BOOL)dark {
    NSTimeInterval now = CACurrentMediaTime();
    VKeyTouchRec *rec = [self calloutTouch];
    NSRect keyR;
    NSString *label = nil;
    CGFloat alpha = 1.0;
    CGFloat scale = 1.0;
    CGFloat offsetY = 0.0;
    if (rec) {
        keyR = rec.keyRect;
        label = [self calloutTextForSpec:rec.spec flicked:rec.flicked];
        CGFloat e = vkeyEaseOutCubic((now - rec.startTime) / 0.07);
        alpha = e;
        scale = 0.86 + 0.14 * e;
        offsetY = (1.0 - e) * 5.0;
    } else if (_hasKeyFlash && _flashLayoutGen == _layoutGen &&
               (now - _flashStartTime) < kVKeyCalloutLifetime) {
        keyR = _flashKeyRect;
        label = _flashLabel;
        NSTimeInterval age = now - _flashStartTime;
        if (age > 0.07) {
            CGFloat t = vkeyClamp01((age - 0.07) / 0.15);
            alpha = 1.0 - vkeyEaseOutCubic(t);
            scale = 1.0 - 0.08 * t;
            offsetY = -2.0 * t;
        }
    } else {
        return;
    }
    if (label.length == 0 || alpha <= 0.002) return;

    const CGFloat cw = 84.0, ch = 64.0, marginX = 20.0, marginY = 8.0;
    CGFloat x = NSMidX(keyR) - cw * 0.5;
    CGFloat maxX = bounds.size.width - cw - marginX;
    x = maxX >= marginX ? MIN(MAX(x, marginX), maxX) : (bounds.size.width - cw) * 0.5;

    CGFloat y = keyR.origin.y - ch - 6.0;
    CGFloat maxY = bounds.size.height - ch - marginY;
    if (maxY < marginY) {
        y = MAX(0.0, floor((bounds.size.height - ch) * 0.5));
    } else {
        y = MIN(MAX(y, marginY), maxY);
    }
    NSRect bubble = NSMakeRect(round(x), round(y), cw, ch);

    NSGraphicsContext *gctx = [NSGraphicsContext currentContext];
    CGContextRef cg = gctx.CGContext;
    CGContextSaveGState(cg);
    CGContextSetAlpha(cg, alpha);
    CGPoint center = CGPointMake(NSMidX(bubble), NSMidY(bubble));
    CGContextTranslateCTM(cg, center.x, center.y + offsetY);
    CGContextScaleCTM(cg, scale, scale);
    CGContextTranslateCTM(cg, -center.x, -center.y);

    // Only draw a pointer when the bubble genuinely sits above the key.
    if (NSMaxY(bubble) <= keyR.origin.y - 2.0) {
        CGFloat tipX = MIN(MAX(NSMidX(keyR), NSMinX(bubble) + 16.0), NSMaxX(bubble) - 16.0);
        CGFloat baseCx = MIN(MAX(tipX, NSMinX(bubble) + 14.0), NSMaxX(bubble) - 14.0);
        NSBezierPath *tail = [NSBezierPath bezierPath];
        [tail moveToPoint:NSMakePoint(baseCx - 8.0, NSMaxY(bubble) - 1.0)];
        [tail lineToPoint:NSMakePoint(tipX, keyR.origin.y - 1.0)];
        [tail lineToPoint:NSMakePoint(baseCx + 8.0, NSMaxY(bubble) - 1.0)];
        [tail closePath];
        NSColor *tailBg = dark ? [NSColor colorWithWhite:0.20 alpha:0.97]
                               : [NSColor colorWithWhite:0.99 alpha:0.97];
        [tailBg setFill];
        [tail fill];
    }

    NSColor *bg = dark ? [NSColor colorWithWhite:0.20 alpha:0.97]
                       : [NSColor colorWithWhite:0.99 alpha:0.97];
    NSColor *border = dark ? [NSColor colorWithWhite:1.0 alpha:0.34]
                           : [NSColor colorWithWhite:0.0 alpha:0.15];
    NSColor *fg = dark ? [NSColor colorWithWhite:0.99 alpha:0.99]
                       : [NSColor colorWithWhite:0.06 alpha:0.98];
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(bubble, 1.0, 1.0)
                                                        xRadius:13.0 yRadius:13.0];
    [bg setFill];
    [path fill];
    [border setStroke];
    path.lineWidth = 1.4;
    [path stroke];

    NSString *str = label;
    NSMutableParagraphStyle *para = [[NSMutableParagraphStyle alloc] init];
    para.alignment = NSTextAlignmentCenter;
    para.lineBreakMode = NSLineBreakByClipping;
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont systemFontOfSize:28.0 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: fg,
        NSParagraphStyleAttributeName: para,
    };
    NSSize sz = [str sizeWithAttributes:attrs];
    NSRect tr = NSMakeRect(NSMinX(bubble), floor(NSMinY(bubble) + (ch - sz.height) * 0.5),
                           cw, ceil(sz.height) + 2.0);
    [str drawInRect:tr withAttributes:attrs];
    CGContextRestoreGState(cg);
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    BOOL dark = [self.delegate vkeyIsDark];
    uint8_t mods = [self.delegate vkeyEffectiveModifiers];
    VKeyShiftState shiftState = [self.delegate vkeyShiftState];
    BOOL shiftHeld = [self.delegate vkeyShiftHeld];
    BOOL shiftVisual = shiftHeld || shiftState != VKeyShiftOff;
    BOOL capsLocked = (shiftState == VKeyShiftLocked);
    NSString *badge = [self.delegate vkeyInputBadge] ?: @"EN";

    // Draw top drag handle pill for Floating and Split modes.
    if (self.handleHeight > 0) {
        CGFloat pw = self.mode == VKeyModeFloating ? 46.0 : 34.0;
        CGFloat ph = 4.0;
        NSRect pill = NSMakeRect((self.bounds.size.width - pw) * 0.5,
                                 (self.handleHeight - ph) * 0.5 + 1.0, pw, ph);
        NSColor *pillCol = dark ? [NSColor colorWithWhite:1.0 alpha:0.32]
                                : [NSColor colorWithWhite:0.15 alpha:0.28];
        [pillCol setFill];
        [[NSBezierPath bezierPathWithRoundedRect:pill xRadius:2.0 yRadius:2.0] fill];
    }

    // Draw subtle bottom-corner resize grips concentric with the panel's 20 pt cornerRadius.
    if (self.mode == VKeyModeFloating) {
        NSColor *gripCol = dark ? [NSColor colorWithWhite:1.0 alpha:0.28]
                                : [NSColor colorWithWhite:0.15 alpha:0.24];
        [gripCol setStroke];
        const CGFloat bw = self.bounds.size.width;
        const CGFloat bh = self.bounds.size.height;
        const CGFloat outerR = 20.0;
        const CGFloat inset = 4.5;
        const CGFloat innerR = outerR - inset;
        NSBezierPath *br = [NSBezierPath bezierPath];
        br.lineWidth = 1.8;
        br.lineCapStyle = NSLineCapStyleRound;
        [br appendBezierPathWithArcWithCenter:NSMakePoint(bw - outerR, bh - outerR)
                                       radius:innerR
                                   startAngle:18.0
                                     endAngle:72.0
                                    clockwise:NO];
        [br stroke];
        NSBezierPath *bl = [NSBezierPath bezierPath];
        bl.lineWidth = 1.8;
        bl.lineCapStyle = NSLineCapStyleRound;
        [bl appendBezierPathWithArcWithCenter:NSMakePoint(outerR, bh - outerR)
                                       radius:innerR
                                   startAngle:108.0
                                     endAngle:162.0
                                    clockwise:NO];
        [bl stroke];
    }

    NSColor *charBg = dark ? [NSColor colorWithWhite:1.0 alpha:0.18]
                           : [NSColor colorWithWhite:1.0 alpha:0.78];
    NSColor *actBg = dark ? [NSColor colorWithWhite:1.0 alpha:0.10]
                          : [NSColor colorWithWhite:0.86 alpha:0.62];
    NSColor *scBg = dark ? [NSColor colorWithWhite:1.0 alpha:0.08]
                         : [NSColor colorWithWhite:0.92 alpha:0.55];
    NSColor *pressBg = dark ? [NSColor colorWithWhite:1.0 alpha:0.40]
                            : [NSColor colorWithWhite:0.72 alpha:0.90];
    NSColor *activeBg = [NSColor controlAccentColor];
    NSColor *retBg = [[NSColor controlAccentColor] colorWithAlphaComponent:dark ? 0.78 : 0.88];
    NSColor *borderCol = dark ? [NSColor colorWithWhite:1.0 alpha:0.14]
                              : [NSColor colorWithWhite:0.0 alpha:0.09];
    NSColor *shadowCol = dark ? [NSColor colorWithWhite:0.0 alpha:0.38]
                              : [NSColor colorWithWhite:0.0 alpha:0.16];
    NSColor *textCol = dark ? [NSColor colorWithWhite:0.98 alpha:0.96]
                            : [NSColor colorWithWhite:0.08 alpha:0.94];
    NSColor *subCol = dark ? [NSColor colorWithWhite:0.85 alpha:0.52]
                           : [NSColor colorWithWhite:0.25 alpha:0.50];

    CGFloat corner = self.mode == VKeyModeDocked ? 9.0 : 7.5;
    NSTimeInterval now = CACurrentMediaTime();

    for (size_t i = 0; i < _layout.count; ++i) {
        const VKeyItem *it = &_layout.items[i];
        const VKeySpec *sp = &it->spec;
        if (sp->kind == VKeyKindSpacer) continue;

        NSRect r = NSMakeRect(it->x, it->y, it->w, it->h);
        BOOL isShiftKey = (sp->kind == VKeyKindModifier && (sp->tag & (VKEY_MOD_LSHIFT | VKEY_MOD_RSHIFT)) != 0);
        BOOL isCapsKey = (sp->kind == VKeyKindCaps);
        BOOL shiftOnceBg = (isShiftKey && !capsLocked && (shiftHeld || shiftState == VKeyShiftOnce));
        BOOL modLockedBg = (isShiftKey && capsLocked) ||
                           (isCapsKey && capsLocked) ||
                           (sp->kind == VKeyKindModifier && !isShiftKey && (mods & sp->tag) != 0);
        BOOL isReturn = (sp->kind == VKeyKindAction && sp->hid == VHID_RETURN);
        BOOL isShortcut = (sp->kind == VKeyKindShortcut || sp->kind == VKeyKindPage ||
                           sp->kind == VKeyKindMode || sp->kind == VKeyKindDismiss ||
                           (sp->kind == VKeyKindGlobe && r.size.height < 38.0));
        CGFloat rad = isShortcut ? MIN(r.size.height * 0.42, 10.0) : corner;

        if (_anyTrackpadMode && sp->kind != VKeyKindSpace) {
            NSRect sr = NSOffsetRect(r, 0, 0.8);
            [shadowCol setFill];
            [[NSBezierPath bezierPathWithRoundedRect:sr xRadius:rad yRadius:rad] fill];
            [actBg setFill];
            [[NSBezierPath bezierPathWithRoundedRect:r xRadius:rad yRadius:rad] fill];
            continue;
        }

        VKeyAnimState st = (i < VKEY_MAX_KEYS) ? _keyAnims[i] : (VKeyAnimState){0};
        CGFloat pressAmt = 0.0;
        CGFloat highlight = 0.0;
        CGFloat releaseFlash = 0.0;
        BOOL pressed = NO;
        if (st.down) {
            CGFloat p = vkeyEaseOutCubic((now - st.downTime) / kVKeyPressAnim);
            pressAmt = p;
            highlight = p;
            pressed = YES;
        } else if (st.releasing) {
            NSTimeInterval elapsed = now - st.releaseTime;
            CGFloat p = vkeyClamp01(elapsed / kVKeyReleaseAnim);
            pressAmt = 1.0 - vkeyEaseOutBack(p);
            highlight = 1.0 - vkeyEaseOutCubic(vkeyClamp01(elapsed / 0.19));
            releaseFlash = 1.0 - vkeyEaseOutCubic(vkeyClamp01(elapsed / 0.13));
            pressed = p < 0.45;
            if (p >= 1.0) {
                st.releasing = NO;
                if (i < VKEY_MAX_KEYS) _keyAnims[i] = st;
            }
        }
        BOOL flicked = (st.down || st.releasing) ? st.flicked : NO;
        CGFloat highlightClamped = vkeyClamp01(highlight);
        CGFloat keyScale = 1.0 - 0.055 * pressAmt;

        NSGraphicsContext *gctx = [NSGraphicsContext currentContext];
        CGContextRef cg = gctx.CGContext;
        CGContextSaveGState(cg);
        if (fabs(keyScale - 1.0) > 0.0005 || highlightClamped > 0.001) {
            CGPoint center = CGPointMake(NSMidX(r), NSMidY(r) + 0.5 * highlightClamped);
            CGContextTranslateCTM(cg, center.x, center.y);
            CGContextScaleCTM(cg, keyScale, keyScale);
            CGContextTranslateCTM(cg, -center.x, -center.y);
        }

        // Subtle 1pt bottom keycap shadow that compresses while pressed.
        {
            NSRect sr = NSOffsetRect(r, 0, 1.0 - 0.7 * highlightClamped);
            NSColor *sh = highlightClamped > 0.001
                        ? [shadowCol colorWithAlphaComponent:shadowCol.alphaComponent * (1.0 - 0.35 * highlightClamped)]
                        : shadowCol;
            [sh setFill];
            [[NSBezierPath bezierPathWithRoundedRect:sr xRadius:rad yRadius:rad] fill];
        }

        NSColor *bg = charBg;
        if (modLockedBg) bg = activeBg;
        else if (shiftOnceBg) bg = dark ? [NSColor colorWithWhite:0.95 alpha:0.92]
                                        : [NSColor colorWithWhite:0.20 alpha:0.86];
        else if (isReturn) bg = retBg;
        else if (isShortcut) bg = scBg;
        else if (sp->kind != VKeyKindChar && sp->kind != VKeyKindSpace) bg = actBg;
        if (highlightClamped > 0.001) bg = vkeyMixColor(bg, pressBg, highlightClamped);
        if (releaseFlash > 0.001) {
            bg = vkeyMixColor(bg, [NSColor colorWithWhite:1.0 alpha:0.96], 0.26 * releaseFlash);
        }

        NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:r xRadius:rad yRadius:rad];
        [bg setFill];
        [path fill];
        [borderCol setStroke];
        path.lineWidth = 0.75;
        [path stroke];

        NSColor *fg = (modLockedBg || isReturn) ? NSColor.whiteColor
                    : shiftOnceBg ? (dark ? NSColor.blackColor : NSColor.whiteColor)
                    : textCol;

        // Secondary flick-up hint in top-right corner of char keys.
        if (sp->kind == VKeyKindChar && sp->flickLabel && !flicked && r.size.height >= 36.0) {
            NSString *fl = [NSString stringWithUTF8String:sp->flickLabel];
            CGFloat fSize = self.mode == VKeyModeDocked ? 10.5 : 8.5;
            NSDictionary *fAttrs = @{
                NSFontAttributeName: [NSFont systemFontOfSize:fSize weight:NSFontWeightMedium],
                NSForegroundColorAttributeName: subCol,
            };
            NSSize fsz = [fl sizeWithAttributes:fAttrs];
            [fl drawAtPoint:NSMakePoint(NSMaxX(r) - fsz.width - 5.0, NSMinY(r) + 2.5) withAttributes:fAttrs];
        }

        // Globe / input-source key: SF Symbol 'globe' + compact language badge.
        if (sp->kind == VKeyKindGlobe) {
            CGFloat iconPt = isShortcut ? 13.5 : (self.mode == VKeyModeDocked ? 16.0 : 14.0);
            CGFloat badgePt = isShortcut ? 10.5 : 10.0;
            NSDictionary *bAttrs = @{
                NSFontAttributeName: [NSFont systemFontOfSize:badgePt weight:NSFontWeightSemibold],
                NSForegroundColorAttributeName: fg,
            };
            NSSize bsz = [badge sizeWithAttributes:bAttrs];
            CGFloat totalW = iconPt + 3.5 + bsz.width;
            BOOL drewIcon = NO;
            if (totalW <= r.size.width - 8.0) {
                CGFloat sx = NSMidX(r) - totalW * 0.5;
                drewIcon = drawSfSymbol(@"globe", NSMakeRect(sx, NSMinY(r), iconPt, r.size.height),
                                        iconPt, NSFontWeightMedium, fg);
                if (drewIcon) {
                    [badge drawAtPoint:NSMakePoint(sx + iconPt + 3.5, NSMidY(r) - bsz.height * 0.5)
                        withAttributes:bAttrs];
                } else {
                    [badge drawAtPoint:NSMakePoint(NSMidX(r) - bsz.width * 0.5, NSMidY(r) - bsz.height * 0.5)
                        withAttributes:bAttrs];
                }
            } else {
                drewIcon = drawSfSymbol(@"globe", r, iconPt, NSFontWeightMedium, fg);
                if (!drewIcon) {
                    [badge drawAtPoint:NSMakePoint(NSMidX(r) - bsz.width * 0.5, NSMidY(r) - bsz.height * 0.5)
                        withAttributes:bAttrs];
                }
            }
            CGContextRestoreGState(cg);
            continue;
        }

        // Spacebar in 2D trackpad cursor mode.
        if (sp->kind == VKeyKindSpace && _anyTrackpadMode) {
            drawSfSymbol(@"arrow.up.and.down.and.arrow.left.and.right", r,
                         16.0, NSFontWeightMedium, fg);
            CGContextRestoreGState(cg);
            continue;
        }

        // Dynamic SF Symbol selection for Shift / Caps / Backspace / static sfSymbol.
        NSString *symName = nil;
        if (isShiftKey) {
            symName = capsLocked ? @"capslock.fill"
                    : (shiftHeld || shiftState == VKeyShiftOnce) ? @"shift.fill"
                    : @"shift";
        } else if (isCapsKey) {
            symName = capsLocked ? @"capslock.fill" : @"capslock";
        } else if (sp->kind == VKeyKindAction && sp->hid == VHID_BACKSPACE) {
            symName = pressed ? @"delete.left.fill" : @"delete.left";
        } else if (sp->sfSymbol) {
            symName = [NSString stringWithUTF8String:sp->sfSymbol];
        }

        if (symName) {
            CGFloat pt = self.mode == VKeyModeDocked ? 16.5 : 14.0;
            if (isShortcut) pt = self.mode == VKeyModeDocked ? 13.5 : 12.0;
            if (drawSfSymbol(symName, r, pt, NSFontWeightMedium, fg)) {
                CGContextRestoreGState(cg);
                continue;
            }
        }

        NSString *mainStr = nil;
        if (sp->kind == VKeyKindChar && flicked && sp->flickLabel) {
            mainStr = [NSString stringWithUTF8String:sp->flickLabel];
        } else if (sp->kind == VKeyKindChar && shiftVisual && sp->shiftLabel &&
                   (!capsLocked || shiftHeld || vkey_is_letter(sp->hid))) {
            mainStr = [NSString stringWithUTF8String:sp->shiftLabel];
        } else if (sp->label) {
            mainStr = [NSString stringWithUTF8String:sp->label];
        }

        if (mainStr) {
            CGFloat fontSize = self.mode == VKeyModeDocked ? 20.0 : 15.5;
            NSFontWeight weight = NSFontWeightRegular;
            if (isShortcut) {
                fontSize = self.mode == VKeyModeDocked ? 12.5 : 10.5;
                weight = NSFontWeightMedium;
            } else if (sp->kind != VKeyKindChar || mainStr.length > 1) {
                fontSize = self.mode == VKeyModeDocked ? 14.0 : 11.5;
                weight = NSFontWeightMedium;
            }
            NSDictionary *attrs = @{
                NSFontAttributeName: [NSFont systemFontOfSize:fontSize weight:weight],
                NSForegroundColorAttributeName: fg,
            };
            NSSize tsz = [mainStr sizeWithAttributes:attrs];
            CGFloat ty = NSMidY(r) - tsz.height * 0.5;
            if (sp->kind == VKeyKindChar && sp->flickLabel && !flicked && r.size.height >= 36.0) {
                ty += 3.0;
            }
            [mainStr drawAtPoint:NSMakePoint(NSMidX(r) - tsz.width * 0.5, ty) withAttributes:attrs];
        }
        CGContextRestoreGState(cg);
    }

    // Draw the callout inline in the same view/window as the keys so fast
    // typing never lags behind a separately moved overlay window.
    [self drawCalloutInBounds:self.bounds dark:dark];
}

@end
