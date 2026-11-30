"""Read a Blackfin+ LDR boot stream into records (shared by the emulator's tools)."""
import struct
from functools import reduce
from operator import xor


def parse(data):
    out, off = [], 0
    while off < len(data):
        raw = data[off:off + 16]
        code, target, count, arg = struct.unpack('<IIII', raw)
        assert code >> 24 == 0xad and reduce(xor, raw) == 0, 'bad header at 0x%x' % off
        fill = bool(code & 0x100)
        stored = 0 if fill else count
        out.append(dict(index=len(out), code=code & 0xffff, target=target, count=count, arg=arg, fill=fill,
                        payload=data[off + 16:off + 16 + stored]))
        off += 16 + stored
        if code & 0x8000:
            break
    return out


def image(path):
    """{base: bytearray} of the stored (non-fill) records, merged where they touch."""
    recs = parse(open(path, 'rb').read())
    mem = {}
    for r in recs:
        if r['fill'] or not r['count'] or r['code'] & 0x1000:
            continue
        mem[r['target']] = bytearray(r['payload'])
    return recs, mem
