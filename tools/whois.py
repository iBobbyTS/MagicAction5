import os,struct,sys
PID=int(sys.argv[1]); addr=int(sys.argv[2],16)
fd=os.open(f'/proc/{PID}/mem',os.O_RDONLY)
def rd(a,n):
    try:return os.pread(fd,n,a)
    except OSError:return b''
def cls(o):
    vmt=struct.unpack('<Q',rd(o,8))[0]
    if not 0x1000<vmt<0x100000000: return f"bad vmt {vmt:#x}"
    nm=rd(vmt+8,64).split(b'\0')[0]
    return nm.decode('utf-8','replace')
def field(o,off): return struct.unpack('<Q',rd(o+off,8))[0]
cur=addr; hops=0
while cur and hops<10:
    b=rd(cur+0x50,16)
    bb=struct.unpack('<4i',b) if len(b)==16 else (0,0,0,0)
    par=field(cur,0x30)
    print(f"{cur:#x} {cls(cur)} bounds={bb} parent={par:#x}")
    cur=par; hops+=1
    if cur==0: print("(root parent)")
