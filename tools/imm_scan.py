"""List the 32-bit constants (DA imm32 loads and D800 absolute addresses) in a range of values."""
import sys, collections
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr
recs, mem = ldr.image(sys.argv[1])
lo, hi = int(sys.argv[2], 16), int(sys.argv[3], 16)
hits = collections.defaultdict(list)
for base, d in sorted(mem.items()):
    if not ((base >> 20) == 0x11a or (len(d) > 20000 and base >= 0x8c000000)): continue
    pc = 0
    while pc + 8 <= len(d):
        w0 = d[pc] | d[pc+1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else (8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4)
        if (w0 & 0xff00) == 0xda00 or w0 == 0xd800:
            t = (d[pc+2] | d[pc+3] << 8) << 16 | (d[pc+4] | d[pc+5] << 8)
            if lo <= t < hi: hits[t].append(base + pc)
        pc += n
for t in sorted(hits):
    print('%08x %4d  %s' % (t, len(hits[t]), ' '.join('%08x' % a for a in hits[t][:6])))
