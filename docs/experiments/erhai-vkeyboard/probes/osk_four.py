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
if sys.argv[1:]!=['--four']:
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
if (W,H)!=(1200,1696) or angle!=90:sys.exit('changed')
count=0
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
loop=fn(cf,'CFRunLoopGetCurrent',P)()
mode=P.in_dll(cf,'kCFRunLoopDefaultMode')
fn(io,'IOHIDDeviceRegisterInputReportCallback',None,P,P,L,cbtype,P)(dev,buf,49,report,None)
fn(io,'IOHIDDeviceScheduleWithRunLoop',None,P,P,P)(dev,loop,mode)


run=fn(cf,'CFRunLoopRunInMode',I,P,C.c_double,C.c_bool)
end=time.monotonic()+90
print('ready',flush=True)
try:
    while count<4 and time.monotonic()<end:
        run(mode,0.04,True)
        if raw is None:continue
        _,u,v=raw;raw=None
        if g.CGDisplayRotation(d)!=angle:break
        x,y=(1-v)*W,u*H
        if not (168<=x<=1031 and 646<=y<=1050):continue
        q=msg(cls,b'denormalizePoint:toScreen:',Pt,(Pt,Pt(u,v)),(p,screen))
        count+=1
        print(count,round(u,5),round(v,5),'desktop',round(x),round(y),'AX',round(q.x),round(H-q.y),flush=True)
finally:
    fn(io,'IOHIDDeviceUnscheduleFromRunLoop',None,P,P,P)(dev,loop,mode)
    close(dev,0)
    print('closed',count,flush=True)
