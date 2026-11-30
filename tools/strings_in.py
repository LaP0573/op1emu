"""The texts a stretch of code loads (imm32 loads of addresses that hold printable text)."""
import sys, re
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr
recs, mem = ldr.image(sys.argv[1])
lo, hi = int(sys.argv[2], 16), int(sys.argv[3], 16)
def rd(a, n):
    for b, d in mem.items():
        if b <= a < b + len(d): return bytes(d[a - b:a - b + n])
    return b''
for base, d in sorted(mem.items()):
    if not (base <= lo < base + len(d)): continue
    pc = lo - base
    while pc < hi - base and pc + 8 <= len(d):
        w0 = d[pc] | d[pc+1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else (8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4)
        if (w0 & 0xff00) == 0xda00:
            t = (d[pc+2] | d[pc+3] << 8) << 16 | (d[pc+4] | d[pc+5] << 8)
            s = rd(t, 80).split(b'\0')[0]
            if len(s) >= 3 and re.fullmatch(rb'[\x20-\x7e\n\t]+', s):
                print('%08x: %08x %r' % (base + pc, t, s.decode()))
        pc += n
