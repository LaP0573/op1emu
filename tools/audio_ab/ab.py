#!/usr/bin/env python3
"""ab.py: check the OP-1 Field's audio between pack changes in op1emu. Python 3 stdlib only (numpy is used when it is
there). macOS and Linux. Bring your own firmware: --ldr FILE or the environment's OP1EMU_LDR.

    ab.py run      boot op1emu twice (A and B: two pack sets or settings) with the same input, compare the outputs
    ab.py compare  compare two outputs already made (run folders, --audio-raw files or WAVs)
    ab.py figures  the level figures of one output
    ab.py blind    blind listening files (X/Y, or ABX trials) with a key file
    ab.py signal   write a test-signal WAV for the line input
    ab.py packs    make a disk's user/pk from folders of your own pack files (by name or loader checksum)
    ab.py selftest an A/A (must be identical) and an A/B with a deliberate change (must be caught)

README.md beside this file has the commands, the caveats and how to read the report. `ab.py CMD -h` lists options.
"""
import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import audio          # noqa: E402
import blind          # noqa: E402
import compare        # noqa: E402
import figures as F   # noqa: E402
import packset        # noqa: E402
import runner         # noqa: E402
import signals        # noqa: E402


def wav_seconds(path):
    l, r, rate = audio.load_wav(path)
    return len(l) / rate


def add_compare_opts(p):
    p.add_argument('--from', dest='frm', type=float, default=0.0, help='window start, s from SPORT\'s first block')
    p.add_argument('--to', type=float, help='window end, s')
    p.add_argument('--seg', type=float, default=5.0, help='segment length for the table, s (a generated signal: its parts)')
    p.add_argument('--marks', help='a signal\'s part list (signals writes WAV.json) to name the segments')
    p.add_argument('--shift', action='store_true', help='find the best whole-block shift of B first (key-timed sources)')
    p.add_argument('--max-shift', type=int, default=4096, help='frames either way for --shift (default 4096: 64 blocks)')
    p.add_argument('--tol', type=float, default=0.1, help='tolerance for the figures, dB (default 0.1)')
    p.add_argument('--wav', action='store_true', help='also write a.wav, b.wav and diff.wav (the window) beside the report')


def cmd_run(a, rest):
    ldr = a.ldr or os.environ.get('OP1EMU_LDR')
    if not ldr or not os.path.isfile(ldr):
        sys.exit('ab: the firmware file: --ldr FILE or OP1EMU_LDR (your own open-field-os.ldr; never shipped here)')
    emu = runner.find_emu(a.emu)
    if not emu:
        sys.exit('ab: no op1emu binary: --emu FILE, OP1EMU, or build it (make) at the emulator\'s root')
    base = a.disk or os.environ.get('OP1EMU_DISK') or os.path.join(runner.REPO, 'disk')
    if not os.path.isdir(os.path.join(base, 'user', 'pk')):
        sys.exit('ab: %s is not an op1emu disk (no user/pk): --disk DIR, OP1EMU_DISK, or tools/make_disk.py' % base)
    work = os.path.abspath(a.work or os.path.join(os.getcwd(), 'ab-work', time.strftime('%Y%m%d-%H%M%S')))
    os.makedirs(work, exist_ok=True)
    log = print
    # the line input
    line_in, marks = a.line_in, None
    if a.signal is not None:
        line_in = os.path.join(work, 'signal.wav')
        parts = [p for p in a.signal.split(',') if p] or None
        info = signals.make(line_in, parts=parts, lead=a.lead, seconds=a.seconds)
        log('signal: %s, %.1f s (%s after %.1f s of silence)' % (line_in, info['seconds'], ', '.join(p['part'] for p in info['parts']), a.lead))
    if line_in:
        line_in = os.path.abspath(line_in)
        marks = compare.load_marks(line_in)
    secs = a.seconds or ((wav_seconds(line_in) + 4.0) if line_in else 30.0)   # SPORT starts ~2.7 s into the unit's time
    if line_in and wav_seconds(line_in) < secs - 1.0:
        log('NOTE: op1emu loops the line input: the WAV (%.1f s) is shorter than the run (%.1f s)' % (wav_seconds(line_in), secs))
    # the sides
    sides = [runner.Side('a', work), runner.Side('b', work)]
    spec = {'a': (a.a_set, a.a_pack, a.a_drop, a.a_edit, a.a_input or a.input, a.a_label),
            'b': (a.b_set, a.b_pack, a.b_drop, a.b_edit, a.b_input or a.input, a.b_label)}
    common = list(a.edit)
    if a.amp is not None:
        slot = a.amp
        if slot < 0:
            with open(os.path.join(base, 'user', 'synth_slots.json')) as fh:
                sl = json.load(fh)
            amps = [i for i, e in enumerate(sl) if isinstance(e, dict) and e.get('type') == 'amp']
            if not amps:
                sys.exit('ab: --amp: no amp sound in %s/user/synth_slots.json: make one on the unit, or give --edit' % base)
            slot = amps[0]
            e = sl[slot]
            log('amp: synth slot %d ("%s"), its T3 effect %s %s' % (slot, e.get('name'), e.get('fx_type'), 'on' if e.get('fx_active') else 'off'))
        common.append('user/op1.json:global.active_synth_slot=%d' % slot)
    scripts, labels = {}, {}
    for s in sides:
        st, pk, dr, ed, inp, lab = spec[s.name]
        s.prepare(base, pack_set=st, packs=pk, drops=dr, edits=common + list(ed))
        scripts[s.name] = os.path.join(s.out, 'input.txt')
        keys = runner.input_script(inp, int(secs * 1000), scripts[s.name])
        lead_ms = (marks or {}).get('lead_s', 0) * 1000
        late = [t for t in keys if lead_ms and t >= lead_ms - 1000]
        if late:
            log('NOTE: side %s has keys at %s ms, at or near the music: a key moves by up to ~20 ms between builds, '
                'so what follows it may not compare sample for sample (README, "Key-timed sources")' % (s.name, late[:5]))
        labels[s.name] = lab or (('set ' + st) if st else ' + '.join([os.path.basename(p) for p in pk] + ['-' + d for d in dr] + ed) or 'the base disk')
        for n in s.notes:
            log('  %s: %s' % (s.name, n))
    if a.prepare_only:
        log('prepared in %s (--prepare-only)' % work); return 0
    extra = list(a.emu_opt) + rest
    max_wall = a.max_wall or int(120 + 40 * secs)
    log('running op1emu %s for %.1f s of the unit\'s time, A and B at once (at most %d s of wall each)' % (emu, secs, max_wall))
    whys = runner.run_both(sides, emu, os.path.abspath(ldr), scripts, line_in, runner.find_syms(a.syms), extra, max_wall, log=log)
    bad = [n for n, w in whys.items() if w != 'reached the end']
    if bad:
        log('WARNING: %s did not reach the end (%s): see %s/<side>/out/stderr.txt' % (', '.join(bad), '; '.join(whys[n] for n in bad), work))
    for s in sides:
        if not os.path.exists(s.raw) or os.path.getsize(s.raw) == 0:
            sys.exit('ab: side %s made no audio (%s); its logs are in %s' % (s.name, whys[s.name], s.out))
    placed = {}
    for s in sides:                                    # what the loader really placed: a pack it refused is not in the A/B
        try:
            with open(os.path.join(s.out, 'stdout.txt'), 'rb') as fh:
                txt = fh.read().decode('latin-1')
        except OSError:
            txt = ''
        placed[s.name] = ['%s v%s' % (m.group(2), m.group(3)) for m in packset.PLACED.finditer(txt)]
        for h in packset.listing(os.path.join(s.disk, 'user', 'pk')) if os.path.isdir(s.disk) else []:
            if '%s v%d' % (h['name'], h['version']) not in placed[s.name]:
                log('WARNING: side %s: the loader did not place %s v%d (%s): see %s/stdout.txt' % (s.name, h['name'], h['version'], h['file'], s.out))
    A, B = audio.load(sides[0].raw), audio.load(sides[1].raw)
    if not a.keep_disks:
        import shutil
        for s in sides:
            shutil.rmtree(s.disk, ignore_errors=True)
    rep = compare.compare(A, B, frm=a.frm, to=a.to, seg_s=a.seg, marks=marks, shift=a.shift, max_shift=a.max_shift,
                          tol_db=a.tol, wav_dir=os.path.join(work, 'wav') if a.wav else None, labels=(labels['a'], labels['b']))
    rep['run'] = {'work': work, 'emu': emu, 'seconds': secs, 'line_in': line_in, 'stops': whys,
                  'walls': {s.name: round(s.wall, 1) for s in sides}, 'packs': {s.name: s.packs for s in sides},
                  'prep': {s.name: s.notes for s in sides}, 'placed': placed}
    print(compare.write(rep, work))
    print('report: %s' % os.path.join(work, 'report.txt'))
    return 0 if rep['verdict']['identical'] else 3


def cmd_compare(a):
    A, B = audio.load(a.a), audio.load(a.b)
    marks = None
    if a.marks:
        with open(a.marks) as f:
            marks = json.load(f)
    out = a.out or (a.a if os.path.isdir(a.a) else os.path.dirname(os.path.abspath(a.a)))
    rep = compare.compare(A, B, frm=a.frm, to=a.to, seg_s=a.seg, marks=marks, shift=a.shift, max_shift=a.max_shift,
                          tol_db=a.tol, wav_dir=os.path.join(out, 'wav') if a.wav else None, labels=(a.a, a.b))
    print(compare.write(rep, out, a.name))
    return 0 if rep['verdict']['identical'] else 3


def cmd_figures(a):
    x = audio.load(a.src)
    lo = int(a.frm * F.FS); hi = int(a.to * F.FS) if a.to else None
    f = F.figures(F.window(x, lo, hi))
    print(json.dumps({'src': a.src, 'from': a.frm, 'to': a.to, 'figures': f}, indent=1))


def cmd_blind(a):
    blind.make(audio.load(a.a), audio.load(a.b), a.out, frm=a.frm, to=a.to, seed=a.seed, abx=a.abx, labels=(a.a, a.b))


def cmd_signal(a):
    info = signals.make(a.out, parts=[p for p in (a.parts or '').split(',') if p] or None, lead=a.lead, seconds=a.seconds, seed=a.seed)
    print(json.dumps(info, indent=1))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd')

    r = sub.add_parser('run', help='boot A and B with the same input and compare', description='Boot op1emu twice from fresh '
                       'copies of a base disk, A and B differing only in what you say, with the same input from the first audio block, and compare.')
    r.add_argument('--ldr', help='your firmware file (default: OP1EMU_LDR)')
    r.add_argument('--emu', help='the op1emu binary (default: OP1EMU, stable/op1emu, ./op1emu)')
    r.add_argument('--syms', help='a symbols file for op1emu\'s notes (optional; OP1EMU_SYMS, syms.txt)')
    r.add_argument('--disk', help='the base disk (default: OP1EMU_DISK, or disk/ at the emulator\'s root); only read')
    r.add_argument('--work', help='the work folder (default ./ab-work/<time>)')
    for s in ('a', 'b'):
        S = s.upper()
        r.add_argument('--%s-set' % s, metavar='DIR', help='%s\'s packs are exactly the .pack files of DIR' % S)
        r.add_argument('--%s-pack' % s, metavar='FILE', action='append', default=[], help='put this pack file in %s (replaces the pack of the same name); repeatable' % S)
        r.add_argument('--%s-drop' % s, metavar='NAME', action='append', default=[], help='take this pack (name or file name) out of %s; repeatable' % S)
        r.add_argument('--%s-edit' % s, metavar='FILE:PATH=VALUE', action='append', default=[], help='change a JSON value of %s\'s disk, e.g. user/op1.json:master.fx_active=1; a leading ? skips a missing file or key' % S)
        r.add_argument('--%s-input' % s, metavar='SCRIPT', help='%s\'s own input script (default --input)' % S)
        r.add_argument('--%s-label' % s, help='a name for %s in the report' % S)
    r.add_argument('--edit', metavar='FILE:PATH=VALUE', action='append', default=[], help='a JSON change for both sides (before the side\'s own)')
    r.add_argument('--amp', nargs='?', const=-1, type=int, metavar='SLOT', help='make an amp sound (TE\'s amp engine) the active synth so the line input reaches the master: the first amp slot of user/synth_slots.json, or SLOT (0-based)')
    r.add_argument('--line-in', metavar='WAV', help='the line input (op1emu --line-in), fed by audio block: sample-exact')
    r.add_argument('--signal', nargs='?', const='', metavar='PARTS', help='generate the line input: all parts, or a comma list (%s)' % ','.join(signals.PARTS))
    r.add_argument('--lead', type=float, default=10.0, help='--signal: silence before the parts, s (default 10)')
    r.add_argument('--input', metavar='SCRIPT', help='an op1emu input script for both sides (keys, knobs, shots)')
    r.add_argument('--seconds', type=float, help='the unit\'s time to run (default: the line input\'s length + 4 s, or 30)')
    r.add_argument('--max-wall', type=int, help='stop a side after this many seconds of wall (default 120 + 40 x seconds)')
    r.add_argument('--emu-opt', action='append', default=[], help='an op1emu option for both sides (or put them after --)')
    r.add_argument('--keep-disks', action='store_true', help='keep both disks after the run (for a look, or a restart case)')
    r.add_argument('--prepare-only', action='store_true', help='make the disks and scripts, run nothing')
    add_compare_opts(r)

    c = sub.add_parser('compare', help='compare two outputs')
    c.add_argument('a'); c.add_argument('b')
    c.add_argument('--out', help='where the report goes (default beside A)')
    c.add_argument('--name', default='report')
    add_compare_opts(c)

    f = sub.add_parser('figures', help='the figures of one output')
    f.add_argument('src'); f.add_argument('--from', dest='frm', type=float, default=0.0); f.add_argument('--to', type=float)

    b = sub.add_parser('blind', help='blind listening files')
    b.add_argument('a'); b.add_argument('b'); b.add_argument('out')
    b.add_argument('--from', dest='frm', type=float, default=0.0); b.add_argument('--to', type=float)
    b.add_argument('--seed', help='a fixed mapping (default: random)'); b.add_argument('--abx', type=int, default=0, help='also N ABX trials')

    g = sub.add_parser('signal', help='a test-signal WAV for the line input')
    g.add_argument('out'); g.add_argument('--parts', help=','.join(signals.PARTS)); g.add_argument('--lead', type=float, default=10.0)
    g.add_argument('--seconds', type=float); g.add_argument('--seed', type=int, default=1)

    sub.add_parser('packs', help='make a disk\'s user/pk from your pack files', add_help=False)
    sub.add_parser('selftest', help='A/A identical, A/B caught (boots op1emu four times... twice each)', add_help=False)

    argv = sys.argv[1:]
    if argv and argv[0] == 'packs':
        return packset.main(argv[1:])
    if argv and argv[0] == 'selftest':
        import selftest
        return selftest.main(argv[1:])
    rest = []
    if '--' in argv:
        i = argv.index('--'); rest = argv[i + 1:]; argv = argv[:i]
    a = ap.parse_args(argv)
    if a.cmd == 'run':
        return cmd_run(a, rest)
    if a.cmd == 'compare':
        return cmd_compare(a)
    if a.cmd == 'figures':
        return cmd_figures(a)
    if a.cmd == 'blind':
        return cmd_blind(a)
    if a.cmd == 'signal':
        return cmd_signal(a)
    ap.print_help()
    return 1


if __name__ == '__main__':
    sys.exit(main() or 0)
