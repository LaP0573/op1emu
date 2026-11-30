# Porting op1emu to another OS or CPU

op1emu was written and tested on macOS on Apple silicon (M1 Max; macOS 15 and later) only. No port has been tried yet. This page lists everything in the code that is specific to macOS or to an ARM64 Mac, found by reading the sources, and what a port to Linux or Windows needs. If you port it, add what you learn here, and tell [GAPS.md](GAPS.md) if your port's results differ from a Mac's.

## The short version

- **The emulator itself** (`src/`, `core/`) is C for a POSIX system: Unix sockets, `fork`, `poll`, `clock_gettime`, `dirent`. It builds with clang. Three pieces are Mac-only: the JIT (`core/bfin-jit.c`), the live view's disk clone (`clonefile` in `src/live.c`) and the CoreMIDI port (`src/usbmidi.c`, loaded only on request).
- **Linux, ARM64 or x86-64:** replace `clonefile`, compile the JIT out (or port it, on ARM64), change two Makefile flags. Everything else should build as is.
- **Windows:** use WSL2 (a Linux build). A native port would have to replace `fork`, Unix sockets and the POSIX calls.

## The emulator (C)

| Where | What is Mac-specific | What a port needs |
| --- | --- | --- |
| `Makefile` | `CFLAGS` has `-mcpu=apple-m1`. | `-march=native`, or the target's own `-mcpu`. |
| `Makefile` | `CC = clang`. The block engine (`core/bfin-fast.c`) uses `__attribute__((musttail))` for its guaranteed tail calls. | clang on any OS. GCC 15 also has `musttail`; older GCC does not. Without it, `-DTH_NO_MUSTTAIL` builds ordinary calls (the `make pgo` build uses it: slower, still correct). |
| `Makefile`, `make pgo` | The profile step uses `xcrun llvm-profdata` and `cp -c -R` (an APFS clone). | `llvm-profdata` from the LLVM install, and `cp -R`. The profile (`pgo/op1emu.profdata`) is optional: the build skips it when it is not there. |
| `core/bfin-jit.c`, `core/bfin-jit-a64.h` | **The JIT emits ARM64 code** and uses macOS's JIT interface: `mmap` with `MAP_JIT`, `pthread_jit_write_protect_np` around every write of code, `sys_icache_invalidate` from `<libkern/OSCacheControl.h>`. It maps its 256 MiB region near the binary so ADRP reaches the emulator's globals. It is included unconditionally at the end of `core/bfin-fast.c`. | **There is no build switch to leave it out yet.** `--no-jit` only turns it off at run time; it still has to compile. To build without it: guard the `#include "bfin-jit.c"` in `core/bfin-fast.c` and give stubs for what the rest calls: `emu_jit` (an int), `jit_init`, `jit_on` (returns 0), `jit_flush`, `jit_count_block`, `bfin_jit_stats`, `bfin_jit_selftest`, `bfin_jit_dump`. On Linux ARM64 a port keeps the emitter and replaces the three calls: `mmap` with `PROT_READ \| PROT_WRITE \| PROT_EXEC` (or a double mapping where the kernel refuses RWX), no write protect toggle, and `__builtin___clear_cache` for the instruction cache. The ADRP reach still needs the region within 4 GiB of the globals. On x86-64 the JIT cannot run; the interpreter, the decoded-instruction cache and the block engine give results identical to the JIT's, about 1.5 to 1.7 times slower. |
| `src/live.c` | `#include <sys/clonefile.h>` and `clonefile()`: every live session gets an instant APFS copy of the booted disk. | Linux: a reflink copy (`ioctl FICLONE` on Btrfs or XFS) or a plain recursive copy (slower restarts, same results). |
| `src/live.c` | `fork()`: the booted emulator stays frozen and forks a session for every connection. | Works on Linux. No native Windows equivalent (WSL2 has it). |
| `src/live.c`, `src/usbmidi.c` | Unix domain sockets (`AF_UNIX`). macOS limits a socket path to 103 bytes; the code checks it. | Linux allows 107. Native Windows has `AF_UNIX` since Windows 10, but not the rest of this code's POSIX calls. |
| `src/usbmidi.c` | `--usb-midi-port NAME` makes a CoreMIDI virtual port, loaded with `dlopen` from `/System/Library/Frameworks/` only when the option is given. `--usb-midi-socket` is plain POSIX. | Linux: an ALSA sequencer virtual port (`snd_seq`) in place of CoreMIDI. Windows: a virtual MIDI driver (teVirtualMIDI, as loopMIDI uses). Until then, use `--usb-midi-socket`: the door's scripts and zprobe's tools talk to the socket. |
| `src/rom.c` | The boot ROM's libm stand-ins call the host's `logf`, `cosf`, `sinf`, `expf`, `log10f`, `asinf`, `atan2f`, `fmodf`, `tan`, `log10`. Results already differ in the last bit between macOS versions. | glibc, musl and MSVC will differ more. Runs on another OS are not bit-exact against a Mac's. Planned fix: one correctly rounded implementation compiled in (CORE-MATH, MIT), [GAPS.md](GAPS.md) H3. `--rom` with your own ROM capture avoids rom.c's libm entirely. |
| `core/emu_bus.h`, `src/emu.c` | Memory is read as `*(uint32_t *)` at any alignment. | A little-endian host that allows unaligned loads (ARM64 and x86-64 do). |
| `src/hle_fs.c` | The emulated disk is a host folder. macOS's APFS is case-insensitive by default; Linux file systems are case-sensitive; yaffs on the unit is case-sensitive. | Not checked: a firmware or pack open with another case than the file's name could find the file on a Mac and not on Linux, or the reverse. Report any difference. |

## Scripts and tools

| File | What is Mac-specific | What a port needs |
| --- | --- | --- |
| `live.sh` | Runs `/opt/homebrew/bin/python3.12` for `tools/make_disk.py` and `tools/sync_packs.py`; uses `lsof` to see whether port 8020 is taken. | `python3` from the `PATH`; `ss -ltn` or `fuser` on Linux. |
| `live.command` | A Finder double-click file. Uses `lsof -t` to stop a view already on 8020 and `open URL` to open the browser. It exists because macOS runs processes started from background tools in a lower priority band (the live view ran at half speed); started from Terminal it gets the fast cores. | Not needed elsewhere. `xdg-open` on Linux, `start` on Windows. |
| `iter.sh`, `tools/ctx.sh` | `/opt/homebrew/bin/python3.12`. `ctx.sh` also calls open-field's `tools/bfin_sweep.py` from the layout below. | `python3` from the `PATH`. |
| `run.sh` | Plain `cp -R`, `sleep`, `kill`. | Portable. |
| `tools/live_server.py` | Copies the disk with `cp -c -R` (an APFS clone) and falls back to `shutil.copytree` when that fails. Uses `start_new_session`, `os.killpg` and `asyncio`'s `add_signal_handler`. | Portable on Linux as is. Windows (not WSL) lacks process groups and `add_signal_handler`. |
| `tools/page_test.mjs` | Starts Chrome from `/Applications/Google Chrome.app/Contents/MacOS/Google Chrome`; makes its profile in `/tmp`. | The Chrome or Chromium path of your system; `os.tmpdir()`. |
| `tools/usbmidi_door.mjs` | Imports `../../install-page/builder/door.mjs` (open-field's install page client). | The open-field layout below, on any OS. |
| `tools/make_disk.py`, `tools/sync_packs.py`, `tools/make_tapes.py` | Assume the open-field layout (`../unit/`, `../install-page/`, `../scripts/.venv/`). `make_tapes.py` needs numpy and soundfile; `frame_png.py` and `frames_png.py` need Pillow. | The same layout and packages on any OS. |
| README commands | Name `/opt/homebrew/bin/python3.12` and `../scripts/.venv/bin/python`. | Any Python 3.10+ with the packages above. |

## The folder layout the scripts expect

The scripts come from a checkout where this repository was `open-field/emulator/`, beside the owner's `unit/` folder (your firmware file, your disk copy, your ROM capture) and open-field's `install-page/` and `scripts/`. The easiest layout on any OS: clone open-field, put this repository in it as `emulator/`, and keep your own unit's files in `unit/` ([SETUP.md](../SETUP.md)). Making the paths configurable would help every port.

## How to check a port

Run the self-tests and compare a batch run with a Mac's:

```bash
./op1emu --self-test mult
```

```bash
./op1emu --self-test slots
```

```bash
./op1emu --self-test fast
```

```bash
./op1emu --self-test cplb
```

```bash
./op1emu --self-test jit 100000
```

(the last only where the JIT builds). Then boot your firmware with the same disk and input script on the port and on a Mac (`run.sh 300 --frames 100 --input input/meter-page.txt`) and compare `out/boot.log`, `out/frames/` and `out/shots/`. Without `--rtc` and with the same disk the runs should match byte for byte, except where rom.c's libm differs (H3 in [GAPS.md](GAPS.md)); run with `--rom` to rule that out.
