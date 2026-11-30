"""Functions in [LO, HI) called from outside it: target, number of outside callers, first callers."""
import sys, collections
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr
recs, mem = ldr.image(sys.argv[1])
lo, hi = int(sys.argv[2], 16), int(sys.argv[3], 16)
calls = collections.defaultdict(list)
for base, d in sorted(mem.items()):
    if not ((base >> 20) == 0x11a or (len(d) > 20000 and base >= 0x8c000000)): continue
    pc = 0
    while pc + 8 <= len(d):
        w0 = d[pc] | d[pc+1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else (8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4)
        t = None
        if w0 in (0xde00, 0xdc00):
            t = (d[pc+2] | d[pc+3] << 8) << 16 | (d[pc+4] | d[pc+5] << 8)
        elif (w0 & 0xfe00) == 0xe200:
            w1 = d[pc+2] | d[pc+3] << 8
            off = ((w0 & 0xff) << 16) | w1
            if off & 0x800000: off -= 1 << 24
            t = (base + pc + 2 * off) & 0xffffffff
        if t is not None and lo <= t < hi and not (lo <= base + pc < hi):
            calls[t].append(base + pc)
        pc += n
for t in sorted(calls):
    print('%08x %4d  %s' % (t, len(calls[t]), ' '.join('%08x' % a for a in calls[t][:5])))
