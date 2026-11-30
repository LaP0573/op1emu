"""Every CALL.a / JUMP.a / CALL / JUMP.L into the boot ROM (0x04000000..0x04100000), with a count and the first callers."""
import sys, collections
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr
recs, mem = ldr.image(sys.argv[1])
hits = collections.defaultdict(list)
for base, d in sorted(mem.items()):
    if not ((base >> 20) == 0x11a or (len(d) > 20000 and base >= 0x8c000000)): continue
    pc = 0
    while pc + 8 <= len(d):
        w0 = d[pc] | d[pc+1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else (8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4)
        t = None
        if w0 in (0xde00, 0xdc00):
            t = (d[pc+2] | d[pc+3] << 8) << 16 | (d[pc+4] | d[pc+5] << 8)
            kind = 'CALL.a' if w0 == 0xde00 else 'JUMP.a'
        elif (w0 & 0xfe00) == 0xe200:
            w1 = d[pc+2] | d[pc+3] << 8
            off = ((w0 & 0xff) << 16) | w1
            if off & 0x800000: off -= 1 << 24
            t = (base + pc + 2 * off) & 0xffffffff
            kind = 'CALL' if w0 & 0x100 else 'JUMP.L'
        if t is not None and 0x04000000 <= t < 0x04100000:
            hits[t].append((base + pc, kind))
        pc += n
for t in sorted(hits):
    kinds = collections.Counter(k for _, k in hits[t])
    print('%08x %5d %-24s %s' % (t, len(hits[t]), dict(kinds), ' '.join('%08x' % a for a, _ in hits[t][:4])))
print(len(hits), 'targets')
