#!/usr/bin/env python3
"""sync_packs.py [--disk DIR] [--from DIR ...] [--check]: bring the emulator's packs up to date.

The emulator's disk (disk/user/pk) starts as a copy of the unit's packs at the time of the drive-mode copy. Our own
packs move on faster than that (deck, meter, ...). For every pack already on the emulator's disk, this looks for a
newer file of the same pack in the given folders (by default the install page's local packs, where every pack we
ship is put) and copies it in when its version is higher. A file named hasis-<id>.pack counts as <id>.pack (the
install page's copies of hasis's packs). Nothing is added or removed: the set of packs stays the unit's.

--check only prints what would change. The live view boots from a fresh copy of disk/ when it starts, so relaunch
it (live.command) after a sync. live.sh runs this before it serves.
"""
import argparse, hashlib, os, shutil, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.dirname(HERE)
DEFAULT_FROM = [os.path.join(EMU, '..', 'install-page', 'builder', 'local-packs'),
                os.path.join(EMU, '..', 'install-page', 'builder')]          # the base the install page puts on


def facts(path):
    with open(path, 'rb') as f:
        d = f.read()
    if len(d) < 96 or d[:8] != b'OP1FPACK':
        return None
    name = d[40:56].split(b'\0')[0].decode('ascii', 'replace')
    return {'name': name, 'version': struct.unpack_from('<I', d, 72)[0], 'sha': hashlib.sha256(d).hexdigest()[:12]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--disk', default=os.path.join(EMU, 'disk'))
    ap.add_argument('--from', dest='src', action='append', default=None, help='a folder of pack files (repeatable)')
    ap.add_argument('--check', action='store_true')
    a = ap.parse_args()
    pk = os.path.join(a.disk, 'user', 'pk')
    if not os.path.isdir(pk):
        print('no %s: make the disk first (tools/make_disk.py)' % pk)
        return 1
    sources = [os.path.abspath(s) for s in (a.src or DEFAULT_FROM) if os.path.isdir(s)]
    newest = {}                                   # pack name -> (version, path)
    for s in sources:
        for f in sorted(os.listdir(s)):
            if not f.endswith('.pack'):
                continue
            p = os.path.join(s, f)
            x = facts(p)
            if x and (x['name'] not in newest or x['version'] > newest[x['name']][0]):
                newest[x['name']] = (x['version'], p)
    changed = 0
    for f in sorted(os.listdir(pk)):
        if not f.endswith('.pack'):
            continue
        cur = facts(os.path.join(pk, f))
        if not cur:
            continue
        n = newest.get(cur['name'])
        if n and n[0] > cur['version']:
            print('%-10s v%-3d -> v%-3d  from %s' % (cur['name'], cur['version'], n[0], os.path.relpath(n[1], EMU)))
            if not a.check:
                shutil.copy2(n[1], os.path.join(pk, f))
            changed += 1
        else:
            print('%-10s v%-3d    up to date' % (cur['name'], cur['version']))
    print('%d pack(s) %s' % (changed, 'would change' if a.check else 'updated') if changed else 'all packs up to date')
    if changed and not a.check:
        print('relaunch the live view (live.command) to boot with them')
    return 0


sys.exit(main())
