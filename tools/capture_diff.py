"""Compare a capture of the unit's memory with the emulator's dump of the same regions.

    python3 -I tools/capture_diff.py UNIT_CAPTURE DUMP [--ldr LDR] [--regions FILE] [--pages]

UNIT_CAPTURE is a capture folder (research/unit-capture.md, "The capture's format": memory/l1a.bin, l1b.bin,
scratch.bin, l2.bin, ddr-hashes.bin, ddr.bin + ddr-pages.txt); DUMP is what `op1emu --dump-at MS DIR` wrote (the same
files, ddr.bin whole). Prints, for L1 data A and B, scratch and L2, the runs of differing bytes; for DDR, each page as
the same (both hashes equal), both zeros, both the image's own bytes, or different, the different pages grouped in
runs, each with the region it falls in when --regions names one (a text file: `LO HI name` a line, hex addresses).

Nothing of the unit is in this file: it reads the user's own capture.
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ldr  # noqa: E402

PAGE = 4096
DDR = 0x80000000


def fnv_words(b):
    h = 2166136261
    for (w,) in struct.iter_unpack('<I', b):
        h = ((h ^ w) * 16777619) & 0xffffffff
    return h


def image_pages(path):
    """{page index: the page's bytes as the LDR's records lay it down (fills included)} for DDR pages"""
    recs = ldr.parse(open(path, 'rb').read())
    pages = {}
    for r in recs:
        if not r['count'] or r['code'] & 0x1000:
            continue
        t, n = r['target'], r['count']
        if not (DDR <= t < DDR + 0x10000000):
            continue
        data = (struct.pack('<I', r['arg']) * ((n + 3) // 4))[:n] if r['fill'] else r['payload']
        for i in range(0, n):
            a = t + i
            pg = (a - DDR) // PAGE
            if pg not in pages:
                pages[pg] = bytearray(PAGE)
            pages[pg][(a - DDR) % PAGE] = data[i]
    return pages


def unit_kind(b, ldr_bytes, pg):
    """what a page of the unit holds, when its bytes were read: 'power-up' for DRAM never written since power-on (its
    cells' pattern: many 0x55 and 0xaa bytes among all values), 'ldr-copy' for the bootloader's copy of the firmware
    file (the same bytes as open-field-os.ldr from 0x8a000000), else 'data'"""
    if ldr_bytes is not None:
        off = DDR + pg * PAGE - 0x8a000000
        if 0 <= off < len(ldr_bytes) and b[:min(PAGE, len(ldr_bytes) - off)] == ldr_bytes[off:off + PAGE]:
            return 'ldr-copy'
    n55 = b.count(0x55) + b.count(0xaa)
    if n55 >= PAGE // 10 and len(set(b)) >= 100:
        return 'power-up'
    return 'data'


def runs_of(diff_idx):
    out = []
    for i in diff_idx:
        if out and i - out[-1][1] <= 16:
            out[-1][1] = i
        else:
            out.append([i, i])
    return out


def region_of(regions, a):
    for lo, hi, name in regions:
        if lo <= a < hi:
            return name
    return ''


def compare_small(name, base, ua, ea, regions, show):
    n = min(len(ua), len(ea))
    idx = [i for i in range(n) if ua[i] != ea[i]]
    print('%-8s %08x %7d bytes: %7d differ (%.1f%%)' % (name, base, n, len(idx), 100.0 * len(idx) / max(n, 1)))
    for lo, hi in runs_of(idx)[:show]:
        cnt = sum(1 for i in idx if lo <= i <= hi)
        print('    %08x..%08x %6d bytes, %6d differ  %s' % (base + lo, base + hi, hi - lo + 1, cnt,
                                                          region_of(regions, base + lo)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('unit')
    ap.add_argument('dump')
    ap.add_argument('--ldr', default=os.path.join(os.path.dirname(__file__), '..', '..', 'unit', 'install-folder',
                                                  'open-field-os.ldr'))
    ap.add_argument('--regions')
    ap.add_argument('--show', type=int, default=40)
    ap.add_argument('--pages', action='store_true', help='list every different DDR page')
    a = ap.parse_args()
    regions = []
    if a.regions:
        for line in open(a.regions):
            p = line.split(None, 2)
            if len(p) >= 2 and not line.startswith('#'):
                regions.append((int(p[0], 16), int(p[1], 16), p[2].strip() if len(p) > 2 else ''))
    um, em = os.path.join(a.unit, 'memory'), os.path.join(a.dump, 'memory')
    for name, base in (('l1a', 0x11800000), ('l1b', 0x11900000), ('scratch', 0x11b00000), ('l2', 0x08000000)):
        fu, fe = os.path.join(um, name + '.bin'), os.path.join(em, name + '.bin')
        if os.path.exists(fu) and os.path.exists(fe):
            compare_small(name, base, open(fu, 'rb').read(), open(fe, 'rb').read(), regions, a.show)
    uh = open(os.path.join(um, 'ddr-hashes.bin'), 'rb').read()
    eh = open(os.path.join(em, 'ddr-hashes.bin'), 'rb').read()
    uh = struct.unpack('<%dI' % (len(uh) // 4), uh)
    eh = struct.unpack('<%dI' % (len(eh) // 4), eh)
    zero = fnv_words(bytes(PAGE))
    img = {pg: fnv_words(bytes(b)) for pg, b in image_pages(a.ldr).items()}
    unit_read = set()
    pf = os.path.join(um, 'ddr-pages.txt')
    if os.path.exists(pf):
        unit_read = {(int(l, 16) - DDR) // PAGE for l in open(pf) if l.strip()}
    udd = open(os.path.join(um, 'ddr.bin'), 'rb')
    edd = open(os.path.join(em, 'ddr.bin'), 'rb')
    ldr_bytes = open(a.ldr, 'rb').read()
    cats = {'same: both zeros': 0, 'same: both the image': 0, 'same: other content': 0, 'differ': 0}
    diff_pages = []
    for pg in range(min(len(uh), len(eh))):
        if uh[pg] == eh[pg]:
            k = 'same: both zeros' if uh[pg] == zero else 'same: both the image' if img.get(pg) == uh[pg] else 'same: other content'
            cats[k] += 1
            continue
        cats['differ'] += 1
        kind_u = 'zeros' if uh[pg] == zero else 'image' if img.get(pg) == uh[pg] else 'data'
        kind_e = 'zeros' if eh[pg] == zero else 'image' if img.get(pg) == eh[pg] else 'data'
        nb = -1
        if pg in unit_read:
            udd.seek(pg * PAGE)
            edd.seek(pg * PAGE)
            ub, eb = udd.read(PAGE), edd.read(PAGE)
            nb = sum(1 for i in range(PAGE) if ub[i] != eb[i])
            if kind_u == 'data':
                kind_u = unit_kind(ub, ldr_bytes, pg)
        diff_pages.append((pg, kind_u, kind_e, nb))
    print('ddr: %d pages of 4 KiB:' % min(len(uh), len(eh)))
    for k, v in cats.items():
        print('    %-24s %6d pages (%.1f MiB)' % (k, v, v * PAGE / 1048576))
    # runs of different pages, with what each side holds
    runs = []
    for pg, ku, ke, nb in diff_pages:
        if runs and pg == runs[-1]['hi'] + 1 and runs[-1]['kinds'] == (ku, ke):
            runs[-1]['hi'] = pg
            runs[-1]['bytes'] += max(nb, 0)
            runs[-1]['known'] += nb >= 0
        else:
            runs.append({'lo': pg, 'hi': pg, 'kinds': (ku, ke), 'bytes': max(nb, 0), 'known': int(nb >= 0)})
    by_kind = {}
    for r in runs:
        by_kind[r['kinds']] = by_kind.get(r['kinds'], 0) + r['hi'] - r['lo'] + 1
    print('ddr: different pages by what the unit and the emulator hold there:')
    for k, v in sorted(by_kind.items(), key=lambda x: -x[1]):
        print('    unit %-6s emulator %-6s %6d pages' % (k[0], k[1], v))
    if regions:
        by_region = {}
        for pg, ku, ke, nb in diff_pages:
            k = (region_of(regions, DDR + pg * PAGE) or '(no region)', ku, ke)
            by_region[k] = by_region.get(k, 0) + 1
        print('ddr: different pages by region:')
        for k, v in sorted(by_region.items(), key=lambda x: (x[0][0], -x[1])):
            print('    %-44s unit %-8s emulator %-6s %6d pages (%.1f MiB)' % (k[0][:44], k[1], k[2], v, v * PAGE / 1048576))
    print('ddr: runs of different pages (largest first):')
    for r in sorted(runs, key=lambda r: -(r['hi'] - r['lo']))[:a.show]:
        lo, hi = DDR + r['lo'] * PAGE, DDR + (r['hi'] + 1) * PAGE
        print('    %08x..%08x %6d KiB  unit %-8s emulator %-5s %s%s' % (
            lo, hi - 1, (hi - lo) // 1024, r['kinds'][0], r['kinds'][1],
            ('bytes differing in the pages read: %d of %d' % (r['bytes'], r['known'] * PAGE)) if r['known'] else '',
            ('  ' + region_of(regions, lo)) if regions else ''))
    if a.pages:
        for pg, ku, ke, nb in diff_pages:
            print('page %08x unit %s emulator %s %s' % (DDR + pg * PAGE, ku, ke, nb))


if __name__ == '__main__':
    main()
