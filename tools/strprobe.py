import os
PID=1232
fd=os.open(f'/proc/{PID}/mem',os.O_RDONLY)
def rd(a,n):
    try:return os.pread(fd,n,a)
    except OSError as e:return b''
for name,a in [('title-string',0x7f84867298),('value-string',0x7f84867868),
               ('btn+0x60-obj',0x7f84932b60)]:
    d=rd(a,0x60)
    print(f'== {name} @ {a:#x} ==')
    for off in range(0,0x60,16):
        c=d[off:off+16]
        print(f'  {a+off:08x}  '+' '.join(f'{b:02x}' for b in c).ljust(48)+' '+''.join(chr(b) if 32<=b<127 else '.' for b in c))
    # utf16le 尝试
    txt=d[8:].decode('utf-16-le','replace')
    print('  utf16 from+8:',repr(txt[:24]))
