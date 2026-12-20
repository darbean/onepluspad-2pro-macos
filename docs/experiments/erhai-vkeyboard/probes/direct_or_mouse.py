# SPDX-License-Identifier: BSD-2-Clause-Patent
# Visual targets only. No HID, event tap, or reading text.
import ctypes as C, time, subprocess, re, sys
P,I,U,L,S=C.c_void_p,C.c_int,C.c_uint,C.c_long,C.c_char_p
def fn(lib,n,r,*args):
    f=getattr(lib,n); f.restype=r; f.argtypes=args; return f
cf=C.CDLL('/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation')
import ctypes as c
p=c.c_void_p;s=c.c_char_p
o=c.CDLL('/usr/lib/libobjc.A.dylib')

def objc_fn(name,r,*arg):
 f=getattr(o,name);f.restype=r;f.argtypes=arg;return f
get=objc_fn("objc_getClass",p,s)
app=c.CDLL('/System/Library/Frameworks/AppKit.framework/AppKit')
g=c.CDLL('/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics')
g.CGDisplayRotation.restype=c.c_double
d=g.CGMainDisplayID();print('display',d,g.CGDisplayRotation(d),g.CGDisplayPixelsWide(d),g.CGDisplayPixelsHigh(d),flush=True)
if not d:quit()
class Pt(c.Structure): _fields_=[('x',c.c_double),('y',c.c_double)]
class Rect(c.Structure): _fields_=[('origin',Pt),('size',Pt)]
def msg(obj,key,r,*args):
 sel=objc_fn('sel_registerName',p,s)(key)
 return c.CFUNCTYPE(r,p,p,*[t for t,v in args])(('objc_msgSend',o))(obj,sel,*[v for t,v in args])
pool=msg(get(b'NSAutoreleasePool'),b'new',p)
screen=msg(get(b'NSScreen'),b'mainScreen',p)
if not screen:quit()
rect=msg(screen,b'frame',Rect);print('bounds',rect.size.x,rect.size.y,flush=True)

W,H=rect.size.x,rect.size.y
angle=int(g.CGDisplayRotation(d))
application=msg(get(b'NSApplication'),b'sharedApplication',p)
msg(application,b'setActivationPolicy:',c.c_bool,(c.c_long,0))

msg(application,b'finishLaunching',None)
def string(v):return msg(get(b'NSString'),b'stringWithUTF8String:',p,(s,v.encode()))
def alloc(k):return msg(get(k),b'alloc',p)
def rectAt(x,y,w,h):return Rect(Pt(x,y),Pt(w,h))
win=msg(alloc(b'NSWindow'),b'initWithContentRect:styleMask:backing:defer:',p,(Rect,rectAt(W/2-400,H/2-305,800,610)),(L,3),(L,2),(C.c_bool,False))
msg(win,b'setReleasedWhenClosed:',None,(C.c_bool,False))
msg(win,b'setLevel:',None,(L,0))
# Local AppKit view only. No device open, global monitor, or preferences.
import os,math
V=objc_fn("objc_allocateClassPair",p,p,s,L)(get(b'NSView'),b'LocalDirectPointView',0)
refs=[]
def install(k,ret,args,enc):
    def wrap(f):
        cb=C.CFUNCTYPE(ret,p,p,*args)(f)
        refs.append(cb)
        sel=objc_fn('sel_registerName',p,s)(k)
        if not objc_fn('class_addMethod',C.c_bool,p,p,p,s)(V,sel,cb,enc):raise RuntimeError(k)
        return f
    return wrap
pts=[(121,468),(671,347),(324,107)]
hits={90:0,270:0}
labels=[]
def redraw():
    n=hits.get(angle,0)
    title='请旋转到竖屏'
    if angle in hits:
        title=f'第二轮   {angle}°   ·   请轻点数字 {n+1} 的中心' if n<3 else '本方向完成，请将平板转到相反的竖屏方向'
    msg(win,b'setTitle:',None,(p,string(title)))
    for j,t in enumerate(labels):
        msg(t,b'setStringValue:',None,(p,string('✓' if j<n else str(j+1))))
@install(b'hitTest:',p,[Pt],b'@@:{CGPoint=dd}')
def hit(v,cmd,pt):
    return v if 0<=pt.x<800 and 0<=pt.y<610 else None
@install(b'touchesBeganWithEvent:',None,[p],b'v@:@')
def began(v,cmd,e):
    if angle not in hits or hits[angle]>=3 or int(g.CGDisplayRotation(d))!=angle:return
    touches=msg(e,b'touchesMatchingPhase:inView:',p,(L,1),(p,v))
    if msg(touches,b'count',L)!=1:return
    t=msg(touches,b'anyObject',p)
    if msg(t,b'type',L)!=0:return
    pt=msg(t,b'locationInView:',Pt,(p,v))
    measure(pt,'direct')
def measure(pt,kind):
    if angle not in hits or hits[angle]>=3 or int(g.CGDisplayRotation(d))!=angle:return
    j=hits[angle]
    x,y=pts[j]
    distance=math.hypot(pt.x-x,pt.y-y)
    print(kind,angle,j+1,'target',x,y,'actual',round(pt.x,1),round(pt.y,1),'error',round(distance,1),flush=True)
    if distance<=48:
        hits[angle]+=1
        redraw()
    else:msg(win,b'setTitle:',None,(p,string('触摸位置偏离目标，请再点一次数字 '+str(j+1))))
@install(b'mouseDown:',None,[p],b'v@:@')
def mouse(v,cmd,e):
    pt=msg(e,b'locationInWindow',Pt)
    measure(msg(v,b'convertPoint:fromView:',Pt,(Pt,pt),(p,None)),'mouseDown')
@install(b'acceptsFirstMouse:',C.c_bool,[p],b'B@:@')
def first(v,cmd,e):return True
objc_fn('objc_registerClassPair',None,p)(V)
view=msg(msg(V,b'alloc',p),b'initWithFrame:',p,(Rect,rectAt(0,0,800,610)))
msg(view,b'setAllowedTouchTypes:',None,(L,1))
msg(win,b'setContentView:',None,(p,view))
for j,(x,y) in enumerate(pts):
    t=msg(get(b'NSTextField'),b'labelWithString:',p,(p,string(str(j+1))))
    msg(t,b'setAlignment:',None,(L,1))
    msg(t,b'setFont:',None,(p,msg(get(b'NSFont'),b'systemFontOfSize:',p,(c.c_double,56))))
    msg(t,b'setFrame:',None,(Rect,rectAt(x-50,y-36,100,72)))
    msg(view,b'addSubview:',None,(p,t))
    labels.append(t)
redraw()
msg(application,b'activateIgnoringOtherApps:',None,(c.c_bool,True))
msg(win,b'makeKeyAndOrderFront:',None,(p,None))
msg(win,b'display',None)
print('visible',msg(win,b'isVisible',C.c_bool),'touch mask',msg(view,b'allowedTouchTypes',L),flush=True)
end=time.monotonic()+240
mode=P.in_dll(cf,'kCFRunLoopDefaultMode')
ticktype=C.CFUNCTYPE(None,P,P)
@ticktype
def tick(timer,info):
    global angle
    if time.monotonic()>end or not msg(win,b'isVisible',C.c_bool) or min(hits.values())==3:
        print('finished',hits,flush=True);os._exit(0)
    a=int(g.CGDisplayRotation(d))
    if a!=angle:
        angle=a
        msg(win,b'center',None)
        redraw()
        print('rotation',angle,flush=True)
loop=fn(cf,'CFRunLoopGetCurrent',P)()
now=fn(cf,'CFAbsoluteTimeGetCurrent',C.c_double)()
timer=fn(cf,'CFRunLoopTimerCreate',P,P,C.c_double,C.c_double,L,L,ticktype,P)(None,now+0.2,0.2,0,0,tick,None)
fn(cf,'CFRunLoopAddTimer',None,P,P,P)(loop,timer,mode)
msg(application,b'run',None)
