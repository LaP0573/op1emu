"""Offline tests of the audio A/B kit: no emulator, no firmware, generated signals only.

    python3 -I tools/audio_ab/tests/test_audio_ab.py
"""
import array
import json
import math
import os
import random
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import audio      # noqa: E402
import blind      # noqa: E402
import compare    # noqa: E402
import figures as F  # noqa: E402
import packset    # noqa: E402
import runner     # noqa: E402
import signals    # noqa: E402

FS = 44100


def sine(f, dbfs, secs, phase=0.0):
    a = 10 ** (dbfs / 20) * 2147483647
    return array.array('i', (int(round(a * math.sin(2 * math.pi * f * i / FS + phase))) for i in range(int(secs * FS))))


def noise(dbfs, secs, seed=3):
    r = random.Random(seed); a = 10 ** (dbfs / 20) * 2147483647 * math.sqrt(3)
    return array.array('i', (int(a * r.uniform(-1, 1)) for _ in range(int(secs * FS))))


def fake_pack(path, name, version, csum):
    h = bytearray(128)
    h[:8] = b'OP1FPACK'
    struct.pack_into('<I', h, 36, csum)
    h[40:40 + len(name)] = name.encode()
    struct.pack_into('<I', h, 72, version)
    with open(path, 'wb') as f:
        f.write(bytes(h) + name.encode() * 3)


class T(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def test_wav_roundtrip(self):
        x = sine(1000, -6, 0.05)
        for bits in (16, 24, 32, 'float'):
            p = os.path.join(self.d, 'x%s.wav' % bits)
            audio.write_wav(p, [x, x], bits=bits)
            l, r, rate = audio.load_wav(p)
            self.assertEqual(rate, FS)
            tol = {16: 1 << 16, 24: 1 << 8, 32: 1, 'float': 1 << 8}[bits]
            self.assertTrue(all(abs(a - b) <= tol for a, b in zip(l, x)), bits)

    def test_raw(self):
        n = 128
        a = array.array('i', bytes(4 * 8 * n))
        for i in range(n):
            a[8 * i] = i; a[8 * i + 1] = -i; a[8 * i + 2] = 99
        p = os.path.join(self.d, 'a.raw')
        if sys.byteorder != 'little':
            a.byteswap()
        with open(p, 'wb') as f:
            f.write(a.tobytes() + b'\0\0\0')          # a cut frame at the end is dropped
        l, r = audio.load_raw(p)
        self.assertEqual(list(l), list(range(n)))
        self.assertEqual(list(r), [-i for i in range(n)])

    def test_identity(self):
        x = noise(-20, 0.5)
        self.assertTrue(F.identity((x, x), (x, array.array('i', x)))['identical'])
        y = array.array('i', x); y[1000] += 5; y[2000] -= 7
        i = F.identity((x, x), (y, x))
        self.assertEqual((i['identical'], i['first'], i['ndiff'], i['max_abs']), (False, 1000, 2, 7))

    def test_shift(self):
        x = array.array('i', bytes(4 * FS)) + noise(-20, 2.0)
        y = x[128:] + array.array('i', bytes(4 * 128))     # B is A, 128 frames earlier
        k, res = F.best_shift((x, x), (y, y))
        self.assertEqual(k, 128)
        a, b = F.shifted((x, x), (y, y), k)
        self.assertTrue(F.identity(a, b)['identical'])

    def test_figures(self):
        x = sine(1000, -18, 3.0)
        f = F.figures((x, x))
        self.assertAlmostEqual(f['peak_dbfs'], -18, delta=0.01)
        self.assertAlmostEqual(f['rms_dbfs'], -21.01, delta=0.02)
        self.assertAlmostEqual(f['crest_db'], 3.01, delta=0.02)
        self.assertAlmostEqual(f['lufs'], -18.0, delta=0.05)          # BS.1770: a 1 kHz sine in both channels
        self.assertAlmostEqual(f['bands_db']['1000'], -18, delta=0.3)
        self.assertLess(f['bands_db']['125'], -60)
        self.assertLess(f['side_over_mid_db'] or -999, -100)

    def test_compare_catches_gain_and_passes_same(self):
        x = noise(-20, 3.0)
        rep = compare.compare((x, x), (x, x))
        self.assertTrue(rep['verdict']['identical'])
        y = array.array('i', (int(v * 0.9) for v in x))          # -0.92 dB
        rep = compare.compare((x, x), (y, y))
        self.assertFalse(rep['verdict']['identical'])
        self.assertFalse(rep['verdict']['figures_agree'])
        self.assertAlmostEqual(rep['figures']['delta']['rms_dbfs'], -0.915, delta=0.01)
        self.assertLess(rep['null']['gain_matched_residual_db'], -60)      # a level change only
        self.assertAlmostEqual(rep['null']['gain_db'], 0.915, delta=0.01)      # B needs +0.92 dB to match A
        self.assertIn('VERDICT: DIFFERENT', compare.text(rep))

    def test_signals(self):
        p = os.path.join(self.d, 's.wav')
        info = signals.make(p, parts=['sine', 'stereo'], lead=0.5, seconds=6)
        l, r, rate = audio.load_wav(p)
        self.assertEqual(len(l), 6 * FS)
        self.assertEqual(json.load(open(p + '.json'))['parts'][0]['part'], 'sine')
        s = info['parts'][0]
        f = F.figures(F.window((l, r), int(s['from_s'] * FS), int(s['to_s'] * FS)), with_bands=False, with_lufs=False)
        self.assertAlmostEqual(f['peak_dbfs'], -18, delta=0.01)
        self.assertEqual(max(map(abs, l[:int(0.5 * FS)])), 0)

    def test_blind(self):
        x = noise(-20, 0.5); y = noise(-20, 0.5, seed=4)
        out = os.path.join(self.d, 'blind')
        blind.make((x, x), (y, y), out, seed='1', abx=2, log=lambda *a: None)
        names = sorted(os.listdir(out))
        self.assertEqual(names, ['A.wav', 'B.wav', 'X.wav', 'X1.wav', 'X2.wav', 'Y.wav', 'key.txt'])
        key = open(os.path.join(out, 'key.txt')).read()
        self.assertIn('X is', key)

    def test_packs(self):
        src = os.path.join(self.d, 'src'); os.makedirs(os.path.join(src, 'old'))
        fake_pack(os.path.join(src, 'old', 'dub.pack'), 'dub', 1, 0x11111111)
        fake_pack(os.path.join(src, 'dub-v2.pack'), 'dub', 2, 0x22222222)
        fake_pack(os.path.join(src, 'echo.pack'), 'echo', 3, 0x33333333)
        disk = os.path.join(self.d, 'disk'); pk = os.path.join(disk, 'user', 'pk'); os.makedirs(pk)
        fake_pack(os.path.join(pk, 'dub.pack'), 'dub', 1, 0x11111111)
        fake_pack(os.path.join(pk, 'base.pack'), 'base', 9, 0x99999999)
        pool = packset.scan([src])
        self.assertEqual(packset.by_name(pool, 'dub')['version'], 2)
        self.assertEqual(packset.by_name(pool, 'dub@1')['sum'], '11111111')
        self.assertEqual(packset.by_sum(pool, '0x33333333')['name'], 'echo')
        # replace dub by its new version, under the disk's own file name; take base out
        acts = packset.plan_changes(pk, add=[packset.by_name(pool, 'dub')], drop=['base'])
        packset.apply(pk, acts, os.path.join(self.d, 'kept'))
        got = {h['file']: (h['name'], h['version']) for h in packset.listing(pk)}
        self.assertEqual(got, {'dub.pack': ('dub', 2)})
        self.assertTrue(os.path.exists(os.path.join(self.d, 'kept', 'base.pack')))
        # a unit's start log: exactly its packs, by checksum
        log = os.path.join(self.d, 'log.txt')
        with open(log, 'w') as f:
            f.write("   0.38: I op1f_loader[43]: loader: user/pk/echo.pack 'echo' version 3 is placed at 0x1\n"
                    "   0.38: I op1f_loader[43]: loader: its 200 bytes read and the checksum 33333333 matches\n")
        self.assertEqual(packset.from_log(log)[0]['sum'], '33333333')
        rc = packset.main(['--disk', disk, '--from', src, '--log', log, '--keep-dir', os.path.join(self.d, 'k2')])
        self.assertEqual(rc, 0)
        self.assertEqual([h['name'] for h in packset.listing(pk)], ['echo'])

    def test_edits(self):
        disk = os.path.join(self.d, 'disk'); u = os.path.join(disk, 'user'); os.makedirs(u)
        json.dump({'master': {'fx_active': 0, 'p': [1, 2]}}, open(os.path.join(u, 'op1.json'), 'w'))
        json.dump({'save_mod': {'fx_active': 0}}, open(os.path.join(u, 'tape01.json'), 'w'))
        json.dump({'other': 1}, open(os.path.join(u, 'tape02.json'), 'w'))
        runner.apply_edit(disk, 'user/op1.json:master.fx_active=1')
        runner.apply_edit(disk, 'user/op1.json:master.p.1=7')
        runner.apply_edit(disk, '?user/tape*.json:save_mod.fx_active=1')
        self.assertEqual(json.load(open(os.path.join(u, 'op1.json')))['master'], {'fx_active': 1, 'p': [1, 7]})
        self.assertEqual(json.load(open(os.path.join(u, 'tape01.json')))['save_mod']['fx_active'], 1)
        self.assertEqual(json.load(open(os.path.join(u, 'tape02.json'))), {'other': 1})
        with self.assertRaises(KeyError):
            runner.apply_edit(disk, 'user/tape02.json:save_mod.fx_active=1')

    def test_clone(self):
        src = os.path.join(self.d, 'src'); os.makedirs(os.path.join(src, 'user'))
        with open(os.path.join(src, 'user', 'a.json'), 'w') as f:
            f.write('{}')
        how = runner.clone_tree(src, os.path.join(self.d, 'dst'))
        self.assertTrue(os.path.exists(os.path.join(self.d, 'dst', 'user', 'a.json')), how)
        p = os.path.join(self.d, 'big'); q = os.path.join(self.d, 'big2')
        with open(p, 'wb') as f:
            f.write(b'x'); f.seek(3 << 20); f.write(b'y')
        runner._sparse_copy(p, q)
        self.assertEqual(open(p, 'rb').read(), open(q, 'rb').read())


if __name__ == '__main__':
    unittest.main()
