import struct,fcntl,os
fmt='iiiii'  # value min max fuzz flat
for dev in ['/dev/input/event6','/dev/input/event8']:
    fd=os.open(dev,os.O_RDONLY)
    print(dev)
    for name,ax in [('X',0x00),('Y',0x01),('PRESSURE',0x18),('TRACK',57),('SLOT',47)]:
        try:
            buf=bytearray(20)
            fcntl.ioctl(fd,0x5400+(ax<<1)+8 if False else (0x40+(ax<<8))+8, buf,True)  # EVIOCGABS
            v=struct.unpack(fmt,bytes(buf))
            if v[1]!=v[2]: print(f'  ABS_{name}: value={v[0]} min={v[1]} max={v[2]}')
        except OSError: pass
    os.close(fd)
