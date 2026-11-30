"""Compare two outputs (A and B) and write the report. Used by `ab.py run` and `ab.py compare`."""
import json
import math
import os

import audio
import figures as F

FS = F.FS


def _r(v, k=2):
    return None if v is None else round(v, k)


def _delta(a, b):
    return None if a is None or b is None else b - a


def load_marks(path):
    """A generated signal's part list (signals.py writes FILE.wav.json), or None."""
    if path and os.path.exists(path + '.json'):
        with open(path + '.json') as f:
            return json.load(f)
    return None


FIG_KEYS = ['peak_dbfs', 'rms_dbfs', 'crest_db', 'env_p95_over_p10_db', 'env_p95_dbfs', 'env_p10_dbfs', 'lufs', 'side_over_mid_db']


def compare(a, b, frm=0.0, to=None, seg_s=5.0, marks=None, shift=False, max_shift=4096, tol_db=0.1, wav_dir=None,
            labels=('A', 'B')):
    """a, b: (left, right) pairs. Answers the report as a dict."""
    rep = {'labels': list(labels), 'numpy': F.np is not None, 'tolerance_db': tol_db}
    if shift:
        k, res = F.best_shift(a, b, max_frames=max_shift)
        rep['shift'] = {'frames': k, 'seconds': k / FS, 'residual_db_at_best': _r(res)}
        a, b = F.shifted(a, b, k)
    n = min(len(a[0]), len(b[0]))
    lo = int(frm * FS)
    hi = min(n, int(to * FS)) if to else n
    if hi <= lo:
        raise ValueError('nothing to compare: %d frames in common, window %.2f..%s s' % (n, frm, to))
    wa, wb = F.window(a, lo, hi), F.window(b, lo, hi)
    rep['window'] = {'from_s': lo / FS, 'to_s': hi / FS, 'frames': hi - lo,
                     'a_frames_total': len(a[0]), 'b_frames_total': len(b[0])}
    ident = F.identity(wa, wb)
    if ident['first'] is not None:
        ident['first'] += lo; ident['first_s'] = ident['first'] / FS
    rep['identity'] = ident
    fa, fb = F.figures(wa), F.figures(wb)
    rep['figures'] = {'a': fa, 'b': fb, 'delta': {k: _delta(fa.get(k), fb.get(k)) for k in FIG_KEYS}}
    if fa.get('bands_db') and fb.get('bands_db'):
        rep['figures']['delta']['bands_db'] = {k: fb['bands_db'][k] - fa['bands_db'][k] for k in fa['bands_db']}
    rep['null'] = F.null(wa, wb)
    segs = []
    if marks:
        for p in marks['parts']:
            s, e = max(lo, int(p['from_s'] * FS)), min(hi, int(p['to_s'] * FS))
            if e - s >= FS // 10:
                segs.append((p['part'], s, e))
    else:
        segs = [('%.1f-%.1fs' % ((s + lo) / FS, (e + lo) / FS), s + lo, e + lo) for s, e in F.segments(hi - lo, seg_s)]
    rows = []
    for nm, s, e in segs:
        x, y = F.window(a, s, e), F.window(b, s, e)
        ga, gb = F.figures(x, with_bands=False, with_lufs=False), F.figures(y, with_bands=False, with_lufs=False)
        idn = F.identity(x, y)
        nl = F.null(x, y)
        rows.append({'segment': nm, 'from_s': s / FS, 'to_s': e / FS, 'identical': idn['identical'],
                     'a_rms_dbfs': ga['rms_dbfs'], 'b_rms_dbfs': gb['rms_dbfs'], 'd_rms_db': _delta(ga['rms_dbfs'], gb['rms_dbfs']),
                     'd_peak_db': _delta(ga['peak_dbfs'], gb['peak_dbfs']), 'd_crest_db': _delta(ga['crest_db'], gb['crest_db']),
                     'd_env_p95_over_p10_db': _delta(ga['env_p95_over_p10_db'], gb['env_p95_over_p10_db']),
                     'residual_db': nl['residual_db'], 'gain_matched_residual_db': nl['gain_matched_residual_db']})
    rep['segments'] = rows
    # verdict
    over = []
    for k in ('peak_dbfs', 'rms_dbfs', 'crest_db', 'env_p95_over_p10_db', 'lufs', 'side_over_mid_db'):
        d = rep['figures']['delta'].get(k)
        if d is not None and abs(d) > tol_db:
            over.append('%s %+.2f dB' % (k, d))
    for k, d in (rep['figures']['delta'].get('bands_db') or {}).items():
        if fa['bands_db'][k] > -90 and abs(d) > max(tol_db, 0.5):
            over.append('band %s Hz %+.2f dB' % (k, d))
    for r in rows:
        if r['d_rms_db'] is not None and abs(r['d_rms_db']) > tol_db and r['a_rms_dbfs'] > -100:
            over.append('segment %s rms %+.2f dB' % (r['segment'], r['d_rms_db']))
    silent = fa['peak_dbfs'] <= F.FLOOR_DB and fb['peak_dbfs'] <= F.FLOOR_DB
    rep['verdict'] = {'identical': ident['identical'], 'figures_agree': not over, 'over_tolerance': over, 'both_silent': silent,
                      'summary': ('IDENTICAL' if ident['identical'] else 'DIFFERENT') +
                                 ('' if ident['identical'] else (', figures agree within %.2f dB' % tol_db if not over else ', figures differ'))}
    if wav_dir:
        os.makedirs(wav_dir, exist_ok=True)
        audio.write_wav(os.path.join(wav_dir, 'a.wav'), [wa[0], wa[1]], bits=24)
        audio.write_wav(os.path.join(wav_dir, 'b.wav'), [wb[0], wb[1]], bits=24)
        dl = [x - y for x, y in zip(wa[0], wb[0])]; dr = [x - y for x, y in zip(wa[1], wb[1])]
        audio.write_wav(os.path.join(wav_dir, 'diff.wav'), [dl, dr], bits='float')
        rep['wavs'] = [os.path.join(wav_dir, n) for n in ('a.wav', 'b.wav', 'diff.wav')]
    return rep


def text(rep):
    L = []
    w = rep['window']; i = rep['identity']; la, lb = rep['labels']
    L.append('A = %s' % la); L.append('B = %s' % lb)
    if 'shift' in rep:
        L.append('shift: B lined up against A by %d frames (%.4f s); residual at the best shift %s dB'
                 % (rep['shift']['frames'], rep['shift']['seconds'], rep['shift']['residual_db_at_best']))
    L.append('window: %.3f .. %.3f s from SPORT\'s first block (%d frames; A has %d, B %d in all)'
             % (w['from_s'], w['to_s'], w['frames'], w['a_frames_total'], w['b_frames_total']))
    if i['identical']:
        L.append('sample for sample: IDENTICAL (every frame of both channels)')
    else:
        L.append('sample for sample: DIFFER, first at frame %d (%.4f s); %d frames differ; most |d| %d (%.1f dBFS); RMS of d %.1f dBFS'
                 % (i['first'], i['first_s'], i['ndiff'], i['max_abs'], i['max_dbfs'], i['diff_rms_dbfs']))
    fa, fb, fd = rep['figures']['a'], rep['figures']['b'], rep['figures']['delta']
    L.append('')
    L.append('%-22s %10s %10s %9s' % ('figure (whole window)', 'A', 'B', 'B - A'))
    for k in FIG_KEYS:
        L.append('%-22s %10s %10s %9s' % (k, _f(fa.get(k)), _f(fb.get(k)), _f(fd.get(k), True)))
    if fa.get('bands_db'):
        L.append('octave bands (dB re a full-scale sine):')
        for k in fa['bands_db']:
            L.append('  %-8s Hz %13s %10s %9s' % (k, _f(fa['bands_db'][k]), _f(fb['bands_db'][k]), _f(fd['bands_db'][k], True)))
    n = rep['null']
    L.append('null test: residual %s dB against A; gain-matched %s dB (B scaled by %s dB)'
             % (_f(n['residual_db']), _f(n['gain_matched_residual_db']), _f(n['gain_db'], True)))
    if rep['segments']:
        L.append('')
        L.append('%-14s %8s %8s %8s %9s %8s %8s %9s %9s %5s' % ('segment', 'from s', 'A rms', 'd rms', 'd peak', 'd crest', 'd env', 'resid', 'resid gm', 'same'))
        for r in rep['segments']:
            L.append('%-14s %8.2f %8s %8s %9s %8s %8s %9s %9s %5s' % (
                r['segment'][:14], r['from_s'], _f(r['a_rms_dbfs']), _f(r['d_rms_db'], True), _f(r['d_peak_db'], True),
                _f(r['d_crest_db'], True), _f(r['d_env_p95_over_p10_db'], True), _f(r['residual_db']),
                _f(r['gain_matched_residual_db']), 'yes' if r['identical'] else 'no'))
    L.append('')
    v = rep['verdict']
    L.append('VERDICT: ' + v['summary'])
    for o in v['over_tolerance'][:20]:
        L.append('  over %.2f dB: %s' % (rep['tolerance_db'], o))
    if v['both_silent']:
        L.append('  WARNING: both sides are silent in the window: the input did not reach the output (see README, "The line input")')
    if rep.get('wavs'):
        L.append('wavs: ' + ', '.join(rep['wavs']))
    return '\n'.join(L) + '\n'


def _f(v, sign=False):
    if v is None:
        return '-'
    if v <= F.FLOOR_DB:
        return '-inf'
    return ('%+.2f' if sign else '%.2f') % v


def write(rep, out_dir, name='report'):
    os.makedirs(out_dir, exist_ok=True)
    t = text(rep)
    with open(os.path.join(out_dir, name + '.txt'), 'w') as f:
        f.write(t)
    with open(os.path.join(out_dir, name + '.json'), 'w') as f:
        json.dump(rep, f, indent=1, default=lambda o: None if isinstance(o, float) and math.isnan(o) else str(o))
    return t
