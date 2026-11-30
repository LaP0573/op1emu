"""make_tapes.py: the tapes' audio on the emulated eMMC, from the owner's own export of the unit's tapes.

    cd . && ../scripts/.venv/bin/python -I tools/make_tapes.py

The unit keeps a tape's audio outside yaffs, on a raw partition of its eMMC (src/disk/emmc_partition.cpp), and the
emulator answers the RSI driver's block reads and writes from a sparse file, disk/.emmc.img (src/hle_dev.c). This
fills that file the way the tape engine reads it, as seen in the emulator's log of those reads (research/emulator.md,
"The tapes' audio"):

- user/tapeNN_map.bin: "MB", a 16-bit version (1), then 4 tracks x 969 chunks of 16-bit block numbers, 0xffff for
  a chunk with nothing recorded. A chunk is 16384 frames of the tape (969 chunks: six minutes at 44.1 kHz).
- tape N has a raw partition of its own, number N - 1 of emmc_partition's table (logged by the emulator at its first
  read: tapes 1..8 at 4 GiB + (N - 1) GiB, 1 GiB each; the table is filled by the firmware, not by the emulator).
  Block b of the map is 128 KiB at the partition's byte offset b << 17 (its 128 KiB block b, not b + 1): one chunk
  of one track, 16384 frames, the left and right 32-bit words in turn. Proven from the firmware's own reads: the
  tape engine calls the partition read (0x8d500688: partition, byte offset, bytes, buffer, track, segment) with the
  offset map[track][segment] << 17 (94 of 94 reads of tape 6 playing: track 0 segment 62, map 790, offset 0x062c0000),
  and the partition read adds nothing (its sector is start x 1024 + offset / 512: 0x062c0000 -> sector 19076608 at
  tape 6's start 18432 x 1024). Until 2026-11-24 this wrote block b + 1 (the first look took sector 19076608 for
  segment 61's map value 789: the engine reads segments ahead), so runs of consecutive blocks played the chunk before
  and a lone block played silence. The engine reads a chunk straight into its cache slot (track t at the slot's data
  + t x 128 KiB), so this is also the layout deck documents.
- the export (tapes/<name>/track_1..4.wav: 44.1 kHz stereo 32-bit, WAV frame i = tape frame i) is matched to a tape
  by its tape.json, whose clips are the same as the dump's user/tapeNN.json.

What is not proven: the clips' "padding" blocks (padding_index.json) are not filled; the engine was not seen to read
them while playing. Frames of a mapped chunk outside every clip come from the export, which is silent there.
The export and this file are the owner's: never in a repository.
"""
import argparse, json, os, struct, sys
import numpy as np
import soundfile as sf

EMU = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
def part_block(tape):
    """The first 128 KiB block of tape N's raw partition: 8192 + 2048 (N - 1) in 512 KiB units."""
    return (8192 + 2048 * (tape - 1)) * 4
FRAMES = 16384
BLOCK = FRAMES * 8
CHUNKS = 969


def clips_key(clips):
    return json.dumps(sorted(clips, key=lambda c: (c.get('id', 0), c.get('ch', 0), c.get('start', 0))), sort_keys=True)


def read_map(path):
    m = open(path, 'rb').read()
    if m[:2] != b'MB':
        raise SystemExit('%s: not a tape block map' % path)
    w = struct.unpack('<%dH' % ((len(m) - 4) // 2), m[4:])
    if len(w) != 4 * CHUNKS:
        raise SystemExit('%s: %d entries, not 4 x %d' % (path, len(w), CHUNKS))
    return [w[t * CHUNKS:(t + 1) * CHUNKS] for t in range(4)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tapes', default=os.path.join(EMU, 'tapes'))
    ap.add_argument('--disk', default=os.path.join(EMU, 'disk'))
    a = ap.parse_args()
    user = os.path.join(a.disk, 'user')
    tapes = {}
    for n in range(1, 9):
        j = os.path.join(user, 'tape%02d.json' % n)
        if os.path.exists(j):
            tapes[clips_key(json.load(open(j)).get('clips', []))] = n
    exports = {}
    for name in sorted(os.listdir(a.tapes)):
        tj = os.path.join(a.tapes, name, 'tape.json')
        if not os.path.exists(tj):
            continue
        n = tapes.get(clips_key(json.load(open(tj)).get('clips', [])))
        if n is None:
            print('%s: no tape of the disk has its clips; left out' % name)
            continue
        exports[n] = name
    img = os.path.join(a.disk, '.emmc.img')
    used = {}
    written = 0
    with open(img, 'wb') as out:
        for n, name in sorted(exports.items()):
            mp = read_map(os.path.join(user, 'tape%02d_map.bin' % n))
            for t in range(4):
                wav = os.path.join(a.tapes, name, 'track_%d.wav' % (t + 1))
                data = None
                if os.path.getsize(wav) > 44:
                    data, sr = sf.read(wav, dtype='int32', always_2d=True)
                    if sr != 44100 or data.shape[1] != 2:
                        raise SystemExit('%s: %d Hz, %d channels' % (wav, sr, data.shape[1]))
                blocks = 0
                for c, b in enumerate(mp[t]):
                    if b == 0xffff:
                        continue
                    at = part_block(n) + b
                    if at in used:
                        raise SystemExit('block %d of tape %d track %d chunk %d is also %s' % (b, n, t + 1, c, used[at]))
                    used[at] = 'tape %d track %d chunk %d (map block %d)' % (n, t + 1, c, b)
                    chunk = np.zeros((FRAMES, 2), dtype='<i4')
                    if data is not None:
                        part = data[c * FRAMES:(c + 1) * FRAMES]
                        chunk[:len(part)] = part
                    out.seek(at * BLOCK)
                    out.write(chunk.tobytes())
                    blocks += 1
                    written += BLOCK
                print('tape %02d (%s) track %d: %d chunks' % (n, name, t + 1, blocks))
    json.dump({'blocks': {str(b): w for b, w in sorted(used.items())}, 'exports': {str(n): x for n, x in exports.items()}},
              open(os.path.join(a.disk, '.emmc.json'), 'w'), indent=0)
    print('%s: %d blocks, %.1f MB of audio (a sparse file)' % (img, len(used), written / 1e6))


main()
