# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read only the built-in NT36536 touch screen, never seize it."""
import ctypes as C, time, sys, struct
P,I,U,L,S=C.c_void_p,C.c_int,C.c_uint,C.c_long,C.c_char_p
def lib(n):
    return C.CDLL('/System/Library/Frameworks/'+n+'.framework/'+n)
def fn(lib,n,r,*args):
    f=getattr(lib,n); f.restype=r; f.argtypes=args; return f
io,cf,cg=map(lib,('IOKit','CoreFoundation','CoreGraphics'))
match=fn(io,'IOServiceMatching',P,S)(b'ErhaiTouchScreenHID')
srv=fn(io,'IOServiceGetMatchingService',U,U,P)(0,match)
if not srv: sys.exit('No ErhaiTouchScreenHID')
dev=fn(io,'IOHIDDeviceCreate',P,P,U)(None,srv)
fn(io,'IOObjectRelease',I,U)(srv)
if not dev:sys.exit('No device')
def matches(k,v):
    key=fn(cf,'CFStringCreateWithCString',P,P,S,U)(None,k.encode(),0x08000100)
    val=fn(io,'IOHIDDeviceGetProperty',P,P,P)(dev,key)
    num=I()
    return val and fn(cf,'CFNumberGetValue',C.c_bool,P,I,P)(val,3,C.byref(num)) and num.value==v
for k,v in dict(PrimaryUsagePage=13,PrimaryUsage=4,VendorID=0x1af4,ProductID=0x5453,MaxInputReportSize=49).items():
    if not matches(k,v):sys.exit('Unexpected '+k)
rc=fn(io,'IOHIDDeviceOpen',U,P,U)(dev,0)
print('NT36536 shared open',hex(rc),flush=True)
if rc:sys.exit(1)
close=fn(io,'IOHIDDeviceClose',U,P,U)
if sys.argv[1:]!=['--targets']:
    close(dev,0);sys.exit()

import ctypes as c
p=c.c_void_p;s=c.c_char_p
o=c.CDLL('/usr/lib/libobjc.A.dylib')
a=c.CDLL('/System/Library/PrivateFrameworks/AccessibilitySupport.framework/AccessibilitySupport')
def objc_fn(name,r,*arg):
 f=getattr(o,name);f.restype=r;f.argtypes=arg;return f
get=objc_fn("objc_getClass",p,s)
methods=objc_fn("class_copyMethodList",c.POINTER(p),p,c.POINTER(c.c_uint))
sel=objc_fn("method_getName",p,p)
name=objc_fn("sel_getName",s,p)
encoding=objc_fn("method_getTypeEncoding",s,p)
def show(cls,match):
 n=c.c_uint();m=methods(cls,c.byref(n))
 for i in range(n.value):
  k=name(sel(m[i])).decode()
  if match(k):print(k,encoding(m[i]).decode())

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
cls=get(b'AXESidecarTouchEvent')

W,H=rect.size.x,rect.size.y
angle=int(g.CGDisplayRotation(d))
if angle not in (90,270):sys.exit('Portrait required')
application=msg(get(b'NSApplication'),b'sharedApplication',p)
msg(application,b'setActivationPolicy:',c.c_bool,(c.c_long,0))

msg(application,b'finishLaunching',None)
def string(v):return msg(get(b'NSString'),b'stringWithUTF8String:',p,(s,v.encode()))
def alloc(k):return msg(get(k),b'alloc',p)
def rectAt(x,y,w,h):return Rect(Pt(x,y),Pt(w,h))
win=msg(alloc(b'NSWindow'),b'initWithContentRect:styleMask:backing:defer:',p,(Rect,rectAt(W/2-360,H/2-410,720,820)),(L,3),(L,2),(C.c_bool,False))
msg(win,b'setReleasedWhenClosed:',None,(C.c_bool,False))
msg(win,b'setLevel:',None,(L,3))
view=msg(win,b'contentView',p)
points=[(138,224),(570,365),(307,661)]
buttons=[]
for i,(x,y) in enumerate(points):
    bt=msg(alloc(b'NSButton'),b'initWithFrame:',p,(Rect,rectAt(x-75,820-y-55,150,110)))
    msg(bt,b'setButtonType:',None,(L,2))
    msg(bt,b'setBezelStyle:',None,(L,2))
    msg(bt,b'setTitle:',None,(p,string(str(i+1))))
    msg(bt,b'setFont:',None,(p,msg(get(b'NSFont'),b'systemFontOfSize:',p,(c.c_double,40))))
    msg(view,b'addSubview:',None,(p,bt))
    buttons.append(bt)
i=0
def draw():
    msg(win,b'setTitle:',None,(p,string('触摸测试   请点数字 '+str(i+1)+'   ·   关闭窗口即可退出')))
draw()
raw=None
seen=[]
down=False
buf=(C.c_ubyte*49)()
cbtype=C.CFUNCTYPE(None,P,I,P,I,U,P,L)
@cbtype
def report(ctx,rc,sender,kind,rid,data,n):
    global raw,down
    if rc or n not in (48,49):return
    if not seen:print('HID reports available',n,flush=True);seen.append(True)
    b=C.string_at(data,n)
    slots=[off for off in range(n-48,n,6) if b[off]&1]
    if not slots:down=False;return
    if len(slots)>1:raw=None
    elif not down:
        x,y=struct.unpack_from('<HH',b,slots[0]+2)
        raw=(time.monotonic(),x/32767,y/32767)
    down=True
def accept(j,x,y):
    global i,raw
    if i!=j:return
    if not raw or time.monotonic()-raw[0]>2.0:
        print('missing paired HID',j+1,flush=True)
        msg(win,b'setTitle:',None,(p,string('未配对，请重新点 '+str(i+1))))
        return
    _,u,v=raw;raw=None
    q=msg(cls,b'denormalizePoint:toScreen:',Pt,(Pt,Pt(u,v)),(p,screen))
    a,b=(1-v,u) if angle==90 else (v,1-u)
    print('tap',i+1,'HID',round(u,5),round(v,5),'button center',x,y,'AX replay',round(q.x),round(H-q.y),'rotated',round(a*W),round(b*H),flush=True)
    i+=1
    if i<3:draw()
loop=fn(cf,'CFRunLoopGetCurrent',P)()
mode=P.in_dll(cf,'kCFRunLoopDefaultMode')
fn(io,'IOHIDDeviceRegisterInputReportCallback',None,P,P,L,cbtype,P)(dev,buf,49,report,None)
fn(io,'IOHIDDeviceScheduleWithRunLoop',None,P,P,P)(dev,loop,mode)

msg(application,b'activateIgnoringOtherApps:',None,(c.c_bool,True))
msg(win,b'makeKeyAndOrderFront:',None,(p,None))
msg(win,b'display',None)
print('visible',msg(win,b'isVisible',C.c_bool),flush=True)
end=time.monotonic()+120
mode=P.in_dll(cf,'kCFRunLoopDefaultMode')

ticktype=C.CFUNCTYPE(None,P,P)
@ticktype
def tick(timer,info):
    if time.monotonic()>end or i==3 or not msg(win,b'isVisible',C.c_bool):
        fn(io,'IOHIDDeviceUnscheduleFromRunLoop',None,P,P,P)(dev,loop,mode)
        close(dev,0)
        print('closed',i,flush=True)
        import os;os._exit(0)
        return
    if msg(buttons[i],b'state',L):
        x,y=points[i]
        loc=msg(win,b'convertPointToScreen:',Pt,(Pt,Pt(x,820-y)))
        msg(buttons[i],b'setState:',None,(L,0))
        print('button activated',i+1,flush=True)
        accept(i,loc.x,H-loc.y)
now=fn(cf,'CFAbsoluteTimeGetCurrent',C.c_double)()
timer=fn(cf,'CFRunLoopTimerCreate',P,P,C.c_double,C.c_double,L,L,ticktype,P)(None,now+0.1,0.1,0,0,tick,None)
fn(cf,'CFRunLoopAddTimer',None,P,P,P)(loop,timer,mode)
try:
    msg(application,b'run',None)
finally:
    fn(io,'IOHIDDeviceUnscheduleFromRunLoop',None,P,P,P)(dev,loop,mode)
    close(dev,0)
    print('closed',i,flush=True)
