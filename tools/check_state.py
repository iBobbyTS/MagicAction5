import json, os, subprocess
d = json.load(open("/data/camera/dji_current_camera_ov50h40_us.json"))
caps = []
def walk(o):
    if isinstance(o, dict):
        for k, v in o.items():
            if k == "camcap_photo_storage_format":
                caps.append(v)
            walk(v)
    elif isinstance(o, list):
        for v in o:
            walk(v)
walk(d)
print("current-tree camcap:", caps)
c = json.load(open("/system/etc/capability.json"))
print("capability.json:", c["camcap_photo_storage_format"][0]["version1"]["base_photo_storage_format"])
p = "/data/vendor/camera"
if os.path.isdir(p):
    for f in os.listdir(p):
        st = os.stat(os.path.join(p, f))
        print(p, f, st.st_size)
