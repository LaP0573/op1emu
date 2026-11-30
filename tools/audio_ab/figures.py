"""The comparisons and figures of the kit. Python 3 stdlib only; numpy is used when it is there (faster, same answers
to the reported precision). Inputs are (left, right) pairs of Q1.31 sequences (audio.py).

- identity(): sample for sample, the first differing frame, how many differ, the most |difference|, the RMS of the
  difference. Meaningful only when both sides were fed the same input from the same block (a --line-in source).
- best_shift(): the whole-frame shift of B against A that leaves the least residual (for key-timed sources).
- figures(): what survives timing jitter: peak, RMS, crest, the 10 ms envelope's p95 over p10, BS.1770 loudness,
  side over mid, octave-band energies.
- null(): the residual of A - B against A, plain and gain-matched.
"""
import array
import cmath
import math

try:
    import numpy as np
except Exception:                     # numpy is optional
    np = None

FS = 44100
FULL = 2147483648.0
FLOOR_DB = -200.0


def db(x):
    return 20 * math.log10(x) if x > 0 else FLOOR_DB


def dbfs(x):
    return db(x / FULL)


def _np(a):
    return np.frombuffer(a, dtype=np.int32).astype(np.int64) if isinstance(a, array.array) else np.asarray(a, dtype=np.int64)


def window(x, lo, hi):
    """Frames [lo, hi) of a pair; hi None: to the end."""
    l, r = x
    return l[lo:hi], r[lo:hi]


def first_nonzero(x):
    """The first frame where either channel is not 0, or None."""
    l, r = x
    if np is not None:
        nz = np.nonzero((_np(l) != 0) | (_np(r) != 0))[0]
        return int(nz[0]) if len(nz) else None
    for i in range(min(len(l), len(r))):
        if l[i] or r[i]:
            return i
    return None


def identity(a, b):
    """Sample for sample over the frames both have. Answers a dict: frames, identical, first (frame), ndiff (frames),
    max_abs (Q1.31 units), max_dbfs, diff_rms_dbfs."""
    n = min(len(a[0]), len(b[0]))
    if np is not None:
        d = np.stack([_np(a[0][:n]) - _np(b[0][:n]), _np(a[1][:n]) - _np(b[1][:n])], axis=1)
        nz = np.nonzero(np.any(d != 0, axis=1))[0]
        mx = int(np.abs(d).max()) if n else 0
        rms = float(np.sqrt(np.mean(d.astype(np.float64) ** 2))) if n else 0.0
        first, nd = (int(nz[0]) if len(nz) else None), int(len(nz))
    else:
        first, nd, mx, ss = None, 0, 0, 0.0
        al, ar, bl, br = a[0], a[1], b[0], b[1]
        if al[:n] == bl[:n] and ar[:n] == br[:n]:          # array equality runs in C: the common case is quick
            pass
        else:
            for i in range(n):
                dl, dr = al[i] - bl[i], ar[i] - br[i]
                if dl or dr:
                    if first is None:
                        first = i
                    nd += 1
                    m = max(abs(dl), abs(dr))
                    if m > mx:
                        mx = m
                    ss += dl * dl + dr * dr
        rms = math.sqrt(ss / (2 * n)) if n else 0.0
    return {'frames': n, 'identical': first is None, 'first': first, 'first_s': None if first is None else first / FS,
            'ndiff': nd, 'max_abs': mx, 'max_dbfs': dbfs(mx), 'diff_rms_dbfs': dbfs(rms)}


def _resid(al, bl, off, lo, m):
    """Sum of squares of A[lo+off .. +m] - B[lo .. +m] (left channel)."""
    if np is not None:
        d = _np(al[lo + off:lo + off + m]) - _np(bl[lo:lo + m])
        return float(np.dot(d.astype(np.float64), d.astype(np.float64)))
    s = 0.0
    for i in range(m):
        v = al[lo + off + i] - bl[lo + i]
        s += float(v) * v
    return s


def best_shift(a, b, max_frames=4096, step=64, probe_s=1.0):
    """The shift k (frames; A[i + k] against B[i]) within +-max_frames, in steps of `step` (64: whole blocks, where a
    key-timed source lands), that leaves the least residual over probe_s seconds from A's first signal. Answers
    (k, residual over A's energy in dB) or (0, None) when A is silent."""
    lo = first_nonzero(b)
    if lo is None:
        return 0, None
    lo = max(lo, max_frames)
    m = int(probe_s * FS)
    if lo + m + max_frames > min(len(a[0]), len(b[0])):
        m = min(len(a[0]), len(b[0])) - lo - max_frames
        if m <= 0:
            return 0, None
    if np is not None:
        v = _np(b[0][lo:lo + m]).astype(np.float64)
        e = float(np.dot(v, v))
    else:
        e = sum(float(v) * v for v in b[0][lo:lo + m])
    best = None
    for k in range(-max_frames, max_frames + 1, step):
        r = _resid(a[0], b[0], k, lo, m)
        if best is None or r < best[1]:
            best = (k, r)
    return best[0], (10 * math.log10(best[1] / e) if best[1] > 0 and e > 0 else FLOOR_DB)


def shifted(a, b, k):
    """A and B cut so that A[i + k] lines up with B[i]."""
    if k >= 0:
        return (a[0][k:], a[1][k:]), b
    return a, (b[0][-k:], b[1][-k:])


# ---- figures ----

def _floats(ch):
    return [v / FULL for v in ch]


def _biquad(x, b, a):
    b0, b1, b2 = b; a1, a2 = a
    y = [0.0] * len(x)
    x1 = x2 = y1 = y2 = 0.0
    for i, v in enumerate(x):
        o = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
        x2, x1, y2, y1 = x1, v, y1, o
        y[i] = o
    return y


def _kcoefs():
    """BS.1770-4's K-weighting at FS: Brecher's analog prototype through the bilinear transform (the design that gives
    ITU's own coefficients at 48 kHz exactly): a high shelf, then a high-pass. Answers two (b, [a1, a2]) stages."""
    G, Q, fc = 3.999843853973347, 0.7071752369554196, 1681.974450955533
    K = math.tan(math.pi * fc / FS); Vh = 10 ** (G / 20); Vb = Vh ** 0.4996667741545416
    a0 = 1 + K / Q + K * K
    s1 = ([(Vh + Vb * K / Q + K * K) / a0, 2 * (K * K - Vh) / a0, (Vh - Vb * K / Q + K * K) / a0],
          [2 * (K * K - 1) / a0, (1 - K / Q + K * K) / a0])
    Q2, fc2 = 0.5003270373238773, 38.13547087602444
    K = math.tan(math.pi * fc2 / FS); a0 = 1 + K / Q2 + K * K
    s2 = ([1.0, -2.0, 1.0], [2 * (K * K - 1) / a0, (1 - K / Q2 + K * K) / a0])
    return s1, s2


def _kweight(x):
    s1, s2 = _kcoefs()
    try:
        from scipy import signal          # optional; the loop below gives the same result
        y = signal.lfilter(s1[0], [1.0] + s1[1], x)
        return list(signal.lfilter(s2[0], [1.0] + s2[1], y))
    except Exception:
        return _biquad(_biquad(list(x), *s1), *s2)


def lufs(l, r):
    """Integrated loudness, BS.1770-4 (400 ms blocks, 75 % overlap, -70 LUFS and -10 LU gates)."""
    yl, yr = _kweight(l), _kweight(r)
    blk, hop = int(0.4 * FS), int(0.1 * FS)
    if np is not None:
        ql, qr = np.cumsum(np.concatenate([[0.0], np.asarray(yl) ** 2])), np.cumsum(np.concatenate([[0.0], np.asarray(yr) ** 2]))
        z = [((ql[i + blk] - ql[i]) + (qr[i + blk] - qr[i])) / blk for i in range(0, len(yl) - blk + 1, hop)]
    else:
        ql = [0.0]; qr = [0.0]
        for v in yl: ql.append(ql[-1] + v * v)
        for v in yr: qr.append(qr[-1] + v * v)
        z = [((ql[i + blk] - ql[i]) + (qr[i + blk] - qr[i])) / blk for i in range(0, len(yl) - blk + 1, hop)]
    loud = [(-0.691 + 10 * math.log10(v)) if v > 0 else -999 for v in z]
    z1 = [v for v, L in zip(z, loud) if L > -70]
    if not z1:
        return None
    g = -0.691 + 10 * math.log10(sum(z1) / len(z1)) - 10
    z2 = [v for v, L in zip(z, loud) if L > -70 and L > g]
    return -0.691 + 10 * math.log10(sum(z2) / len(z2))


def _fft(x):
    """In-place iterative radix-2 FFT of a list of complex numbers (len a power of 2)."""
    n = len(x)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit; bit >>= 1
        j |= bit
        if i < j:
            x[i], x[j] = x[j], x[i]
    size = 2
    while size <= n:
        w = cmath.exp(-2j * math.pi / size)
        half = size // 2
        tw = [w ** k for k in range(half)]
        for s in range(0, n, size):
            for k in range(half):
                u = x[s + k]; t = tw[k] * x[s + k + half]
                x[s + k] = u + t; x[s + k + half] = u - t
        size *= 2
    return x


BANDS = [31.5, 63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]     # octave bands' centres, Hz


def bands(l, r, nfft=4096, max_frames_used=48):
    """Octave-band energies (dB re full scale, power summed over the band, Hann-windowed Welch average of the mid
    signal). Without numpy at most max_frames_used frames, spread over the window, are taken."""
    n = min(len(l), len(r))
    if n < nfft:
        return None
    hann = [0.5 - 0.5 * math.cos(2 * math.pi * i / nfft) for i in range(nfft)]
    starts = list(range(0, n - nfft + 1, nfft // 2))
    if np is None and len(starts) > max_frames_used:
        stepf = len(starts) / max_frames_used
        starts = [starts[int(i * stepf)] for i in range(max_frames_used)]
    acc = [0.0] * (nfft // 2 + 1)
    if np is not None:
        m = (_np(l[:n]).astype(np.float64) + _np(r[:n]).astype(np.float64)) / (2 * FULL)
        w = np.asarray(hann)
        for s in starts:
            acc += np.abs(np.fft.rfft(m[s:s + nfft] * w)) ** 2
        acc = list(acc)
    else:
        for s in starts:
            seg = [complex((l[s + i] + r[s + i]) / (2 * FULL) * hann[i]) for i in range(nfft)]
            X = _fft(seg)
            for k in range(nfft // 2 + 1):
                acc[k] += abs(X[k]) ** 2
    norm = len(starts) * sum(h * h for h in hann) * nfft / 4     # Parseval, one side: a full-scale sine -> 0 dB in its band
    out = {}
    for c in BANDS:
        lo, hi = c / math.sqrt(2), min(c * math.sqrt(2), FS / 2)
        e = sum(acc[k] for k in range(len(acc)) if lo <= k * FS / nfft < hi)
        out['%g' % c] = 10 * math.log10(e / norm) if e > 0 else FLOOR_DB
    return out


def _pct(sorted_v, p):
    if not sorted_v:
        return 0.0
    k = (len(sorted_v) - 1) * p / 100.0
    f = int(k); c = min(f + 1, len(sorted_v) - 1)
    return sorted_v[f] + (sorted_v[c] - sorted_v[f]) * (k - f)


def figures(x, with_bands=True, with_lufs=True):
    """Level figures of a pair over its whole length (dB values; None when silent)."""
    l, r = x
    n = min(len(l), len(r))
    if n == 0:
        return None
    if np is not None:
        L, R = _np(l[:n]).astype(np.float64), _np(r[:n]).astype(np.float64)
        pk = float(max(np.abs(L).max(), np.abs(R).max()))
        ss = float(np.dot(L, L) + np.dot(R, R))
        e10 = ((L ** 2 + R ** 2) / 2)[:n // 441 * 441].reshape(-1, 441).mean(axis=1)
        env = sorted(float(v) for v in np.sqrt(e10))
        mid, side = (L + R) / 2, (L - R) / 2
        sm = float(np.dot(mid, mid)); ssd = float(np.dot(side, side))
    else:
        pk = float(max(max(map(abs, l[:n])), max(map(abs, r[:n]))))
        ss = float(sum(float(v) * v for v in l[:n]) + sum(float(v) * v for v in r[:n]))
        env = []
        for s in range(0, n - 440, 441):
            e = 0.0
            for i in range(s, s + 441):
                e += float(l[i]) * l[i] + float(r[i]) * r[i]
            env.append(math.sqrt(e / 882))
        env.sort()
        sm = ssd = 0.0
        for i in range(n):
            m_, s_ = (l[i] + r[i]) / 2.0, (l[i] - r[i]) / 2.0
            sm += m_ * m_; ssd += s_ * s_
    rms = math.sqrt(ss / (2 * n))
    live = [v for v in env if v > FULL * 1e-6]            # 10 ms blocks above -120 dBFS
    f = {'frames': n, 'seconds': n / FS, 'peak_dbfs': dbfs(pk), 'rms_dbfs': dbfs(rms),
         'crest_db': (db(pk / rms) if rms > 0 else None),
         'env_p95_dbfs': dbfs(_pct(live, 95)) if live else None, 'env_p10_dbfs': dbfs(_pct(live, 10)) if live else None,
         'env_p95_over_p10_db': (db(_pct(live, 95) / _pct(live, 10)) if live and _pct(live, 10) > 0 else None),
         'side_over_mid_db': (10 * math.log10(ssd / sm) if sm > 0 and ssd > 0 else None)}
    if with_lufs:
        f['lufs'] = lufs(_floats(l[:n]), _floats(r[:n])) if n >= int(0.4 * FS) else None
    if with_bands:
        f['bands_db'] = bands(l[:n], r[:n])
    return f


def null(a, b):
    """The residual A - B: its RMS against A's (dB), and after B is scaled by the least-squares gain (that gain in dB):
    a residual that only the gain-matched figure removes is a level change, not a change of sound."""
    n = min(len(a[0]), len(b[0]))
    if np is not None:
        A = np.concatenate([_np(a[0][:n]), _np(a[1][:n])]).astype(np.float64)
        B = np.concatenate([_np(b[0][:n]), _np(b[1][:n])]).astype(np.float64)
        aa, bb, ab = float(A @ A), float(B @ B), float(A @ B)
        d = A - B; dd = float(d @ d)
    else:
        aa = bb = ab = dd = 0.0
        for ca, cb in ((a[0], b[0]), (a[1], b[1])):
            for i in range(n):
                x, y = float(ca[i]), float(cb[i])
                aa += x * x; bb += y * y; ab += x * y; dd += (x - y) ** 2
    if aa == 0:
        return {'residual_db': None, 'gain_matched_residual_db': None, 'gain_db': None}
    g = ab / bb if bb > 0 else 0.0
    rg = aa - 2 * g * ab + g * g * bb            # |A - gB|^2
    return {'residual_db': 10 * math.log10(dd / aa) if dd > 0 else FLOOR_DB,
            'gain_matched_residual_db': 10 * math.log10(rg / aa) if rg > aa * 1e-20 else FLOOR_DB,
            'gain_db': db(g) if g > 0 else None}


def segments(n, seg_s):
    step = int(seg_s * FS)
    return [(s, min(s + step, n)) for s in range(0, n, step) if min(s + step, n) - s >= FS // 10]
