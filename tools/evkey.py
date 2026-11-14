import struct,time,sys
dev,code=sys.argv[1],int(sys.argv[2])
fmt='<qqHHI'
w=open(dev,'wb',buffering=0)
def ev(t,c,v):
    ts=time.time(); w.write(struct.pack(fmt,int(ts),int((ts%1)*1e6),t,c,v))
ev(1,code,1); ev(0,0,0)
time.sleep(0.08)   # 严格短按
ev(1,code,0); ev(0,0,0)
print("key",code,"tapped")
