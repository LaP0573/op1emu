"""Pack sets: make a disk's user/pk from folders of your own pack files. Python 3 stdlib only.

A pack file (open-field) starts with a 96-byte header: "OP1FPACK" at byte 0, the loader's checksum of the pack's
contents at byte 36 (32-bit little-endian), the pack's name at byte 40 (16 bytes, NUL-padded), its version at byte 72.
The same checksum is the same pack contents, whatever the file is called. A pack is chosen by its name (the newest
version found, or NAME@VERSION) or by that checksum; a unit's start log names exactly the packs the loader placed and
their checksums (`loader: user/pk/FILE 'name' version N is placed`, then `loader: its N bytes read ... checksum XXXXXXXX`).
"""
import hashlib
import os
import re
import shutil
import struct
import time

PLACED = re.compile(r"loader: user/pk/(.+?\.pack) '([^']*)' version (\d+) is placed")
SUM = re.compile(r"loader: its (\d+) bytes read .*checksum ([0-9a-f]{8}) ")


def header(path):
    """The pack's header facts, or None for a file that is not a pack."""
    try:
        with open(path, 'rb') as f:
            d = f.read(96)
    except OSError:
        return None
    if len(d) < 96 or d[:8] != b'OP1FPACK':
        return None
    return {'path': path, 'file': os.path.basename(path), 'sum': '%08x' % struct.unpack_from('<I', d, 36)[0],
            'name': d[40:56].split(b'\0')[0].decode('ascii', 'replace'), 'version': struct.unpack_from('<I', d, 72)[0]}


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def scan(folders):
    """Every pack file under the folders (recursively), as header dicts."""
    out = []
    for d in folders:
        if os.path.isfile(d):
            h = header(d)
            if h: out.append(h)
            continue
        for dp, dn, fn in os.walk(d):
            dn[:] = sorted(x for x in dn if x not in ('.git', 'node_modules'))
            for f in sorted(fn):
                if f.endswith('.pack'):
                    h = header(os.path.join(dp, f))
                    if h: out.append(h)
    return out


def listing(pk):
    return [h for h in (header(os.path.join(pk, f)) for f in sorted(os.listdir(pk)) if f.endswith('.pack')) if h]


def by_name(pool, want):
    """NAME or NAME@VERSION -> the matching header (the newest version for a bare NAME), or None."""
    name, _, ver = want.partition('@')
    c = [h for h in pool if h['name'] == name and (not ver or h['version'] == int(ver))]
    return max(c, key=lambda h: (h['version'], h['path'])) if c else None


def by_sum(pool, s):
    s = s.lower().replace('0x', '').rjust(8, '0')
    c = [h for h in pool if h['sum'] == s]
    return sorted(c, key=lambda h: h['path'])[0] if c else None


def from_log(log):
    """The packs a unit's start log says the loader placed: [{file, name, version, sum}]."""
    with open(log, 'rb') as f:
        lines = f.read().decode('latin-1').splitlines()
    out = []
    for i, l in enumerate(lines):
        m = PLACED.search(l)
        if not m:
            continue
        s = None
        for k in range(i + 1, min(i + 4, len(lines))):
            n = SUM.search(lines[k])
            if n:
                s = n.group(2); break
        out.append({'file': m.group(1), 'name': m.group(2), 'version': int(m.group(3)), 'sum': s})
    return out


def plan_changes(pk, add=(), drop=(), exact=None):
    """What to do to pk. add: header dicts to put in (a pack of the same name already there is replaced, under its
    own file name unless the header carries 'as'); drop: pack names to take out; exact: a list of header dicts that
    becomes the whole set. Answers [(action, file, header-or-None)] with action 'put' or 'remove'."""
    have = listing(pk)
    acts = []
    if exact is not None:
        want = {h.get('as') or h['file']: h for h in exact}
        for h in have:
            w = want.get(h['file'])
            if w is None:
                acts.append(('remove', h['file'], h))
        for f, w in want.items():
            cur = next((h for h in have if h['file'] == f), None)
            if not cur or cur['sum'] != w['sum'] or sha256(os.path.join(pk, f)) != sha256(w['path']):
                acts.append(('put', f, w))
        return acts
    for n in drop:
        for h in have:
            if h['name'] == n or h['file'] == n or h['file'] == n + '.pack':
                acts.append(('remove', h['file'], h))
    for w in add:
        same = [h for h in have if h['name'] == w['name']]
        f = w.get('as') or (same[0]['file'] if same else w['file'])
        for h in same:
            if h['file'] != f:
                acts.append(('remove', h['file'], h))
        acts.append(('put', f, w))
    return acts


def apply(pk, acts, keep_dir=None):
    """Carry out plan_changes's list. Files replaced or removed are moved to keep_dir when it is given."""
    if keep_dir:
        os.makedirs(keep_dir, exist_ok=True)
    for act, f, h in acts:
        dst = os.path.join(pk, f)
        if act == 'remove':
            if keep_dir:
                shutil.move(dst, os.path.join(keep_dir, f))
            else:
                os.remove(dst)
    for act, f, h in acts:
        if act != 'put':
            continue
        dst = os.path.join(pk, f)
        if os.path.exists(dst) and keep_dir:
            shutil.copy2(dst, os.path.join(keep_dir, f))
        shutil.copyfile(h['path'], dst + '.new')
        os.replace(dst + '.new', dst)


def describe(pk):
    return ['%-24s %-14s v%-6d sum %s sha256 %s' % (h['file'], h['name'], h['version'], h['sum'], sha256(h['path'])[:16])
            for h in listing(pk)]


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='ab.py packs', description='Make a disk\'s user/pk from folders of your own pack '
                                 'files, by name or by the loader\'s checksum (header byte 36).')
    ap.add_argument('--disk', required=True, help='the disk folder (its user/pk is changed)')
    ap.add_argument('--from', dest='src', action='append', default=[], help='a folder (searched recursively) or a .pack file; repeatable')
    ap.add_argument('--name', action='append', default=[], help='NAME or NAME@VERSION: put this pack in (newest version found)')
    ap.add_argument('--sum', action='append', default=[], help='the loader checksum (8 hex digits): put that exact pack in')
    ap.add_argument('--drop', action='append', default=[], help='a pack name or file name to take out')
    ap.add_argument('--log', help='a unit\'s start log: the set becomes exactly the packs its loader placed, matched by checksum')
    ap.add_argument('--exact', action='store_true', help='the set becomes exactly the packs named by --name/--sum')
    ap.add_argument('--check', action='store_true', help='print the plan, change nothing')
    ap.add_argument('--keep-dir', help='move replaced and removed files here (default: DISK-pk-kept/<time>/ beside the disk)')
    ap.add_argument('--allow-missing', action='store_true', help='go on when a pack asked for has no file')
    a = ap.parse_args(argv)
    pk = os.path.join(a.disk, 'user', 'pk')
    if not os.path.isdir(pk):
        print('packs: no %s' % pk); return 1
    pool = scan(a.src)
    print('packs: %d pack file(s) found in %s' % (len(pool), ', '.join(a.src) or '(no --from)'))
    chosen, missing = [], []
    if a.log:
        for e in from_log(a.log):
            h = by_sum(pool, e['sum']) if e['sum'] else None
            if h:
                h = dict(h, **{'as': e['file']}); chosen.append(h)
            else:
                missing.append('%s (%s v%d, checksum %s)' % (e['file'], e['name'], e['version'], e['sum']))
    for n in a.name:
        h = by_name(pool, n)
        (chosen.append(h) if h else missing.append(n))
    for s in a.sum:
        h = by_sum(pool, s)
        (chosen.append(h) if h else missing.append('checksum ' + s))
    for m in missing:
        print('  MISSING: no file found for %s' % m)
    if missing and not a.allow_missing:
        print('packs: nothing changed (--allow-missing to go on without them)'); return 2
    acts = plan_changes(pk, add=chosen, drop=a.drop, exact=chosen if (a.log or a.exact) else None)
    for act, f, h in acts:
        print('  %-6s %-24s %s v%s sum %s%s' % (act, f, h['name'], h['version'], h['sum'], '  from ' + h['path'] if act == 'put' else ''))
    if not acts:
        print('packs: the disk already has that set'); return 0
    if a.check:
        print('packs: %d change(s); --check: nothing changed' % len(acts)); return 0
    keep = a.keep_dir or os.path.join(os.path.dirname(os.path.abspath(a.disk)), os.path.basename(os.path.abspath(a.disk)) + '-pk-kept', time.strftime('%Y-%m-%d_%H-%M-%S'))
    apply(pk, acts, keep)
    print('packs: %d change(s) made; replaced and removed files kept in %s' % (len(acts), keep))
    for line in describe(pk):
        print('  ' + line)
    return 0
