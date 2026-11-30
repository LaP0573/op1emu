# Porting op1emu to another OS or CPU

op1emu was written and tested on macOS on Apple silicon (M1 Max; macOS 15 and later) only. A first Linux build (x86-64, gcc) is written up under "Linux, x86-64 with gcc" below. This page lists everything in the code that is specific to macOS or to an ARM64 Mac, found by reading the sources, and what a port to Linux or Windows needs. If you port it, add what you learn here, and tell [GAPS.md](GAPS.md) if your port's results differ from a Mac's.

## The short version

- **The emulator itself** (`src/`, `core/`) is C for a POSIX system: Unix sockets, `fork`, `poll`, `clock_gettime`, `dirent`. It builds with clang. Four pieces are Mac-only: the JIT (`core/bfin-jit.c`), the live view's disk clone (`clonefile` in `src/live.c`), the unit's restart (`_NSGetArgv` and `_NSGetExecutablePath` in `src/hle_dev.c`) and the CoreMIDI port (`src/usbmidi.c`, loaded only on request).
- **Linux, ARM64 or x86-64:** replace `clonefile`, compile the JIT out (or port it, on ARM64), change two Makefile flags. Everything else should build as is.
- **Windows:** use WSL2 (a Linux build). A native port would have to replace `fork`, Unix sockets and the POSIX calls.

## The emulator (C)

| Where | What is Mac-specific | What a port needs |
| --- | --- | --- |
| `Makefile` | `CFLAGS` has `-mcpu=apple-m1`. | `-march=native`, or the target's own `-mcpu`. |
| `Makefile` | No `-l` flags: macOS has the maths functions in libSystem. | glibc needs `-lm`, written after the sources. Nothing more on glibc 2.35: `dlopen` is in glibc itself since 2.34 (`-ldl` before that), and the emulator starts no thread. |
| `Makefile` | `CC = clang`. The block engine (`core/bfin-fast.c`) uses `__attribute__((musttail))` for its guaranteed tail calls. | clang on any OS. GCC 15 also has `musttail`; older GCC does not. Without it, `-DTH_NO_MUSTTAIL` builds ordinary calls (the `make pgo` build uses it: slower, still correct). On x86-64, GCC 11.4 and 12.3 turn every one of those calls back into a jump at `-O2` and above (seen in the disassembly and under a 64 KiB stack), so the stack stays flat there; GCC does not promise it. Below `-O2` (the sanitizer builds here were `-O1`) or with `-fprofile-generate` they stay calls and nest up to 65,536 deep: run such a build with `ulimit -s unlimited` or with `--no-fast`. With GCC also pass `-fwrapv` ("Linux, x86-64 with gcc" below). |
| `Makefile`, `make pgo` | The profile step uses `xcrun llvm-profdata` and `cp -c -R` (an APFS clone). | `llvm-profdata` from the LLVM install, and `cp -R`. The profile (`pgo/op1emu.profdata`) is optional: the build skips it when it is not there. With GCC (11.4 and 12.3 tried) the flags are `-fprofile-generate` and `-fprofile-use`. Give both builds the same `-dumpdir`: otherwise the second build does not find the profile, and with `-w` it says nothing. Run the training with `ulimit -s unlimited` (the row above). |
| `core/bfin-jit.c`, `core/bfin-jit-a64.h` | **The JIT emits ARM64 code** and uses macOS's JIT interface: `mmap` with `MAP_JIT`, `pthread_jit_write_protect_np` around every write of code, `sys_icache_invalidate` from `<libkern/OSCacheControl.h>`. It maps its 256 MiB region near the binary so ADRP reaches the emulator's globals. It is included unconditionally at the end of `core/bfin-fast.c`. | **There is no build switch to leave it out yet.** `--no-jit` only turns it off at run time; it still has to compile. To build without it: guard the `#include "bfin-jit.c"` in `core/bfin-fast.c` and give stubs for what the rest calls: `emu_jit` (an int), `jit_on` (returns 0), `jit_flush`, `jit_count_block`, `bfin_jit_stats`, `bfin_jit_selftest`, `bfin_jit_dump` (`jit_init` is called only from inside the JIT's own file). On Linux ARM64 a port keeps the emitter and replaces the three calls: `mmap` with `PROT_READ \| PROT_WRITE \| PROT_EXEC` (or a double mapping where the kernel refuses RWX), no write protect toggle, and `__builtin___clear_cache` for the instruction cache. The ADRP reach still needs the region within 4 GiB of the globals. On x86-64 the JIT cannot run; the interpreter, the decoded-instruction cache and the block engine give results identical to the JIT's, about 1.5 to 1.7 times slower. |
| `src/live.c` | `#include <sys/clonefile.h>` and `clonefile()`: every live session gets an instant APFS copy of the booted disk. | Linux: a reflink copy (`ioctl FICLONE` on Btrfs or XFS) or a plain recursive copy (slower restarts, same results). |
| `src/live.c` | `fork()`: the booted emulator stays frozen and forks a session for every connection. | Works on Linux. No native Windows equivalent (WSL2 has it). |
| `src/live.c`, `src/usbmidi.c` | Unix domain sockets (`AF_UNIX`). macOS limits a socket path to 103 bytes; the code checks it. | Linux allows 107. Native Windows has `AF_UNIX` since Windows 10, but not the rest of this code's POSIX calls. |
| `src/usbmidi.c` | `--usb-midi-port NAME` makes a CoreMIDI virtual port, loaded with `dlopen` from `/System/Library/Frameworks/` only when the option is given. `--usb-midi-socket` is plain POSIX. | Linux: an ALSA sequencer virtual port (`snd_seq`) in place of CoreMIDI. Windows: a virtual MIDI driver (teVirtualMIDI, as loopMIDI uses). Until then, use `--usb-midi-socket`: the door's scripts and zprobe's tools talk to the socket. |
| `src/rom.c` | The boot ROM's libm stand-ins call the host's `logf`, `cosf`, `sinf`, `expf`, `log10f`, `asinf`, `atan2f`, `fmodf`, `tan`, `log10`. Results already differ in the last bit between macOS versions. | glibc, musl and MSVC will differ more. Runs on another OS are not bit-exact against a Mac's. Planned fix: one correctly rounded implementation compiled in (CORE-MATH, MIT), [GAPS.md](GAPS.md) H3. `--rom` with your own ROM capture avoids rom.c's libm entirely. |
| `src/hle_dev.c` | The unit's restart (`--restart`) finds its own arguments and path with `_NSGetArgv`, `_NSGetArgc` (`<crt_externs.h>`) and `_NSGetExecutablePath` (`<mach-o/dyld.h>`). | Linux: `argc` and `argv` kept by `main`, and `execv("/proc/self/exe", ...)`. |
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

## Linux, x86-64 with gcc

A first build, made on 2026-11-30 from `2a52ddd`: Linux Mint 21.3 (Ubuntu 22.04's packages: glibc 2.35, gcc 11.4 and gcc 12.3), a Ryzen 7 3700X. No clang was at hand, so the clang path is untried. What ran, ran in the emulator only, nothing on a unit; what was only compiled or only read says so. The source changes it needed are not in `2a52ddd`.

What it needed:

- **The JIT left out.** The `#include "bfin-jit.c"` at the end of `core/bfin-fast.c` goes under `#if defined(__aarch64__) && defined(__APPLE__)`, with the seven stubs of the table above for every other host. (`__aarch64__` alone would pull the JIT's file into an ARM64 Linux build, where its three macOS calls do not compile yet.)
- **The restart in `src/hle_dev.c`.** `<crt_externs.h>`, `<mach-o/dyld.h>`, `_NSGetArgv`, `_NSGetArgc` and `_NSGetExecutablePath` are macOS's: the fourth Mac-only piece of the short version. The build here keeps `argc` and `argv` in `main` and calls `execv("/proc/self/exe", ...)`. That compiles and links; no restart was run.
- **`src/live.c`.** `<sys/clonefile.h>` and the `clonefile()` call under `#ifdef __APPLE__`. The `cp -R` behind it is already there. Compiled only: the live view was not run.
- **The build line**, the Makefile's one command with gcc's flags (`SRC` as in the Makefile):

```bash
gcc -O3 -march=native -flto=auto -g -w -DTH_NO_MUSTTAIL -fwrapv -fno-strict-aliasing -ffp-contract=off -I core -I src -o op1emu $SRC -lm
```

`-fno-strict-aliasing` and `-ffp-contract=off` are precautions, not findings: guest memory is read through cast pointers (`core/emu_bus.h`), and gcc with `-march=native` may otherwise fuse a multiply and an add into one instruction. Every build here had both and none was made without them, so whether gcc needs them is not known.

**Build with `-fwrapv` under gcc.** GDB's decoder of `Rn.L = Ra - Rb (RND12)` (in `decode_dsp32alu_0`, `core/bfin-sim.c`) adds two signed 32-bit values and then tests the sum's sign for overflow. Without the flag that overflow is undefined in C, and gcc folds part of the test away where Rb is `0x80000000` (the code then adds the constant `0x7fffffff`). Tried with a test program of our own: 17,020 edge cases of the five rounding forms (RND12 and RND20, add and subtract; RND), alone and in a multi-issue instruction, through each engine. "Differs" means: from what every build with `-fwrapv` gives (for `0x7fffffff - 0x80000000`: `7fff`, V set). The hardware's answer was not checked.

- gcc 11.4 at `-O3` without the flag: the block engine's handlers differ for Rb = `0x80000000` and Ra from `0x77fff801` to `0x7fffffff` (18 of the 17,020). The decoded cache and the plain decoder do not. At `-O2` nothing differs.
- gcc 12.3 without the flag, at `-O2` and at `-O3`: all three engines differ, for Ra from `0x7ffff801` to `0x7fffffff` (6 of the 17,020). `./op1emu --exec-test c405 400a deadbeef 7fffffff 80000000` prints `R0=dead0000` there; a build with the flag prints `R0=dead7fff`.
- The documented self-tests do not show it: `--self-test fast` compares the engines of one build from random states, which do not land on `0x80000000`. The gcc 11.4 `-O3` build without the flag prints `0 differ`, and its boot of 2 G instructions is the same byte for byte. The gcc 12.3 `-O2` build without the flag prints `0 differ` in `--self-test fast 1` too, its engines being wrong alike; it was not booted.
- With `-fwrapv`, every build and engine gave the same answers in all 17,020 cases. Whether clang needs the flag is not known: it was not tried.

What was checked:

- `--self-test mult`, `cplb`, `slots 2000` and `fast` pass with the counts `research/emulator.md` gives (7,372,800 cases; 10 of 10; 360,000 and 32,160; 3,552,000 runs, 0 differ). Part 2 of `slots` names four engines; with the stubs the fourth is the block engine again.
- A boot of the OS 1.7.3 image with open-field's second loader, on a stand-in disk (`tools/make_disk.py --invented`), where the base pack alone runs: every step of the boot, the tape screen, frames and sound. 12 G instructions with `input/keys.txt` end at the instruction limit.
- The three engines (the default, `--no-fast`, `--no-fast --no-dcache`) wrote the same `--checkpoint` stream, `boot.log`, `emu.log`, frames, shots, `--audio-raw` and disk files, byte for byte, with `input/meter-page.txt` and with a script that makes sound. (Each run from inside its own folder, with relative `--disk` and `--out` and with `--fixed-file-times`: the checkpoint's memory hash takes in the path.) So did gcc 11 at `-O2` and gcc 12 at `-O2`, against the build above, and six profile-guided builds on a third script (record to tape, then play). Two runs of one build are the same. All of this on the stand-in disk, on one machine.
- The tail calls: in the disassembly every threaded handler leaves by a jump or never returns, and the build runs with `ulimit -s 64`. Built at `-O1` with a sanitizer, the same sources overflow an 8 MiB stack in the block engine.
- Speed with the block engine alone, on a quiet machine: 114 M instructions a second on the write-up's bench (`--no-sport --input input/meter-page.txt --max 2200000000`, the invented disk); profile-guided 127 M with gcc 11 and 130 to 131 M with gcc 12; `--no-fast` 55 M, `--no-fast --no-dcache` 48 M. With a desktop in use the first figure was 101 to 105 M. In batch runs with sound (not the live view), on the stand-in disk, the build above kept 1.47 of real time idle, 1.01 with an empty tape playing and 0.60 while recording, at 60 frames a second. A disk with more packs asks more.
- File names: a boot with `-v` on ext4 logged one failed open, for a file the stand-in disk lacks, and none that failed by letter case. That is the stand-in disk with the base pack only; failed `stat` and `access` calls are not logged.

Notes on the tables above, from this build:

- **`run.sh`** under dash, which is `/bin/sh` on Debian and Ubuntu: a `shift` with nothing to shift ends the script, so `./run.sh` with no argument stops there (bash goes on). And nothing makes `out/`: in a fresh clone the copy of the disk and the redirections fail. That is not a Linux matter by the look of the script, but it was seen on Linux only. `S=${1:-30}; [ $# -gt 0 ] && shift; mkdir -p out` mends both (tried under dash and bash).
- **`tools/live_server.py`**: GNU `cp` has no `-c`, so every start takes the `shutil.copytree` fallback, and that writes a sparse file's holes out: a disk whose `.emmc.img` holds tape audio is copied at its whole length. `cp -a --reflink=auto --sparse=always`, as `tools/audio_ab/runner.py` has it, keeps the holes. (Tried with `cp` and Python; the live view itself was not run.)
- **A `disk` that is a symbolic link** is copied as a link by GNU `cp -R disk out/disk`: with an absolute link the run then writes into the one disk, and a relative link no longer leads anywhere from `out/`. `cp -R disk/. out/disk` copies the folder either way (GNU cp; not tried with macOS's).
- **`src/rom.c` on x86-64.** The signed divides (`r_sdiv`, `r_smod`, `r_sdivmod`, `r_sdiv64`) test for a divisor of 0; `INT_MIN / -1` is the other case C leaves undefined, and x86-64 ends the process on it (SIGFPE). `./op1emu --rom-call FILE 0402058c 80000000 ffffffff` dies in rom.c's stand-in (tried with 524,288 zero bytes as FILE), and `--rom-compare`'s edge cases hold that input (not run: no ROM capture). A build without a guard booted 1 G instructions without meeting it. ARM64's divide gives the dividend back and does not trap (by the instruction's definition; not run here), so a guard for the divisor -1 (quotient `0 - n`, remainder 0) keeps the Mac's answer. The builds here have it.
- **`src/live.c`**: the waiting emulator ends when `getppid()` is 1. On Linux an orphan goes to the nearest subreaper among its ancestors (a `systemd --user`, for what a desktop session started), which need not be process 1. From a terminal on this machine it was 1. The parent's pid kept at the start and compared with `getppid()` would do on every host. (By reading and a test program; the live view was not run.)

Not done: the live view, the unit's restart (`--restart`), the USB MIDI link, `--rom` and `--rom-compare` (no ROM capture at hand), a unit's own disk, packs beyond the base, any comparison with a Mac's run or with a unit, clang, ARM64. All of it is from one machine.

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

One known answer that the self-tests do not hold, worth a run with any new compiler: `./op1emu --exec-test c405 400a deadbeef 7fffffff 80000000` prints `R0=dead7fff` ("Linux, x86-64 with gcc" above). It goes through the plain decoder only: `dead0000` shows the fault, but `dead7fff` does not clear the build. gcc 11.4 at `-O3` without `-fwrapv` prints `dead7fff` and still differs in the block engine.
