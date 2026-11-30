# audio_ab: check the sound between pack changes

This kit boots op1emu twice from fresh copies of one disk. The two runs are A and B. They differ only in what you say: a pack's old and new file, a pack added or taken out, or a setting. Both get the same input from the first audio block. The kit then compares their outputs. Use it to show that a change leaves the sound alone, or to measure what it changes.

- **Python 3 standard library only.** numpy is used when it is installed, which is faster, and scipy for the loudness filter. Without them the answers are the same.
- **Runs on macOS and Linux.** The disk copies are APFS clones on macOS and reflinks on Linux where the file system has them. Elsewhere they are sparse copies.
- **Bring your own firmware.** Pass your own `open-field-os.ldr` with `--ldr FILE`, or set the environment's `OP1EMU_LDR`. You also bring your own disk, made by `tools/make_disk.py`. The kit ships no firmware, no unit files and no recordings. Its only audio is test signals it generates.

## The one command

To A/B a pack, put your new file in B. The pack of the same name on the disk stays in A:

```bash
export OP1EMU_LDR=/path/to/your/open-field-os.ldr
python3 -I tools/audio_ab/ab.py run --signal --amp --b-pack /path/to/new/mypack.pack
```

- `--signal` generates the line input: about 25 s of test signals after 10 s of silence.
- `--amp` makes an amp sound the active synth, so the line input reaches the master. An amp sound is one with TE's amp engine, found in `user/synth_slots.json`.
- The report says either **IDENTICAL**, every sample of both channels the same, or **DIFFERENT**, with the figures below.
- The exit code is 0 for identical and 3 for different.
- The work goes into `./ab-work/<time>/`: each side's `out/` (op1emu's logs, `audio.raw`, `prep.txt`, `cmd.txt`), `signal.wav`, `report.txt` and `report.json`.

The emulator is found through `--emu`, then `OP1EMU`, then `stable/op1emu`, then `./op1emu`. The base disk is found through `--disk`, then `OP1EMU_DISK`, then `disk/`. The base disk is only read.

Other ways to make A and B differ:

```bash
python3 -I tools/audio_ab/ab.py run --signal --amp --b-drop mypack
```

```bash
python3 -I tools/audio_ab/ab.py run --signal --amp --a-set packs-before/ --b-set packs-after/
```

```bash
python3 -I tools/audio_ab/ab.py run --signal --amp --b-edit user/op1.json:master.fx_active=1 --b-edit '?user/tape0[1-8].json:save_mod.fx_active=1'
```

- `--X-pack FILE` puts a pack file into side X (`a` or `b`). It replaces the pack of the same name, as named in the pack's header, and keeps the disk's file name. Repeat it for more packs.
- `--X-drop NAME` takes a pack out.
- `--X-set DIR` makes the side's packs exactly the `.pack` files of DIR.
- `--X-edit FILE:PATH=VALUE` changes one JSON value on the side's disk.
  - PATH is dotted, and a number in it is a list index.
  - VALUE is JSON.
  - FILE may hold wildcards.
  - A leading `?` skips a file or key that is not there.
- `--edit` makes a change on both sides.
- After the run, the kit reads each side's boot log. It warns when the loader did not place a pack that was on that side's disk. The loader refuses a pack whose checksums do not match the firmware, and a refused pack is not part of the A/B.

### Your own input

| Option | What it does |
| --- | --- |
| `--line-in FILE.wav` | Your own WAV as the line input instead of `--signal`. op1emu loops it, so make it at least as long as the run. |
| `--signal sine,bursts` | Only some parts of the test signal. The parts are `sine`, `steps`, `sweep`, `noise`, `bursts`, `chord` and `stereo` (`signals.py` says what each shows). |
| `--input SCRIPT` | An op1emu input script for both sides: keys, knobs and screenshots, one event a line, `TIME_MS down\|up\|press KEY`, `TIME_MS turn KNOB STEPS`. `--a-input` and `--b-input` give each side its own. |
| `--seconds N` | The unit's time to run. The default is the line input's length + 4 s. |
| `--from S --to S` | The window compared, in seconds from SPORT's first block. |
| `--seg S` | Segment length for the table. A generated signal uses its parts instead. |
| `--wav` | Also write `wav/a.wav`, `wav/b.wav` (24-bit) and `wav/diff.wav` (float, A minus B). |
| `--shift` | Line B up against A by whole blocks first. Only for key-timed sources (below). |
| `--tol DB` | The tolerance for "figures agree". The default is 0.1 dB. |
| `-- OPTS` | op1emu options for both sides, for example `-- --timing unit`. |

### Other commands

The pack-set tool is a generic cousin of a workspace's `unit_parity.py`. It makes a disk's `user/pk` from folders of your own pack files. It matches packs by name, or by the loader's checksum: the 32-bit word at byte 36 of every pack's header. The same checksum means the same pack contents, whatever the file is called.

```bash
python3 -I tools/audio_ab/ab.py packs --disk disk --from ~/my-packs --log my-unit-start-log.txt --check
```

- `--log` uses a unit's start log. The set becomes exactly the packs that log says the loader placed, matched by checksum, under the unit's own file names.
- `--name NAME` or `--name NAME@VERSION` puts a pack in. A bare name takes the newest version found.
- `--sum XXXXXXXX` puts a pack in by its checksum.
- `--drop NAME` takes a pack out.
- `--exact` makes the set exactly what `--name` and `--sum` named.
- `--check` only prints the plan. Without it, the files replaced or removed are kept in `DISK-pk-kept/<time>/`.

To compare two outputs made before (run folders, `--audio-raw` files or 44.1 kHz WAVs):

```bash
python3 -I tools/audio_ab/ab.py compare ab-work/T/a ab-work/T/b --from 10 --to 30
```

To get one output's figures:

```bash
python3 -I tools/audio_ab/ab.py figures ab-work/T/a --from 10 --to 30
```

To make blind listening files:

```bash
python3 -I tools/audio_ab/ab.py blind ab-work/T/a ab-work/T/b blind-out --from 10 --to 30 --abx 8
```

- It writes `X.wav` and `Y.wav`. They are A and B in a random order.
- Both files get one common gain: the louder peak goes to -1 dBFS, so the level difference between A and B stays.
- With `--abx N` it also writes `A.wav`, `B.wav` and N trials `X1..XN`.
- The answers are in `key.txt`. Do not open it before you listen.

To write a test-signal WAV for your own use:

```bash
python3 -I tools/audio_ab/ab.py signal sig.wav --seconds 40
```

## What "identical" means

op1emu feeds `--line-in` by audio block, not by time: frame 64·k of the file goes into receive block k. `--audio-raw` writes every block SPORT0 sends, from the first.

So two boots get the same input in the same block, even when one boots slower: a bigger pack, or a slower build. Their outputs line up frame for frame from SPORT's first block, with no alignment. "IDENTICAL" means every 32-bit sample of slots 0 and 1, the codec's left and right, is the same over the window.

The emulator is deterministic: the same disk, firmware, input and options give the same output, run after run. The self-test's A/A checks that.

## Caveats

These are learned from a whole-unit A/B of a master effect, and they decide whether a comparison means anything.

- **Key-timed sources do not compare sample for sample.**
  - op1emu hands keys in at the main loop's turns, and those turns move by 1 to 20 ms between two builds or pack sets.
  - Anything a key starts lands in other blocks: a note, PLAY on a tape, the sequencer.
  - For such a source, compare the figures, not the samples. `--shift` finds the best whole-block shift, but it can only line up one event. The figures of a passage agree to about 0.02 dB when nothing changed.
  - The line input has no such problem. Prefer it for anything that processes audio.
- **Put keys in the silence.**
  - The screens visited and the keys pressed before the music change levels.
  - On the tape screen from the start, the line input reached the master 7.2 dB quieter than after the synth key.
  - Give both sides the same input script, and do every key before the music starts: the generated signal's 10 s lead, set with `--lead`.
  - The kit warns about keys near the music.
- **The line input's level path.**
  - op1emu puts a cable into the line jack at 5 s of the unit's time, so the line input is the source from then on.
  - The input reaches the output through the active synth when that is an amp sound: TE's amp engine, then the slot's T3 effect, then any pack effect on that slot.
  - Then it goes through the master: the master effect (mother, or a pack's effect on the master), the master's EQ and volume.
  - What you hear is the input through that whole chain. `--amp` says which amp sound it picked and whether its effect is on.
  - Without an amp sound, the output stays silent, and the report says "both sides are silent".
- **Settings live in more than one file.**
  - With a pack like save mod, a tape keeps its own master (`save_mod` in `user/tapeNN.json`) and puts it back when the tape loads.
  - So change the master in `user/op1.json` *and* in the tapes, as in the example above.
  - A train or wagons chain is kept in `user/op1f.json`.
- **The emulator is not a unit.**
  - An identical A/B says the two pack sets compute the same samples in op1emu.
  - It does not say how either one times or behaves on a unit. Read `docs/GAPS.md`, and listen on a unit before a release.
  - `-- --timing unit` runs both sides with the unit's timing model.
- **The input file loops.** A WAV shorter than the run starts again. `--signal` pads its file to the run.

## Reading the figures

All levels are dBFS: 0 dB is full scale, and a full-scale sine reads 0 dB peak and -3 dB RMS.

| Figure | What it is | What a change means |
| --- | --- | --- |
| first differing frame | The first frame where A and B differ, with its time | Where the change starts acting. Before it, the outputs are the same. |
| frames differ, most \|d\|, RMS of d | How much differs | A most \|d\| of a few units (Q1.31 LSBs) is rounding-sized: inaudible, but still a change in the code's arithmetic. |
| peak, RMS | Sample peak and RMS over the window | A level change |
| crest | Peak over RMS | Smaller means more compression or clipping |
| env p95/p10 | The 95th over the 10th percentile of the 10 ms RMS envelope, over blocks above -120 dBFS | The dynamics. Smaller means flatter, from a compressor or a limiter. |
| lufs | Integrated loudness, BS.1770-4: K-weighted, 400 ms blocks, the -70 LUFS and -10 LU gates | Perceived loudness |
| side over mid | Side energy over mid energy | Stereo width. 0 dB is as wide as it is centred. |
| octave bands | Mid-signal energy per octave, 31.5 Hz to 16 kHz (Hann, Welch). A full-scale sine reads 0 dB in its band. | Tone: an EQ, a filter, added harmonics |
| null residual | The energy of A - B over A's, in dB | -inf is identical, around -20 dB is a clear change, and 0 dB means B is unrelated to A or louder. |
| gain-matched residual | The same, after B is scaled by its least-squares gain (the dB shown) | When only this one drops to the floor, the change is a level change, not a change of sound. |
| segments | The same figures per part of the generated signal (or per `--seg` seconds) | Which kind of signal the change affects: steps for a compressor's curve, bursts for attack and release, sweep and noise for tone |

The verdict says **IDENTICAL** or **DIFFERENT**. A DIFFERENT verdict also says whether the figures agree within `--tol` (default 0.1 dB, 0.5 dB for bands), and lists those that do not. For key-timed sources, "DIFFERENT, figures agree" is the expected result when nothing changed.

## Tests

The offline tests need no emulator and no firmware:

```bash
python3 -I tools/audio_ab/tests/test_audio_ab.py
```

The self-test needs your firmware and disk. It runs the offline tests, then an A/A of the same disk twice, which must be IDENTICAL and not silent. Then it runs an A/B with the master effect switched on in B, which must be DIFFERENT with the figures saying so. It takes about 2 minutes:

```bash
python3 -I tools/audio_ab/ab.py selftest --ldr /path/to/your/open-field-os.ldr
```

## Files

| File | What |
| --- | --- |
| `ab.py` | The command: `run`, `compare`, `figures`, `blind`, `signal`, `packs`, `selftest` |
| `runner.py` | Disk copies (clone, reflink or sparse copy), JSON edits, input scripts, starting and stopping op1emu |
| `packset.py` | Pack headers, matching by name or checksum, a unit's start log, the `packs` command |
| `audio.py` | `--audio-raw` and WAV reading and writing |
| `figures.py` | Identity, shift, level figures, loudness, bands, null test |
| `compare.py` | The report, as text and JSON |
| `signals.py` | The generated test signals |
| `blind.py` | Blind X/Y and ABX files with a key |
| `selftest.py`, `tests/` | The self-test and the offline tests |
