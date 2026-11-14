import os,sys,struct
PID=1232
fd=os.open(f'/proc/{PID}/mem',os.O_RDONLY)
def rd(a,n):
    try:return os.pread(fd,n,a)
    except OSError as e:return b'<ERR %s>'%str(e).encode()
def dump(name,addr,n):
    print(f'== {name} @ {addr:#x} ==')
    d=rd(addr,n)
    if not d.startswith(b'<'):
        for off in range(0,len(d),16):
            chunk=d[off:off+16]
            hexs=' '.join(f'{b:02x}' for b in chunk)
            asc=''.join(chr(b) if 32<=b<127 else '.' for b in chunk)
            print(f'  {addr+off:08x}  {hexs:<48} {asc}')
            # 指针候选（0x7f9/0x7f8 开头的 8 字节）
            for i in range(0,8):
                v=struct.unpack_from('<Q',chunk,i)[0]
                if 0x7f800000000<=v<0x800000000000: print(f'      ptr@+{off+i:#05x}: {v:#x}')
    else: print(d.decode())
dump('DynamicTextBtn#1',0x7f84932358,0x200)
dump('AdvancedText-title',0x7f84932900,0x120)
dump('AdvancedText-value',0x7f84932df8,0x120)
