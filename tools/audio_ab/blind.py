"""Blind listening files: A and B over a window, one common gain (the louder peak to -1 dBFS, so the level difference
between them stays), 24-bit WAVs named X and Y by a random mapping that is written only to key.txt. With abx N, also
A.wav and B.wav named, and N trials X1..XN, each A or B at random (the key says which)."""
import datetime
import os
import random

import audio
import figures as F


def make(a, b, out, frm=0.0, to=None, seed=None, abx=0, labels=('A', 'B'), log=print):
    FS = F.FS
    n = min(len(a[0]), len(b[0]))
    lo, hi = int(frm * FS), (min(n, int(to * FS)) if to else n)
    xs = {'A': F.window(a, lo, hi), 'B': F.window(b, lo, hi)}
    pk = max(max(max(map(abs, ch)) if len(ch) else 0 for ch in x) for x in xs.values())
    if pk == 0:
        raise ValueError('both sides are silent in that window')
    g = 10 ** (-1 / 20) * F.FULL / pk
    os.makedirs(out, exist_ok=True)
    rnd = random.SystemRandom() if seed is None else random.Random(seed)
    xy = ['A', 'B']; rnd.shuffle(xy)
    for nm, side in (('X', xy[0]), ('Y', xy[1])):
        audio.write_wav(os.path.join(out, nm + '.wav'), list(xs[side]), bits=24, scale=g)
    key = ['X is %s (%s)' % (xy[0], labels[0] if xy[0] == 'A' else labels[1]),
           'Y is %s (%s)' % (xy[1], labels[0] if xy[1] == 'A' else labels[1])]
    if abx:
        for side in ('A', 'B'):
            audio.write_wav(os.path.join(out, side + '.wav'), list(xs[side]), bits=24, scale=g)
        for i in range(1, abx + 1):
            side = rnd.choice('AB')
            audio.write_wav(os.path.join(out, 'X%d.wav' % i), list(xs[side]), bits=24, scale=g)
            key.append('X%d is %s' % (i, side))
    key.append('(made %s; window %.3f..%.3f s; common gain %+.2f dB; A = %s, B = %s; X and Y the same samples: %s)' % (
        datetime.datetime.now().isoformat(timespec='seconds'), lo / FS, hi / FS, F.db(g), labels[0], labels[1],
        xs['A'][0] == xs['B'][0] and xs['A'][1] == xs['B'][1]))
    with open(os.path.join(out, 'key.txt'), 'w') as f:
        f.write('\n'.join(key) + '\n')
    log('blind files in %s (X.wav, Y.wav%s); the key is key.txt: do not open it before listening' % (out, ', A.wav, B.wav, X1..X%d.wav' % abx if abx else ''))
