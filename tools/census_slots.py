"""Census of multi-issue instructions in which a slot loads half of a data register (Rn.L or Rn.H) that another part
of the same instruction also writes: slot 0's 32-bit operation (its destination field), or the other slot's load.
The core keeps each part's own bits (core/bfin-sim.h, DREG_NEWEST): these are the instructions that rule decides.
  census_slots.py LDR [-v]
A linear sweep of the code records, as census.py."""
import sys, collections
sys.path.insert(0, __file__.rsplit('/', 1)[0])
import ldr

def slot_write(w):
    """(reg, mask) a 16-bit slot word writes in a data register: mask 1 the low half, 2 the high, 3 both; or None"""
    if (w & 0xf000) == 0x8000:                      # LDSTpmod
        W, aop, reg = (w >> 11) & 1, (w >> 9) & 3, (w >> 6) & 7
        if W == 0 and aop in (1, 2): return reg, aop
        if (W == 0 and aop in (0, 3)) or (W == 1 and aop == 3): return reg, 3
        return None
    if (w & 0xfc00) == 0x9c00:                      # dspLDST
        W, aop, m, reg = (w >> 9) & 1, (w >> 7) & 3, (w >> 5) & 3, w & 7
        if W: return None
        if aop == 3 or m == 0: return reg, 3
        if m in (1, 2): return reg, m
        return None
    if (w & 0xf000) == 0x9000:                      # LDST
        W, Z, sz, reg = (w >> 9) & 1, (w >> 6) & 1, (w >> 10) & 3, w & 7
        if W == 0 and not (sz == 0 and Z): return reg, 3
        return None
    if (w & 0xe000) == 0xa000:                      # LDSTii
        W, op, reg = (w >> 12) & 1, (w >> 10) & 3, w & 7
        if W == 0 and op != 3: return reg, 3
        return None
    if (w & 0xfc00) == 0xb800:                      # LDSTiiFP
        W, reg = (w >> 9) & 1, w & 0xf
        if W == 0 and reg < 8: return reg, 3
    return None

def slot0_dst(w0, w1):
    """the data register slot 0's operation names as its destination (the field of each dsp32 class), or None"""
    if (w0 & 0xf7ff) == 0xc003 and (w1 & 0xfe00) == 0x1800: return None    # MNOP
    c = w0 & 0xf600
    if c == 0xc400 or c == 0xc600: return (w1 >> 9) & 7                    # dsp32alu, dsp32shift, dsp32shiftimm
    if (w0 & 0xf000) == 0xc000: return (w1 >> 6) & 7                       # dsp32mac, dsp32mult (when they write one)
    return None

recs, mem = ldr.image(sys.argv[1])
verbose = '-v' in sys.argv
tally = collections.Counter()
total = 0
for base in sorted(b for b in mem if (b >> 20) == 0x11a or (len(mem[b]) > 20000 and b >= 0x8c000000)):
    d = mem[base]
    pc = 0
    while pc + 2 <= len(d):
        w0 = d[pc] | d[pc + 1] << 8
        n = 2 if (w0 & 0xc000) != 0xc000 else 8 if (w0 & 0x0800) and (w0 & 0xe800) != 0xe800 else 4
        if n == 8 and (w0 & 0xf800) != 0xd800 and pc + 8 <= len(d):
            w = [int.from_bytes(d[pc + i:pc + i + 2], 'little') for i in range(0, 8, 2)]
            total += 1
            a, b, d0 = slot_write(w[2]), slot_write(w[3]), slot0_dst(w[0], w[1])
            kinds = []
            if a and b and a[0] == b[0]:
                kinds.append('two slots load one register: ' + ('different halves' if a[1] & b[1] == 0 else 'the same bits'))
            for s in (a, b):
                if s and s[1] != 3 and d0 == s[0]:
                    kinds.append('slot 0 names the register a slot loads half of')
            for k in set(kinds):
                tally[k] += 1
                if verbose: print('%08x: %s   %s' % (base + pc, ' '.join('%04x' % x for x in w), k))
        pc += n
print('%d multi-issue instructions' % total)
for k, v in tally.most_common(): print('%7d  %s' % (v, k))
