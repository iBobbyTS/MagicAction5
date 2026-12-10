#!/usr/bin/python3
import ctypes as C, hashlib, os, sys, time
LIB="/usr/lib/libdcam_camera_service_client.so"
class P(C.Structure): _fields_=[("user_data",C.c_void_p),("on_disconnect",C.c_void_p)]
lib=C.CDLL(LIB,mode=os.RTLD_NOW|os.RTLD_LOCAL)
for n,a in {"camera_manager_create":[C.POINTER(P),C.POINTER(C.c_void_p)],
 "camera_manager_destroy":[C.c_void_p],
 "camera_manager_get_camera_amount":[C.c_void_p,C.POINTER(C.c_int)],
 "camera_manager_connect_camera":[C.c_void_p,C.c_int,C.POINTER(C.c_void_p)],
 "camera_get_mode_profile":[C.c_void_p,C.POINTER(C.c_int)],
 "camera_set_mode_profile":[C.c_void_p,C.c_int]}.items():
    f=getattr(lib,n);f.argtypes=a;f.restype=C.c_int
p=P();m=C.c_void_p();d=C.c_void_p()
assert lib.camera_manager_create(C.byref(p),C.byref(m))==0
amt=C.c_int(-1);lib.camera_manager_get_camera_amount(m,C.byref(amt))
assert lib.camera_manager_connect_camera(m,0,C.byref(d))==0, "connect fail"
def prof():
    v=C.c_int(-9);lib.camera_get_mode_profile(d,C.byref(v));return v.value
mode=int(sys.argv[1])
print("current profile:",prof(),"-> set",mode)
rc=lib.camera_set_mode_profile(d,mode)
print("set rc:",rc); time.sleep(2.5)
print("now profile:",prof())
open("/run/magicaction5-gui/command","w").write("dump\n")
time.sleep(1.2)
lib.camera_manager_destroy(m)
