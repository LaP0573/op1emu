"""Running op1emu for one side of an A/B: a fresh copy of the base disk, the side's packs and settings, the shared
input, the output (--audio-raw). Python 3 stdlib only; macOS and Linux."""
import json
import os
import shutil
import signal
import subprocess
import sys
import time

import packset

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))          # the emulator's root (tools/audio_ab/ is two below it)
END_SHOT = '__ab_end'


# ---- the disk copy ----

def _sparse_copy(src, dst):
    """Copy a file, leaving holes for all-zero 1 MiB runs (the emulated eMMC image is large and mostly empty)."""
    size = os.path.getsize(src)
    with open(src, 'rb') as fi, open(dst, 'wb') as fo:
        z = bytes(1 << 20)
        while True:
            b = fi.read(1 << 20)
            if not b:
                break
            if b == z[:len(b)]:
                fo.seek(len(b), 1)
            else:
                fo.write(b)
        fo.truncate(size)
    shutil.copystat(src, dst)


def clone_tree(src, dst):
    """dst becomes a copy of src: an APFS clone on macOS, a reflink (or a sparse copy) on Linux, otherwise a copy
    that keeps large files sparse. Answers how it was made."""
    if os.path.exists(dst):
        raise FileExistsError(dst)
    if sys.platform == 'darwin':
        r = subprocess.run(['cp', '-cR', src, dst], capture_output=True)
        if r.returncode == 0:
            return 'clone (cp -c)'
        shutil.rmtree(dst, ignore_errors=True)
    elif sys.platform.startswith('linux'):
        r = subprocess.run(['cp', '-a', '--reflink=auto', '--sparse=always', src, dst], capture_output=True)
        if r.returncode == 0:
            return 'cp --reflink=auto --sparse=always'
        shutil.rmtree(dst, ignore_errors=True)

    def cp(s, d):
        if os.path.getsize(s) >= (64 << 20):
            _sparse_copy(s, d)
        else:
            shutil.copy2(s, d)
    shutil.copytree(src, dst, copy_function=cp, ignore=shutil.ignore_patterns('.DS_Store'))
    return 'copy (sparse for large files)'


# ---- JSON edits of the disk ----

def _parse_edit(e):
    """FILE:PATH=VALUE, PATH dotted (a number is an index), VALUE JSON (or a bare string)."""
    f, _, rest = e.partition(':')
    path, _, val = rest.partition('=')
    if not f or not path or not _:
        raise ValueError('an edit is FILE:PATH=VALUE, e.g. user/op1.json:master.fx_active=0 (got %r)' % e)
    try:
        v = json.loads(val)
    except ValueError:
        v = val
    return f, [int(p) if p.lstrip('-').isdigit() else p for p in path.split('.')], v


def apply_edit(disk, e):
    """Make one edit. A leading ? makes it optional: a missing file or key is skipped (e.g. a tape without save_mod).
    FILE may hold * or ? wildcards (user/tape*.json): every matching file is changed. Answers a note."""
    import glob
    opt = e.startswith('?')
    f, path, v = _parse_edit(e[1:] if opt else e)
    if '*' in f or '[' in f:
        hits = sorted(glob.glob(os.path.join(disk, f)))
        if not hits and not opt:
            raise FileNotFoundError('no file of the disk matches %s' % f)
        return '; '.join(_apply_one(disk, os.path.relpath(h, disk), path, v, opt) for h in hits) or '%s: no file, skipped' % f
    return _apply_one(disk, f, path, v, opt)


def _apply_one(disk, f, path, v, opt):
    p = os.path.join(disk, f)
    try:
        with open(p) as fh:
            o = json.load(fh)
        cur = o
        for k in path[:-1]:
            cur = cur[k]
        if not isinstance(cur, (dict, list)):
            raise KeyError(path[-1])
    except (OSError, KeyError, IndexError, TypeError, ValueError):
        if opt:
            return '%s: %s not there, skipped (optional)' % (f, '.'.join(map(str, path)))
        raise
    old = cur[path[-1]] if (isinstance(cur, dict) and path[-1] in cur) or (isinstance(cur, list) and -len(cur) <= path[-1] < len(cur)) else None
    cur[path[-1]] = v
    with open(p, 'w') as fh:
        json.dump(o, fh, separators=(',', ':'))
    return '%s: %s was %s, now %s' % (f, '.'.join(map(str, path)), json.dumps(old), json.dumps(v))


# ---- the input script ----

def input_script(src, end_ms, dst):
    """The side's input script: SRC's lines (or none) and a screenshot at END_MS that marks the end."""
    lines = []
    if src:
        with open(src) as f:
            lines = [l.rstrip('\n') for l in f]
    keys_after = []
    for l in lines:
        p = l.split()
        if len(p) >= 2 and p[0].isdigit() and p[1] in ('down', 'up', 'press', 'turn'):
            keys_after.append(int(p[0]))
    lines.append('%d shot %s' % (end_ms, END_SHOT))
    with open(dst, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    return keys_after


# ---- one side ----

class Side:
    def __init__(self, name, work):
        self.name = name
        self.dir = os.path.join(work, name)
        self.disk = os.path.join(self.dir, 'disk')
        self.out = os.path.join(self.dir, 'out')
        self.raw = os.path.join(self.out, 'audio.raw')
        self.proc = None
        self.notes = []

    def prepare(self, base, pack_set=None, packs=(), drops=(), edits=()):
        if os.path.exists(self.dir):
            shutil.rmtree(self.dir)
        os.makedirs(self.out)
        how = clone_tree(base, self.disk)
        self.notes.append('disk: %s of %s' % (how, base))
        pk = os.path.join(self.disk, 'user', 'pk')
        if not os.path.isdir(pk):
            raise RuntimeError('%s has no user/pk: is it an op1emu disk (tools/make_disk.py)?' % base)
        if pack_set is not None:
            pool = packset.scan([os.path.join(pack_set, f) for f in sorted(os.listdir(pack_set)) if f.endswith('.pack')])
            acts = packset.plan_changes(pk, exact=pool)
        else:
            add = []
            for p in packs:
                h = packset.header(p)
                if not h:
                    raise RuntimeError('%s is not a pack file (no OP1FPACK header)' % p)
                add.append(h)
            acts = packset.plan_changes(pk, add=add, drop=drops)
        packset.apply(pk, acts)
        for act, f, h in acts:
            self.notes.append('pk: %s %s (%s v%d, sum %s)' % (act, f, h['name'], h['version'], h['sum']))
        for e in edits:
            self.notes.append('edit ' + apply_edit(self.disk, e))
        self.packs = packset.describe(pk)
        with open(os.path.join(self.out, 'prep.txt'), 'w') as f:
            f.write('\n'.join(self.notes + ['packs on the disk:'] + ['  ' + l for l in self.packs]) + '\n')

    def start(self, emu, ldr, script, line_in=None, syms=None, extra=()):
        cmd = [emu]
        if syms:
            cmd += ['--syms', syms]
        cmd += ['--disk', self.disk, '--out', self.out, '--input', script, '--audio-raw', self.raw]
        if line_in:
            cmd += ['--line-in', line_in]
        cmd += list(extra) + [ldr]
        self.cmd = cmd
        with open(os.path.join(self.out, 'cmd.txt'), 'w') as f:
            f.write(' '.join(cmd) + '\n')
        self.t0 = time.time()
        self.stdout = open(os.path.join(self.out, 'stdout.txt'), 'wb')
        self.stderr = open(os.path.join(self.out, 'stderr.txt'), 'wb')
        self.proc = subprocess.Popen(cmd, stdout=self.stdout, stderr=self.stderr, stdin=subprocess.DEVNULL,
                                     start_new_session=True)

    def done_shot(self):
        return os.path.exists(os.path.join(self.out, 'shots', END_SHOT + '.raw'))

    def stop(self, why):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGINT)
            try:
                self.proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.proc.kill(); self.proc.wait()
        self.why = why
        self.wall = time.time() - self.t0
        for f in (self.stdout, self.stderr):
            f.close()


def run_both(sides, emu, ldr, scripts, line_in, syms, extra, max_wall, poll=0.5, log=print):
    """Start every side at once, stop each 1 s after its end screenshot (or at max_wall s), answer {name: why}."""
    for s in sides:
        s.start(emu, ldr, scripts[s.name], line_in, syms, extra)
        log('  %s: started (pid %d)' % (s.name, s.proc.pid))
    left = list(sides)
    seen = {}
    try:
        while left:
            time.sleep(poll)
            for s in list(left):
                if s.proc.poll() is not None:
                    s.stop('exited with %d' % s.proc.returncode); left.remove(s)
                elif s.done_shot():
                    seen.setdefault(s.name, time.time())
                    if time.time() - seen[s.name] >= 1.0:
                        s.stop('reached the end'); left.remove(s)
                elif time.time() - s.t0 > max_wall:
                    s.stop('TIMEOUT after %d s of wall' % max_wall); left.remove(s)
            for s in sides:
                if s not in left and not getattr(s, 'logged', False):
                    s.logged = True
                    log('  %s: %s after %.0f s of wall' % (s.name, s.why, s.wall))
    finally:
        for s in left:
            s.stop('interrupted')
    return {s.name: s.why for s in sides}


def find_emu(arg=None):
    for c in (arg, os.environ.get('OP1EMU'), os.path.join(REPO, 'stable', 'op1emu'), os.path.join(REPO, 'op1emu')):
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return os.path.abspath(c)
    return None


def find_syms(arg=None):
    for c in (arg, os.environ.get('OP1EMU_SYMS'), os.path.join(REPO, 'syms.txt')):
        if c and os.path.isfile(c):
            return os.path.abspath(c)
    return None
