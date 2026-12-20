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
if angle!=90 or (W,H)!=(1200,1696):sys.exit('Need 90 degrees')
def pref(domain,key):
    return subprocess.check_output(['defaults','read',domain,key],text=True)
if pref('com.apple.universalaccess','virtualKeyboardOnOff').strip()!='1':sys.exit('OSK off')
x,y,w,h=map(float,re.findall(r'-?[0-9.]+',pref('com.apple.AssistiveControl.virtualKeyboard','PanelFrame')))
if abs(x+w/2-W/2)>25 or abs(y+h/2-H/2)>25 or abs(w-863)>10 or abs(h-404)>10:sys.exit('Check keyboard frame')
print('frame',x,y,w,h,flush=True)
application=msg(get(b'NSApplication'),b'sharedApplication',p)
msg(application,b'setActivationPolicy:',c.c_bool,(c.c_long,0))

msg(application,b'finishLaunching',None)
def string(v):return msg(get(b'NSString'),b'stringWithUTF8String:',p,(s,v.encode()))
def alloc(k):return msg(get(k),b'alloc',p)
def rectAt(x,y,w,h):return Rect(Pt(x,y),Pt(w,h))
win=msg(alloc(b'NSWindow'),b'initWithContentRect:styleMask:backing:defer:',p,(Rect,rectAt(W/2-345,H/2-580,690,1160)),(L,3),(L,2),(C.c_bool,False))
msg(win,b'setReleasedWhenClosed:',None,(C.c_bool,False))
msg(win,b'setLevel:',None,(L,0))
view=msg(win,b'contentView',p)

msg(win,b'setTitle:',None,(p,string('键盘边界测试 · 依次点 ① 和 ② 的中心 · 请勿移动窗口')))
field=msg(alloc(b'NSTextField'),b'initWithFrame:',p,(Rect,rectAt(65,1040,560,72)))
msg(field,b'setFont:',None,(p,msg(get(b'NSFont'),b'systemFontOfSize:',p,(c.c_double,36))))
msg(view,b'addSubview:',None,(p,field))
for i,fraction in enumerate((.25,.75)):
    px=W*(y+h*.52)/H
    py=H*(x+w*fraction)/W
    loc=msg(win,b'convertPointFromScreen:',Pt,(Pt,Pt(px,H-py)))
    t=msg(get(b'NSTextField'),b'labelWithString:',p,(p,string(['①','②'][i])))
    msg(t,b'setAlignment:',None,(L,1))
    msg(t,b'setFont:',None,(p,msg(get(b'NSFont'),b'systemFontOfSize:',p,(c.c_double,50))))
    msg(t,b'setFrame:',None,(Rect,rectAt(loc.x-60,loc.y-33,120,66)))
    msg(view,b'addSubview:',None,(p,t))
    print('target',i+1,round(px),round(py),'estimated AX',round(x+w*fraction),round(H-y-h*.52),flush=True)
msg(win,b'makeFirstResponder:',C.c_bool,(p,field))
msg(application,b'activateIgnoringOtherApps:',None,(c.c_bool,True))
msg(win,b'makeKeyAndOrderFront:',None,(p,None))
msg(win,b'display',None)
print('visible',msg(win,b'isVisible',C.c_bool),flush=True)
end=time.monotonic()+120
mode=P.in_dll(cf,'kCFRunLoopDefaultMode')

ticktype=C.CFUNCTYPE(None,P,P)
@ticktype
def tick(timer,info):
    if time.monotonic()>end or not msg(win,b'isVisible',C.c_bool) or int(g.CGDisplayRotation(d))!=angle:
        import os;os._exit(0)
loop=fn(cf,'CFRunLoopGetCurrent',P)()
now=fn(cf,'CFAbsoluteTimeGetCurrent',C.c_double)()
timer=fn(cf,'CFRunLoopTimerCreate',P,P,C.c_double,C.c_double,L,L,ticktype,P)(None,now+0.1,0.1,0,0,tick,None)
fn(cf,'CFRunLoopAddTimer',None,P,P,P)(loop,timer,mode)
msg(application,b'run',None)
