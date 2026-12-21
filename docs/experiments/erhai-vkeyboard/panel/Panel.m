// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Cocoa/Cocoa.h>
#import "TouchRotation.h"

static NSString *rows[] = {@"QWERTYUIOP", @"ASDFGHJKL", @"ZXCVBNM"};
static NSRect keyRect(int r,int c) {
    return NSMakeRect((720-72*rows[r].length)/2+72*c+3, 40+68*r,66,62);
}
static NSString *keyAt(NSPoint point) {
    for(int r=0;r<3;r++)
        for(int c=0;c<(int)rows[r].length;c++)
            if(NSPointInRect(point,keyRect(r,c)))
                return [rows[r] substringWithRange:NSMakeRange(c,1)];
    return nil;
}
@interface Panel:NSPanel
@end
@implementation Panel
-(BOOL)canBecomeKeyWindow {return NO;}
-(BOOL)canBecomeMainWindow {return NO;}
@end

@interface Keys:NSView
@property(weak) NSTextField *field;
@property int mouseCount,directCount;
@property(copy) NSString *info;
@end
@implementation Keys
-(BOOL)isFlipped {return YES;}
-(BOOL)acceptsFirstMouse:(NSEvent *)event {return YES;}
-(void)drawRect:(NSRect)dirty {
    [NSColor.windowBackgroundColor setFill]; NSRectFill(self.bounds);
    NSDictionary *a=@{NSFontAttributeName:[NSFont systemFontOfSize:23],NSForegroundColorAttributeName:NSColor.labelColor};
    for(int r=0;r<3;r++) for(int c=0;c<(int)rows[r].length;c++){
        NSRect b=keyRect(r,c);
        [NSColor.controlBackgroundColor setFill];
        [[NSBezierPath bezierPathWithRoundedRect:b xRadius:9 yRadius:9] fill];
        NSString *s=keyAt(NSMakePoint(NSMidX(b),NSMidY(b)));
        [s drawAtPoint:NSMakePoint(NSMidX(b)-[s sizeWithAttributes:a].width/2,NSMidY(b)-14) withAttributes:a];
    }
    [(self.info?:@"请点 G H Y B，直接触摸仅计数，鼠标兼容事件写入测试框") drawAtPoint:NSMakePoint(10,9)
        withAttributes:@{NSForegroundColorAttributeName:NSColor.labelColor,NSFontAttributeName:[NSFont systemFontOfSize:15]}];
}
-(void)record:(NSPoint)point mouse:(BOOL)mouse time:(double)time {
    NSString *key=keyAt(point);
    if(mouse) self.mouseCount++; else self.directCount++;
    NSText *editor=self.field.currentEditor;
    BOOL focused=self.field.window.isKeyWindow && editor && self.field.window.firstResponder==editor;
    if(mouse && key && focused) [editor insertText:key];
    CGDirectDisplayID d=[self.window.screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    self.info=[NSString stringWithFormat:@"%.0f°   mouse %d   direct %d   %@ %@   (%.1f, %.1f)   焦点%@",
        CGDisplayRotation(d),self.mouseCount,self.directCount,mouse?@"M":@"D",key?:@"–",point.x,point.y,focused?@"保持":@"丢失"];
    printf("%.3f %s\n",time,self.info.UTF8String); fflush(stdout);
    self.needsDisplay=YES;
}
-(void)mouseDown:(NSEvent *)e {
    [self record:[self convertPoint:e.locationInWindow fromView:nil] mouse:YES time:e.timestamp];
}
-(void)touchesBeganWithEvent:(NSEvent *)e {
    for(NSTouch *touch in [e touchesMatchingPhase:NSTouchPhaseBegan inView:self])
        if(touch.type==NSTouchTypeDirect) [self record:[touch locationInView:self] mouse:NO time:e.timestamp];
}
@end

@interface Lab:NSObject<NSApplicationDelegate,NSWindowDelegate>
@property(strong) NSWindow *host;
@property(strong) Panel *panel;
@end
@implementation Lab
-(void)layout {
    NSRect f=NSScreen.mainScreen.visibleFrame;
    [self.host setFrameOrigin:NSMakePoint(NSMidX(f)-390,NSMidY(f)-245)];
    [self.panel setFrameOrigin:NSMakePoint(NSMidX(f)-360,NSMidY(f)-155)];
}
-(void)applicationDidChangeScreenParameters:(NSNotification *)n {[self layout];}
-(void)applicationDidFinishLaunching:(NSNotification *)n {
    self.host=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,780,490) styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    self.host.releasedWhenClosed=NO;
    self.host.delegate=self;
    self.host.title=@"Erhai · 点输入框 → G H Y B → 点面板外空白处 → 旋转后重复";
    NSTextField *field=[[NSTextField alloc] initWithFrame:NSMakeRect(30,410,720,55)];
    field.font=[NSFont systemFontOfSize:28];
    [self.host.contentView addSubview:field];
    self.panel=[[Panel alloc] initWithContentRect:NSMakeRect(0,0,720,240) styleMask:NSWindowStyleMaskNonactivatingPanel|NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    self.panel.floatingPanel=YES;
    self.panel.hidesOnDeactivate=YES;
    Keys *keys=[[Keys alloc] initWithFrame:NSMakeRect(0,0,720,240)];
    keys.field=field;
    keys.allowedTouchTypes=NSTouchTypeMaskDirect;
    self.panel.contentView=keys;
    [self layout];
    [self.host makeKeyAndOrderFront:nil];
    [self.host makeFirstResponder:field];
    [self.panel orderFront:nil];
    [NSApp activate];
}
-(void)applicationDidBecomeActive:(NSNotification *)n {[self.panel orderFront:nil];}
-(BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {return YES;}
-(void)windowWillClose:(NSNotification *)n {[NSApp terminate:nil];}
@end

int main(int argc,const char **argv) {
    @autoreleasepool {
        if(argc==2 && !strcmp(argv[1],"--test")){
            int count=0;
            for(int angle=0;angle<360;angle+=90) {
                int w=angle%180?1200:1696,h=angle%180?1696:1200;
                for(int r=0;r<3;r++) for(int c=0;c<(int)rows[r].length;c++){
                    NSRect b=keyRect(r,c);
                    int x=w/2-360+NSMidX(b),y=h/2+NSMidY(b)-85;
                    int u=angle==90?y:angle==180?1695-x:angle==270?1695-y:x;
                    int v=angle==90?1199-x:angle==180?1199-y:angle==270?x:y;
                    PatPoint p=pat_rotate(angle,2*u,2*v,3392,2400);
                    NSString *s=keyAt(NSMakePoint(p.x/2-w/2+360,p.y/2-h/2+85));
                    if(![s isEqual:[rows[r] substringWithRange:NSMakeRange(c,1)]]) return 1;
                    count++;
                }
            }
            if(keyAt(NSMakePoint(72,60))||keyAt(NSMakePoint(-1,100))||keyAt(NSMakePoint(360,250)))return 2;
            printf("%d simulated key centers + 3 misses PASS\n",count);return 0;
        }
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) Lab *lab=[Lab new];
        NSApp.delegate=lab;
        [NSApp run];
    }
    return 0;
}
