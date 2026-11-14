import os,struct,sys
PID=int(sys.argv[1]); root=int(sys.argv[2],16)
fd=os.open(f'/proc/{PID}/mem',os.O_RDONLY)
v=struct.unpack('<i',os.pread(fd,4,root+0x4cd0))[0]
print("orientation field:",v)
