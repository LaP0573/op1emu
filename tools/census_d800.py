import sys, collections
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr
recs, mem = ldr.image(sys.argv[1])
t = collections.Counter(); ex = collections.defaultdict(list)
for base, d in mem.items():
    if not ((base >> 20) == 0x11a or (len(d) > 20000 and base >= 0x8c000000)): continue
    pc = 0
    while pc + 8 <= len(d):
        w0 = d[pc] | d[pc+1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else (8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4)
        if w0 == 0xd800:
            w3 = d[pc+6] | d[pc+7] << 8
            k = w3 & ~7
            t[k] += 1
            if len(ex[k]) < 4: ex[k].append(base + pc)
        pc += n
for k, v in sorted(t.items()):
    print('%04x %6d  %s' % (k, v, ' '.join('%08x' % a for a in ex[k])))
