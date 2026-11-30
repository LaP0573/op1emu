"""Test signals for the line input (op1emu --line-in), generated, deterministic, Python 3 stdlib only.

The file starts with silence (default 10 s: op1emu puts the cable into the line jack at 5 s of the unit's time, and
any keys of the input script should happen before the music), then the program's parts with 0.5 s of silence between
them, then silence to the end. op1emu loops the file, so it should be at least as long as the run: --seconds pads it.

Parts (name: what it shows):
  sine      1 kHz at -18 dBFS, 2 s: level, distortion
  steps     1 kHz at -42, -30, -18, -9, -3 dBFS, 0.8 s each: a compressor's or clipper's static curve
  sweep     a log sweep 20 Hz to 20 kHz at -18 dBFS, 4 s: frequency response
  noise     pink noise at -20 dBFS RMS, 3 s: spectral balance (band energies)
  bursts    decaying noise hits and 2 kHz tone bursts, 4 s: attack and release (the envelope's p95/p10, crest)
  chord     A2 E3 A3 C#4 E4 at -24 dBFS each, 3 s: intermodulation, a dense steady signal
  stereo    a 440 Hz tone left only, then 660 Hz right only, 1 s each: channel routing, side/mid

Writes WAV (44.1 kHz stereo, 32-bit PCM) and FILE.json beside it: every part's start and end in seconds of the file.
"""
import array
import json
import math
import random
import sys

FS = 44100
PARTS = ['sine', 'steps', 'sweep', 'noise', 'bursts', 'chord', 'stereo']


def _a(dbfs):
    return 10 ** (dbfs / 20)


def part(name, rnd):
    """Answers (left, right) lists of floats in [-1, 1]."""
    if name == 'sine':
        n = 2 * FS; g = _a(-18)
        x = [g * math.sin(2 * math.pi * 1000 * i / FS) for i in range(n)]
        return x, list(x)
    if name == 'steps':
        x = []
        for lv in (-42, -30, -18, -9, -3):
            g = _a(lv)
            x += [g * math.sin(2 * math.pi * 1000 * i / FS) for i in range(int(0.8 * FS))]
        return x, list(x)
    if name == 'sweep':
        n = 4 * FS; g = _a(-18); f0, f1 = 20.0, 20000.0; T = n / FS; k = math.log(f1 / f0)
        x = [g * math.sin(2 * math.pi * f0 * T / k * (math.exp(k * i / n) - 1)) for i in range(n)]
        return x, list(x)
    if name == 'noise':
        n = 3 * FS
        b = [0.0] * 7; xs = []
        for _ in range(n):                                   # Paul Kellet's pink filter on white noise
            w = rnd.uniform(-1, 1)
            b[0] = 0.99886 * b[0] + w * 0.0555179; b[1] = 0.99332 * b[1] + w * 0.0750759
            b[2] = 0.96900 * b[2] + w * 0.1538520; b[3] = 0.86650 * b[3] + w * 0.3104856
            b[4] = 0.55000 * b[4] + w * 0.5329522; b[5] = -0.7616 * b[5] - w * 0.0168980
            xs.append(b[0] + b[1] + b[2] + b[3] + b[4] + b[5] + b[6] + w * 0.5362); b[6] = w * 0.115926
        rms = math.sqrt(sum(v * v for v in xs) / n); g = _a(-20) / rms
        x = [v * g for v in xs]
        return x, list(x)
    if name == 'bursts':
        n = 4 * FS; x = [0.0] * n
        for k in range(8):                                     # 8 hits, 0.5 s apart: noise with a 60 ms decay at -6 dBFS
            s = k * FS // 2
            if k % 2 == 0:
                for i in range(int(0.4 * FS)):
                    x[s + i] += _a(-6) * math.exp(-i / (0.06 * FS)) * rnd.uniform(-1, 1)
            else:                                              # a 2 kHz tone burst, 100 ms at -9 dBFS, 2 ms ramps
                m = int(0.1 * FS); r = int(0.002 * FS)
                for i in range(m):
                    e = min(1.0, i / r, (m - i) / r)
                    x[s + i] += _a(-9) * e * math.sin(2 * math.pi * 2000 * i / FS)
        return x, list(x)
    if name == 'chord':
        n = 3 * FS; g = _a(-24); fr = [110.0, 164.81, 220.0, 277.18, 329.63]
        x = [g * sum(math.sin(2 * math.pi * f * i / FS) for f in fr) for i in range(n)]
        return x, list(x)
    if name == 'stereo':
        n = FS; g = _a(-18)
        l = [g * math.sin(2 * math.pi * 440 * i / FS) for i in range(n)] + [0.0] * n
        r = [0.0] * n + [g * math.sin(2 * math.pi * 660 * i / FS) for i in range(n)]
        return l, r
    raise ValueError('no part %r (parts: %s)' % (name, ', '.join(PARTS)))


def make(out, parts=None, lead=10.0, gap=0.5, seconds=None, seed=1):
    parts = parts or PARTS
    rnd = random.Random(seed)
    L = [0.0] * int(lead * FS); R = list(L)
    marks = []
    for p in parts:
        l, r = part(p, rnd)
        marks.append({'part': p, 'from_s': len(L) / FS, 'to_s': (len(L) + len(l)) / FS})
        L += l; R += r
        L += [0.0] * int(gap * FS); R += [0.0] * int(gap * FS)
    if seconds and len(L) < int(seconds * FS):
        pad = int(seconds * FS) - len(L); L += [0.0] * pad; R += [0.0] * pad
    a = array.array('i', bytes(8 * len(L)))
    for i in range(len(L)):
        a[2 * i] = int(round(max(-1.0, min(1.0, L[i])) * 2147483647))
        a[2 * i + 1] = int(round(max(-1.0, min(1.0, R[i])) * 2147483647))
    if sys.byteorder != 'little':
        a.byteswap()
    import struct
    data = a.tobytes()
    fmt = struct.pack('<HHIIHH', 1, 2, FS, FS * 8, 8, 32)
    with open(out, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 4 + 8 + 16 + 8 + len(data)) + b'WAVE' + b'fmt ' + struct.pack('<I', 16) + fmt)
        f.write(b'data' + struct.pack('<I', len(data)) + data)
    info = {'file': out, 'seconds': len(L) / FS, 'lead_s': lead, 'seed': seed, 'parts': marks}
    with open(out + '.json', 'w') as f:
        json.dump(info, f, indent=1)
    return info
