import struct,time,sys
dev,x,y=sys.argv[1],int(sys.argv[2]),int(sys.argv[3])
fmt='<qqHHI'; SIZE=struct.calcsize(fmt)
w=open(dev,'wb',buffering=0)
assert SIZE==24, SIZE
def ev(t,c,v):
    ts=time.time(); w.write(struct.pack(fmt,int(ts),int((ts%1)*1e6),t,c,v&0xffffffff))
def sync(): ev(0,0,0)
ev(3,0x30,20); ev(3,0x35,x); ev(3,0x36,y); ev(1,0x14a,1); sync()
time.sleep(0.15)
ev(1,0x14a,0); sync()
print("injected",dev,x,y)
