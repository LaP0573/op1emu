"""ab.py selftest: the kit checked against op1emu itself (your firmware, your disk).

1. A/A: the same disk twice, a generated signal on the line input through an amp sound. Must be IDENTICAL, and not
   silent (a silent A/A would prove nothing).
2. A/B: B with the master effect switched on (user/op1.json's master and every tape's save_mod, which puts a tape's
   master back when it loads). Must be DIFFERENT, and the figures must say so.

Then the offline tests (tests/test_audio_ab.py: no emulator) run too. Exit 0 when everything passed.
"""
import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def main(argv):
    ap = argparse.ArgumentParser(prog='ab.py selftest', description=__doc__.split('\n')[0])
    ap.add_argument('--ldr', help='your firmware file (default OP1EMU_LDR)')
    ap.add_argument('--emu', help='the op1emu binary')
    ap.add_argument('--disk', help='the base disk (default OP1EMU_DISK or disk/)')
    ap.add_argument('--work', default=os.path.join(os.getcwd(), 'ab-selftest-' + time.strftime('%Y%m%d-%H%M%S')))
    ap.add_argument('--offline-only', action='store_true', help='only the tests that need no emulator')
    a = ap.parse_args(argv)
    ok = True
    print('== offline tests', flush=True)
    r = subprocess.run([sys.executable, '-I', '-W', 'ignore', os.path.join(HERE, 'tests', 'test_audio_ab.py')],
                       stdout=subprocess.DEVNULL)
    print('offline tests: %s' % ('passed' if r.returncode == 0 else 'FAILED (run tests/test_audio_ab.py to see)'))
    ok &= r.returncode == 0
    if a.offline_only:
        return 0 if ok else 1
    common = [sys.executable, '-I', os.path.join(HERE, 'ab.py'), 'run', '--signal', 'sine,bursts,noise', '--amp']
    for k in ('ldr', 'emu', 'disk'):
        if getattr(a, k):
            common += ['--' + k, getattr(a, k)]
    cases = [
        ('aa', [], 'identical'),
        ('ab-master-fx', ['--b-label', 'master effect on', '--b-edit', 'user/op1.json:master.fx_active=1',
                          '--b-edit', '?user/tape0[1-8].json:save_mod.fx_active=1'], 'different'),
    ]
    for name, extra, want in cases:
        work = os.path.join(a.work, name)
        print('== %s: expect %s (%s)' % (name, want, work), flush=True)
        r = subprocess.run(common + ['--work', work] + extra)
        try:
            with open(os.path.join(work, 'report.json')) as f:
                rep = json.load(f)
        except OSError:
            print('FAIL %s: no report (exit %d)' % (name, r.returncode)); ok = False; continue
        v = rep['verdict']
        if v['both_silent']:
            print('FAIL %s: both sides silent: the line input did not reach the output' % name); ok = False; continue
        if any(w != 'reached the end' for w in rep['run']['stops'].values()):
            print('FAIL %s: a side did not reach the end: %s' % (name, rep['run']['stops'])); ok = False; continue
        got = 'identical' if v['identical'] else 'different'
        if got != want or (want == 'different' and v['figures_agree']):
            print('FAIL %s: %s' % (name, v['summary'])); ok = False
        else:
            print('PASS %s: %s' % (name, v['summary']))
    print('selftest: %s' % ('PASSED' if ok else 'FAILED'))
    return 0 if ok else 1
