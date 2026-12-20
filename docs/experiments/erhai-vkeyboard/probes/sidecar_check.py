# SPDX-License-Identifier: BSD-2-Clause-Patent
import ctypes as c
p=c.c_void_p;s=c.c_char_p
o=c.CDLL('/usr/lib/libobjc.A.dylib')
a=c.CDLL('/System/Library/PrivateFrameworks/AccessibilitySupport.framework/AccessibilitySupport')
def fn(name,r,*arg):
 f=getattr(o,name);f.restype=r;f.argtypes=arg;return f
get=fn("objc_getClass",p,s)
ua=c.CDLL('/System/Library/PrivateFrameworks/UniversalAccess.framework/Versions/A/Frameworks/UniversalAccessCore.framework/UniversalAccessCore')
cl=get(b'UASidecarTouchDisableManager')
assert cl
def msg(obj,key,r):
 return c.CFUNCTYPE(r,p,p)(('objc_msgSend',o))(obj,fn('sel_registerName',p,s)(key))
pool=msg(get(b'NSAutoreleasePool'),b'new',p)
mgr=msg(cl,b'sharedInstance',p)
assert mgr
import sys, subprocess as sp, time, os, signal
def read():
    return msg(mgr,b'sidecarTouchInputDisabled',c.c_bool)
print('SidecarTouchInputDisabled',read())
msg(pool,b'drain',None)
