"""Census of the Blackfin+ instruction forms in the code records of an LDR (linear sweep)."""
import sys, collections
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr

recs, mem = ldr.image(sys.argv[1])
code_bases = [b for b in mem if (b >> 20) == 0x11a or (len(mem[b]) > 20000 and b >= 0x8c000000)]
tally = collections.Counter()
examples = {}
for base in sorted(code_bases):
    d = mem[base]
    pc = 0
    while pc + 2 <= len(d):
        w0 = d[pc] | d[pc + 1] << 8
        if (w0 & 0xc000) != 0xc000:
            n = 2
        elif (w0 & 0x0800) and (w0 & 0xe800) != 0xe800:
            n = 8
        else:
            n = 4
        w = [int.from_bytes(d[pc + i:pc + i + 2], 'little') for i in range(0, 8, 2)] if pc + 8 <= len(d) else [w0, 0, 0, 0]
        key = None
        if (w0 & 0xf800) == 0xd800:
            if (w0 & 0xff00) == 0xda00:
                key = 'DA imm32 idx=%02x w3=%04x' % (w0 & 0xff, w[3])
            elif w0 == 0xd800:
                key = 'D800 abs ldst w3=%04x' % (w[3] & 0xfef8)
            else:
                key = '%04x w3=%04x' % (w0, w[3])
        elif (w0 & 0xff80) == 0xe080:
            rop = (w0 >> 5) & 3
            if rop == 2 or (w[1] & 0x0c00):
                key = 'LSETUP rop=%d iw1&0c00=%x' % (rop, (w[1] >> 10) & 3)
        if key:
            tally[key] += 1
            examples.setdefault(key, '%08x: %s' % (base + pc, ' '.join('%04x' % x for x in w)))
        pc += n
for k, v in sorted(tally.items(), key=lambda kv: -kv[1]):
    print('%7d  %-40s %s' % (v, k, examples[k]))
