"""Reading and writing the kit's audio: op1emu's --audio-raw files and WAVs. Python 3 stdlib only.

An audio here is a pair of array('i') (left, right), each sample Q1.31 (full scale 2**31), at 44.1 kHz.

op1emu's --audio-raw FILE holds every block SPORT0 sends, from the first: 8 slots of 32-bit little-endian words a
frame, 64 frames a block. Slots 0 and 1 are the codec's left and right. Frame 0 of the file is the first frame of
SPORT's first block, so two runs line up frame for frame when their input is fed by block (--line-in).
"""
import array
import struct
import sys

FS = 44100
FULL = 2147483648.0          # Q1.31 full scale


def _ints(data):
    a = array.array('i')
    if a.itemsize != 4:
        raise RuntimeError('array("i") is not 32 bits on this platform')
    a.frombytes(data)
    if sys.byteorder != 'little':
        a.byteswap()
    return a


def load_raw(path, slots=(0, 1), nslots=8):
    """An --audio-raw file: the two slots (default the codec's left and right)."""
    with open(path, 'rb') as f:
        data = f.read()
    n = len(data) // (4 * nslots) * (4 * nslots)
    a = _ints(data[:n])
    return a[slots[0]::nslots], a[slots[1]::nslots]


def load_wav(path):
    """A WAV, PCM 16/24/32-bit or float 32-bit, mono or stereo (a mono file gives the same channel twice).
    Answers (left, right, rate)."""
    with open(path, 'rb') as f:
        d = f.read()
    if d[:4] != b'RIFF' or d[8:12] != b'WAVE':
        raise ValueError('%s is not a WAV' % path)
    pos, fmt, data = 12, None, None
    while pos + 8 <= len(d):
        cid, size = d[pos:pos + 4], struct.unpack_from('<I', d, pos + 4)[0]
        body = d[pos + 8:pos + 8 + size]
        if cid == b'fmt ':
            fmt = struct.unpack_from('<HHIIHH', body, 0)
            if fmt[0] == 0xFFFE and len(body) >= 26:            # WAVE_FORMAT_EXTENSIBLE: the sub-format's first word
                fmt = (struct.unpack_from('<H', body, 24)[0],) + fmt[1:]
        elif cid == b'data':
            data = body
        pos += 8 + size + (size & 1)
    if fmt is None or data is None:
        raise ValueError('%s: no fmt or data chunk' % path)
    tag, ch, rate, _, _, bits = fmt
    if tag == 1 and bits == 16:
        a = array.array('h'); a.frombytes(data[:len(data) // 2 * 2])
        if sys.byteorder != 'little': a.byteswap()
        s = array.array('i', (v << 16 for v in a))
    elif tag == 1 and bits == 24:
        n = len(data) // 3
        s = array.array('i', (int.from_bytes(data[3 * i:3 * i + 3], 'little', signed=True) << 8 for i in range(n)))
    elif tag == 1 and bits == 32:
        s = _ints(data[:len(data) // 4 * 4])
    elif tag == 3 and bits == 32:
        fl = array.array('f'); fl.frombytes(data[:len(data) // 4 * 4])
        if sys.byteorder != 'little': fl.byteswap()
        s = array.array('i', (_q31(v) for v in fl))
    else:
        raise ValueError('%s: only PCM 16/24/32-bit or float 32-bit (format %d, %d bits)' % (path, tag, bits))
    if ch == 1:
        return s, array.array('i', s), rate
    return s[0::ch], s[1::ch], rate


def _q31(v):
    x = int(round(v * FULL))
    return 2147483647 if x > 2147483647 else (-2147483648 if x < -2147483648 else x)


def load(path):
    """An --audio-raw file, a run folder (its out/audio.raw) or a WAV; answers (left, right)."""
    import os
    if os.path.isdir(path):
        for c in ('out/audio.raw', 'audio.raw'):
            if os.path.exists(os.path.join(path, c)):
                return load_raw(os.path.join(path, c))
        raise ValueError('%s: no audio.raw in it' % path)
    if path.lower().endswith('.wav'):
        l, r, rate = load_wav(path)
        if rate != FS:
            raise ValueError('%s: %d Hz; the kit compares at 44100 Hz' % (path, rate))
        return l, r
    return load_raw(path)


def write_wav(path, chans, bits=24, scale=1.0):
    """chans: a list of sequences of numbers in Q1.31 units (ints or floats, any range). bits 16/24/32 PCM (clipped)
    or 'float' (IEEE 32-bit, not clipped: for a difference that can pass full scale). scale multiplies first."""
    n = min(len(c) for c in chans)
    nch = len(chans)
    if bits == 'float':
        fl = array.array('f', bytes(4 * n * nch))
        k = scale / FULL
        for c, ch in enumerate(chans):
            fl[c::nch] = array.array('f', (v * k for v in ch[:n]))
        if sys.byteorder != 'little': fl.byteswap()
        data, tag, width = fl.tobytes(), 3, 4
    else:
        width = bits // 8
        lim = (1 << (bits - 1)) - 1
        shift = 32 - bits
        out = bytearray(width * n * nch)
        for c, ch in enumerate(chans):
            for i in range(n):
                v = int(round(ch[i] * scale)) >> shift
                v = lim if v > lim else (-lim - 1 if v < -lim - 1 else v)
                o = (i * nch + c) * width
                out[o:o + width] = v.to_bytes(width, 'little', signed=True)
        data, tag = bytes(out), 1
    fmt = struct.pack('<HHIIHH', tag, nch, FS, FS * nch * width, nch * width, 8 * width)
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 4 + 8 + len(fmt) + 8 + len(data)) + b'WAVE')
        f.write(b'fmt ' + struct.pack('<I', len(fmt)) + fmt)
        f.write(b'data' + struct.pack('<I', len(data)) + data)
