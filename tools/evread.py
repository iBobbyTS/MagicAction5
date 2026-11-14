import struct,sys,os,select,time
dev,secs,out=sys.argv[1],float(sys.argv[2]),sys.argv[3]
fmt='<qqHHI'; SZ=struct.calcsize(fmt)
fd=os.open(dev,os.O_RDONLY|os.O_NONBLOCK)
end=time.time()+secs; lines=[]
while time.time()<end:
    rl,_,_=select.select([fd],[],[],0.2)
    if rl:
        d=os.read(fd,SZ*16)
        for i in range(0,len(d),SZ):
            t,us,ty,c,v=struct.unpack_from(fmt,d,i)
            lines.append("t=%d c=%#x v=%d"%(ty,c,v))
open(out,'w').write("\n".join(lines) or "(none)")
print("captured",len(lines))
