import sys
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr
recs, mem = ldr.image(sys.argv[1])
targets = set(int(x, 16) for x in sys.argv[2:])
for base, d in sorted(mem.items()):
    if not ((base >> 20) == 0x11a or (len(d) > 20000 and base >= 0x8c000000)): continue
    pc = 0
    while pc + 8 <= len(d):
        w0 = d[pc] | d[pc+1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else (8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4)
        if w0 == 0xd800:
            t = (d[pc+2] | d[pc+3] << 8) << 16 | (d[pc+4] | d[pc+5] << 8)
            w3 = d[pc+6] | d[pc+7] << 8
            if t in targets: print('%08x: [%08x] flags %04x' % (base + pc, t, w3))
        pc += n
