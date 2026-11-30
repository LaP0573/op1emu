"""Build the emulator's disk: a host folder that stands in for the unit's disk (yaffs2 on its eMMC).

    python3.12 -I emulator/tools/make_disk.py [--log <unit log>] [--out emulator/disk]

- Every folder of the unit's listing at the first install (unit/install-folder/listing-after.json).
- content/display/* and content/kerntable.json: the unit's own pictures, from unit/display.
- user/pk: the packs on the unit, found by name, version and size (the loader's 'its N bytes read' is the body
  and the lists of a pack) in the newest boot log of the unit, among the pack files in this folder.
- tape01..08, logs, tmp: empty. Everything else the unit has (presets, samples, settings, tapes) is not here:
  the firmware takes its own path for a missing file. That is a difference from the unit (emulator.md).
Writes disk/manifest.json: where each file came from.

With a copy of the unit's own disk (unit/dump/<date>/storage-*/, complete when the MANIFEST.tsv beside it exists),
the disk is that copy instead (--dump DIR, or the newest complete one by default; --invented keeps the stand-ins):
every file of the unit but the drive mode's own (bootloader.dev), the install helper's padding (open-field-pad.bin),
the upgrade image at the root (os.ldr: the emulator boots the image itself) and lost+found. The dump is only read.
Then, when emulator/tapes/ holds the owner's export of the tapes, tools/make_tapes.py puts their audio on the
emulated eMMC (disk/.emmc.img).
"""
import argparse, glob, json, os, re, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PY = sys.executable


def pack_info(path):
    out = subprocess.run([PY, '-I', os.path.join(ROOT, 'tools/pack_build.py'), 'check', '--pack', path],
                         capture_output=True, text=True).stdout
    m = re.search(r'^\{.*?^\}', out, re.S | re.M)
    if not m:
        return None
    d = json.loads(m.group(0))
    return d['name'], d['version'], d['body_bytes'] + d['lists_bytes']


SKIP_AT_ROOT = {'bootloader.dev', 'open-field-pad.bin', 'os.ldr', 'lost+found'}


def newest_dump():
    """The newest complete copy of the unit's disk: unit/dump/<date>/storage-*/ with a MANIFEST.tsv beside it."""
    for d in sorted(glob.glob(os.path.join(ROOT, 'unit/dump/*/MANIFEST.tsv')), reverse=True):
        st = sorted(glob.glob(os.path.join(os.path.dirname(d), 'storage-*')))
        if st and os.path.isdir(st[0]):
            return st[0]
    return None


def from_dump(dump, out):
    """The disk as the unit has it, from a read-only copy of it."""
    if os.path.exists(out):
        shutil.rmtree(out)
    def ignore(d, names):
        return [n for n in names if os.path.samefile(d, dump) and n in SKIP_AT_ROOT]
    shutil.copytree(dump, out, ignore=ignore)
    manifest = {'dump': os.path.relpath(dump, ROOT), 'skipped': sorted(SKIP_AT_ROOT), 'files': {}}
    n = 0
    for base, dirs, files in os.walk(out):
        for f in files:
            rel = os.path.relpath(os.path.join(base, f), out)
            manifest['files'][rel] = 'the unit (%s)' % os.path.relpath(dump, ROOT)
            n += 1
    json.dump(manifest, open(os.path.join(out, 'manifest.json'), 'w'), indent=1)
    pk = sorted(os.listdir(os.path.join(out, 'user/pk'))) if os.path.isdir(os.path.join(out, 'user/pk')) else []
    print('disk at', out, 'from the unit\'s own disk', os.path.relpath(dump, ROOT), '(%d files; packs: %s)' % (n, ', '.join(pk)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--log', default=None)
    ap.add_argument('--out', default=os.path.join(ROOT, 'emulator/disk'))
    ap.add_argument('--dump', default=None, help="a copy of the unit's disk (unit/dump/<date>/storage-*)")
    ap.add_argument('--invented', action='store_true', help='the stand-in content, even when a dump is there')
    a = ap.parse_args()
    dump = None if a.invented else (a.dump or newest_dump())
    if dump:
        from_dump(dump, a.out)
        # the tapes' audio, from the owner's own export of them (tools/make_tapes.py, needs numpy and soundfile)
        tapes = os.path.join(ROOT, 'emulator', 'tapes')
        venv = os.path.join(ROOT, 'scripts', '.venv', 'bin', 'python')
        if os.path.isdir(tapes) and os.path.exists(venv):
            subprocess.run([venv, '-I', os.path.join(ROOT, 'emulator', 'tools', 'make_tapes.py'), '--disk', a.out], check=True)
        return
    logs = sorted(glob.glob(os.path.join(ROOT, 'unit/logs/*/log_*.txt')))
    log = a.log or logs[-1]
    want = {}
    for line in open(log, errors='replace'):
        m = re.search(r"user/pk/(.+?)\.pack '(.+?)' version (\d+) is placed", line)
        if m:
            cur = (m.group(1), m.group(2), int(m.group(3)))
        m2 = re.search(r'its (\d+) bytes read', line)
        if m2 and cur:
            want[cur[1]] = (cur[0], cur[2], int(m2.group(1)))
            cur = None
    cands = set()
    for pat in ['install-page/builder/*.pack', 'install-page/builder/local-packs/*.pack', 'builder/*.pack',
                'third-party/hasis_field-packs/dist/*.pack', 'third-party/LaP0573_open-field-packs/*.pack',
                'third-party/Reverdy-Carrasco_save-mod/out/*.pack', 'third-party/pack-downloads/*/*.pack',
                'op1f-packs/out/*.pack', 'op1f-synths/out/*.pack', 'unit/install-folder/packs/*.pack']:
        cands.update(glob.glob(os.path.join(ROOT, pat)))
    found, near = {}, {}
    for c in sorted(cands):
        info = pack_info(c)
        if not info or info[0] not in want:
            continue
        if want[info[0]][1:] == info[1:] and info[0] not in found:
            found[info[0]] = c
        elif info[0] not in near or info[1] > near[info[0]][1]:
            near[info[0]] = (c, info[1], info[2])
    if os.path.exists(a.out):
        shutil.rmtree(a.out)
    os.makedirs(a.out)
    listing = json.load(open(os.path.join(ROOT, 'unit/install-folder/listing-after.json')))
    for x in listing:
        if x['dir']:
            os.makedirs(os.path.join(a.out, x['path']), exist_ok=True)
    manifest = {'unit_log': os.path.relpath(log, ROOT), 'files': {}}
    disp = os.path.join(ROOT, 'unit/display')
    for f in sorted(os.listdir(disp)):
        src = os.path.join(disp, f)
        dst = 'content/kerntable.json' if f == 'kerntable.json' else 'content/display/' + f
        shutil.copyfile(src, os.path.join(a.out, dst))
        manifest['files'][dst] = os.path.relpath(src, ROOT)
    # small files of the unit's disk whose content we know or can stand in for (sizes from listing-after.json)
    open(os.path.join(a.out, 'firmware.version'), 'w').write('1.7.3+0\n')      # 8 bytes on the unit; content inferred
    manifest['files']['firmware.version'] = 'invented: "1.7.3+0\\n" (the unit has 8 bytes; the log says 1.7.3)'
    open(os.path.join(a.out, 'user/init_complete'), 'w').write('ok\n')         # 3 bytes on the unit; content unknown
    manifest['files']['user/init_complete'] = 'invented: 3 bytes, the content is not known'
    # content/tape01/tape.json: the firmware asserts that it can read it when it makes the first tape
    # (tape_db.cpp:46); the unit has 240 bytes there that we do not have. A stand-in object:
    os.makedirs(os.path.join(a.out, 'content/tape01'), exist_ok=True)
    open(os.path.join(a.out, 'content/tape01/tape.json'), 'w').write('{"tape_type": 0}\n')
    manifest['files']['content/tape01/tape.json'] = 'invented: {"tape_type": 0} (the unit has 240 bytes; the key is the one the firmware sets)'
    # user/tape_index.json: a JSON array the firmware iterates for 'label' and 'active' (read at 0x8d4fc298;
    # a missing index aborts at 0x8d4fcb30). The unit has 313 bytes for its 8 tapes; the labels are stand-ins.
    idx = [{"label": "tape %02d" % i, "active": i == 1} for i in range(1, 9)]
    open(os.path.join(a.out, 'user/tape_index.json'), 'w').write(json.dumps(idx, separators=(',', ':')) + '\n')
    manifest['files']['user/tape_index.json'] = 'invented: 8 tapes "tape 01".."tape 08", the first active (the unit has 313 bytes)'
    # the tapes themselves, as the firmware makes a new one (seen in the emulator with no index: it copies
    # content/tape01/tape.json to user/tape01.json and writes an empty block map of 7756 bytes, the unit's size)
    seed = os.path.join(ROOT, 'emulator/seed/user/empty_tape_map.bin')
    for i in range(1, 9):
        tape = {"tape_type": 0, "version": 1, "track": 0, "pos": 0, "loop": False, "loop_in": 0, "loop_out": 0,
                "temposyncout": 0, "temposynctype": 0, "tempometronomelevel": 40, "tempometronometype": 0,
                "tempobpmdecimal": 1200, "mixer_params": [16384] * 8}   # the keys the firmware asks (0x8c0c34b6..); values invented
        open(os.path.join(a.out, 'user/tape%02d.json' % i), 'w').write(json.dumps(tape, separators=(',', ':')))
        manifest['files']['user/tape%02d.json' % i] = 'as the firmware makes a new tape (stand-in for the unit\'s)'
        if os.path.exists(seed):
            shutil.copyfile(seed, os.path.join(a.out, 'user/tape%02d_map.bin' % i))
            manifest['files']['user/tape%02d_map.bin' % i] = 'the empty block map the firmware wrote in the emulator'
    for name, (fname, ver, size) in sorted(want.items()):
        if name not in found:
            if name not in near:
                print('MISSING: %s version %d (%d bytes)' % (name, ver, size))
                continue
            c, v2, s2 = near[name]
            print('NOT THE UNIT\'S: %s version %d (%d bytes) is not here; taking version %d (%d bytes) %s'
                  % (name, ver, size, v2, s2, os.path.relpath(c, ROOT)))
            found[name] = c
            manifest.setdefault('not_the_units', []).append({'pack': name, 'unit_version': ver, 'used_version': v2})
        dst = 'user/pk/%s.pack' % fname
        shutil.copyfile(found[name], os.path.join(a.out, dst))
        manifest['files'][dst] = os.path.relpath(found[name], ROOT)
        print('%-10s v%-3d %7d  %s' % (name, ver, size, os.path.relpath(found[name], ROOT)))
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import standin_content
    standin_content.write(a.out, manifest)
    json.dump(manifest, open(os.path.join(a.out, 'manifest.json'), 'w'), indent=1)
    print('disk at', a.out, 'from', os.path.relpath(log, ROOT))


main()
