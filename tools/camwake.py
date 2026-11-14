import ctypes as C,os,time
class P(C.Structure): _fields_=[("user_data",C.c_void_p),("on_disconnect",C.c_void_p)]
lib=C.CDLL("/usr/lib/libdcam_camera_service_client.so",mode=os.RTLD_NOW|os.RTLD_LOCAL)
for n,a in {"camera_manager_create":[C.POINTER(P),C.POINTER(C.c_void_p)],
 "camera_manager_destroy":[C.c_void_p],
 "camera_manager_get_camera_amount":[C.c_void_p,C.POINTER(C.c_int)],
 "camera_manager_connect_camera":[C.c_void_p,C.c_int,C.POINTER(C.c_void_p)],
 "camera_get_mode_profile":[C.c_void_p,C.POINTER(C.c_int)],
 "camera_get_capture_state":[C.c_void_p,C.POINTER(C.c_int)]}.items():
    f=getattr(lib,n);f.argtypes=a;f.restype=C.c_int
p=P();m=C.c_void_p();d=C.c_void_p()
lib.camera_manager_create(C.byref(p),C.byref(m))
lib.camera_manager_connect_camera(m,0,C.byref(d))
v=C.c_int(-9);rc=lib.camera_get_mode_profile(d,C.byref(v))
s=C.c_int(-9);lib.camera_get_capture_state(d,C.byref(s))
print("profile",v.value,"capture_state",s.value,"rc",rc)
lib.camera_manager_destroy(m)
