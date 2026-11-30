# op1emu: private share

An emulator of the OP-1 Field (ADSP-BF707 core, devices, live browser view). GPL-3 (`core/bfin-sim.c` is GDB's Blackfin simulator). Not affiliated with Teenage Engineering.

**This repository holds code only.** No firmware, no ROM capture, no copy of a unit's disk, no tape audio, no TE font or pictures. You bring your own, from your own unit.

## What you need to supply

| Needed | Where the code looks | How you get it |
| --- | --- | --- |
| The firmware image (OS 1.7.3 with open-field's loader) | `../unit/install-folder/open-field-os.ldr` (`LDR` in the Makefile) | your own firmware file, patched by open-field's builder |
| A copy of your unit's disk (drive mode) | `../unit/dump/<date>/storage-*` | `tools/make_disk.py` builds `disk/` from it |
| Optional: boot ROM capture | `../unit/capture/<date>/memory/rom.bin` (`--rom`) | open-field's capture session; `src/rom.c` is the default |
| Optional: tape audio | `tapes/` | `tools/make_tapes.py` |
| Optional: the unit's font glyphs for the drawing | `web/te_glyphs.json` | made by `web/make_device.py` from `unit/display/op_font_34.svg` |
| Optional: empty tape map | `emulator/seed/user/empty_tape_map.bin` | from your unit |

Paths in the scripts come from the original layout (this folder was `open-field/emulator/`, beside `unit/` and `research/`). Easiest: clone open-field, put this repo in it as `emulator/`, and keep your unit files in `unit/`.

## Build and run (macOS, Apple silicon)

```bash
make
python3 -I tools/make_disk.py
./live.sh        # then open http://localhost:8020/
```

`README.md` is the full write-up (options, input scripts, timing model, USB MIDI). `docs/emulator.md` has the evidence for each model.

## Not included on purpose

`disk/`, `tapes/`, `out*/`, `results/`, `pgo/` (profile of a boot of the image), `stable*/` (built binaries), `web/te_glyphs.json`.
