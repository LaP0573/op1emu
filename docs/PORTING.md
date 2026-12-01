# Porting op1emu to another OS or CPU

op1emu was written and tested on macOS on Apple silicon (M1 Max; macOS 15 and later) only. No port has been tried yet. This page lists everything in the code that is specific to macOS or to an ARM64 Mac, found by reading the sources, and what a port to Linux or Windows needs. If you port it, add what you learn here, and tell [GAPS.md](GAPS.md) if your port's results differ from a Mac's.

## The short version

- **The emulator itself** (`src/`, `core/`) is C for a POSIX system: Unix sockets, `fork`, `poll`, `clock_gettime`, `dirent`. It builds with clang. Three pieces are Mac-only: the JIT (`core/bfin-jit.c`), the live view's disk clone (`clonefile` in `src/live.c`) and the CoreMIDI port (`src/usbmidi.c`, loaded only on request).
- **Linux, ARM64 or x86-64:** replace `clonefile`, compile the JIT out (or port it, on ARM64), change two Makefile flags. Everything else should build as is.
- **Windows:** a native build exists (`win/build.ps1`, "Windows, native" below): the batch emulator and the live view (`win/live.ps1`), no JIT. The USB MIDI link works over TCP (`--usb-midi-socket tcp:PORT`).

## The emulator (C)

| Where | What is Mac-specific | What a port needs |
| --- | --- | --- |
| `Makefile` | `CFLAGS` has `-mcpu=apple-m1`. | `-march=native`, or the target's own `-mcpu`. |
| `Makefile` | `CC = clang`. The block engine (`core/bfin-fast.c`) uses `__attribute__((musttail))` for its guaranteed tail calls. | clang on any OS. GCC 15 also has `musttail`; older GCC does not. Without it, `-DTH_NO_MUSTTAIL` builds ordinary calls (the `make pgo` build uses it: slower, still correct). |
| `Makefile`, `make pgo` | The profile step uses `xcrun llvm-profdata` and `cp -c -R` (an APFS clone). | `llvm-profdata` from the LLVM install, and `cp -R`. The profile (`pgo/op1emu.profdata`) is optional: the build skips it when it is not there. |
| `core/bfin-jit.c`, `core/bfin-jit-a64.h` | **The JIT emits ARM64 code** and uses macOS's JIT interface: `mmap` with `MAP_JIT`, `pthread_jit_write_protect_np` around every write of code, `sys_icache_invalidate` from `<libkern/OSCacheControl.h>`. It maps its 256 MiB region near the binary so ADRP reaches the emulator's globals. It is included unconditionally at the end of `core/bfin-fast.c`. | **There is no build switch to leave it out yet.** `--no-jit` only turns it off at run time; it still has to compile. To build without it: guard the `#include "bfin-jit.c"` in `core/bfin-fast.c` and give stubs for what the rest calls: `emu_jit` (an int), `jit_init`, `jit_on` (returns 0), `jit_flush`, `jit_count_block`, `bfin_jit_stats`, `bfin_jit_selftest`, `bfin_jit_dump`. On Linux ARM64 a port keeps the emitter and replaces the three calls: `mmap` with `PROT_READ \| PROT_WRITE \| PROT_EXEC` (or a double mapping where the kernel refuses RWX), no write protect toggle, and `__builtin___clear_cache` for the instruction cache. The ADRP reach still needs the region within 4 GiB of the globals. On x86-64 the JIT cannot run; the interpreter, the decoded-instruction cache and the block engine give results identical to the JIT's, about 1.5 to 1.7 times slower. |
| `src/live.c` | `#include <sys/clonefile.h>` and `clonefile()`: every live session gets an instant APFS copy of the booted disk. | Linux: a reflink copy (`ioctl FICLONE` on Btrfs or XFS) or a plain recursive copy (slower restarts, same results). |
| `src/live.c` | `fork()`: the booted emulator stays frozen and forks a session for every connection. | Works on Linux. Windows has none: there an emulator is one session, and the server keeps a second one booted and waiting ("Windows, native" below). |
| `src/live.c`, `src/usbmidi.c` | Unix domain sockets (`AF_UNIX`). macOS limits a socket path to 103 bytes; the code checks it. | Linux allows 107. Both files make their sockets through `src/sock.h`, which also takes `tcp:PORT` in place of a path (`--live tcp:PORT`, `--usb-midi-socket tcp:PORT`): it listens on 127.0.0.1 only, on every host (the only form on Windows, which takes no path). Where the host has Unix sockets, a path is the safer form: its file is guarded by the folder it lies in, while a port on 127.0.0.1 is open to every process of every user on the machine (and a web page can send bytes blind to it), which for `--usb-midi-socket` means bytes to the emulated unit's door. |
| `src/usbmidi.c` | `--usb-midi-port NAME` makes a CoreMIDI virtual port, loaded with `dlopen` from `/System/Library/Frameworks/` only when the option is given. `--usb-midi-socket` is plain POSIX, or `tcp:PORT` anywhere. On other hosts `--usb-midi-port` stops with a line that says so. | Linux: an ALSA sequencer virtual port (`snd_seq`) in place of CoreMIDI. Windows: a virtual MIDI driver (teVirtualMIDI, as loopMIDI uses). Until then, use `--usb-midi-socket`: the door's scripts and zprobe's tools talk to the socket. |
| `src/rom.c` | The boot ROM's libm stand-ins call the host's `logf`, `cosf`, `sinf`, `expf`, `log10f`, `asinf`, `atan2f`, `fmodf`, `tan`, `log10`. Results already differ in the last bit between macOS versions. | glibc, musl and MSVC will differ more. Runs on another OS are not bit-exact against a Mac's. Planned fix: one correctly rounded implementation compiled in (CORE-MATH, MIT), [GAPS.md](GAPS.md) H3. `--rom` with your own ROM capture avoids rom.c's libm entirely. |
| `core/emu_bus.h`, `src/emu.c` | Memory is read as `*(uint32_t *)` at any alignment. | A little-endian host that allows unaligned loads (ARM64 and x86-64 do). |
| `src/hle_fs.c` | The emulated disk is a host folder. macOS's APFS is case-insensitive by default; Linux file systems are case-sensitive; yaffs on the unit is case-sensitive. | Not checked: a firmware or pack open with another case than the file's name could find the file on a Mac and not on Linux, or the reverse. Report any difference. |

## Windows, native (x64, clang)

`win/build.ps1` builds `op1emu.exe` with clang for Windows (the MSVC target). The clang that Visual Studio's "C++ Clang tools" component installs will do; no MSYS, Cygwin or WSL is needed.

```powershell
powershell -ExecutionPolicy Bypass -File win/build.ps1
```

What it is today: the batch emulator (`--input`, `--frames`, shots, `--timing`, the self-tests) and the live view. The USB MIDI link is there, over TCP on 127.0.0.1: `--usb-midi-socket tcp:PORT` (a Unix socket's path is refused), and so is the unit's restart (`--restart`: the emulator starts itself again as a child, waits for it and ends with its exit code; the child dies if the waiting one is killed). Not in it yet: the live view's own USB MIDI link (`live_server.py --usb-midi` stops with a line that says so). `--usb-midi-port` (CoreMIDI) is macOS only.

The live view, with your own image:

```powershell
powershell -ExecutionPolicy Bypass -File win/live.ps1 -Ldr <your os.ldr> -Open
```

`win/live.ps1` builds `op1emu.exe` when there is none, runs `tools/live_server.py` and, with `-Open`, opens http://localhost:8020/ in the browser. `-Disk DIR` names a disk folder other than `disk/`, `-Port N` another port. Ctrl-C stops it. The page, its keys and its sound are the Mac's.

How it is built:

- The sources are compiled as they are. `win/win_compat.h` is included before each of them (`-include`), `win/include/` stands in for `<unistd.h>` and `<dirent.h>`, and `win/win_compat.c` holds the POSIX calls the sources use, over Win32 and the C runtime.
- No JIT: `core/bfin-fast.c` includes `core/bfin-jit.c` only on an ARM64 Mac, and `core/bfin-jit-none.c` elsewhere (the same names, never on). A Linux or x86-64 build can use the same file.
- `src/live.c` and `src/usbmidi.c` are in: they call the sockets through `src/sock.h` (Winsock here). `live.c`'s fork and `usbmidi.c`'s CoreMIDI part are compiled on the other hosts only.
- The restart cannot replace the process as `execv` does: the emulator starts itself again as a child (in a job object, so it dies with its parent), waits for it and ends with its exit code. A log that is open cannot be renamed, so the old logs are copied to their `-before-K` names instead; and before the child runs, the waiting process closes every file it holds, so the new run can rename and delete on the disk what the old one had open. A child here inherits every open file unless told otherwise, so the files are first marked as not to be handed down: the new run holds none of the old run's.

The live view with no `fork`:

- An emulator is one session. Started with `--live tcp:PORT`, it waits for the server's connection, shows the boot, and at `--live-fork-ms` runs on as the session, on the same connection, on the disk and in the folder it was started with (`--disk`, `--out`). Nothing is cloned or opened again.
- The server starts a second emulator with `--live-spare`: it boots unseen and then waits, frozen at the booted moment and using no processor time, for the one connection it will serve. The page's restart ends the session and connects to that spare, which runs on at once; the next spare boots behind it. A restart that comes before the spare has booted waits for it.
- Each emulator has its own copy of the disk in `out/live/s-N/` (N counts the starts). The copy is real bytes: 880 MB and about 2 s here, for a disk with a unit's samples. An ended session loses its copy of the disk; the newest two keep their logs and sound.
- A waiting spare ends by itself when the server is gone, as the booted emulator does on the other hosts (there it asks `getppid`, here it holds the parent's handle). A session ends when its connection does. (One that found its connection gone while writing ran on unseen, on every host: it stops now, as one that finds it gone while reading always did.)
- `win/live.ps1` starts a session at 8000 ms of the unit's time, not the server's 6000 (`-ForkMs`). The firmware works flat out for its first 7 s or so. With no JIT that stretch runs at about 0.6 of real time here, and a session started at 6000 showed it as two slow seconds after every restart.

What Windows needed, for whoever ports more:

- `long` and the C runtime's `off_t` are 32 bits. The compat header makes `off_t`, `lseek`, `stat` and `fstat` 64 bits (the eMMC image passes 4 GB).
- Files open in text mode by default, which writes `\r\n` for `\n`. A constructor sets binary mode for every file and for stdout and stderr, so the outputs are the Mac's bytes.
- The C runtime stops the program on arguments POSIX allows: `open` with a mode such as 0644 (only its read and write bits are passed on), `setvbuf` with `_IOLBF` and a size of 0 (the stream is left unbuffered instead).
- `rename` does not replace an existing file (the compat one does). A file that is open cannot be deleted or renamed; no boot or run below met that.
- A file has no holes unless it is marked sparse. The eMMC image (`.emmc.img`) is written many GiB in with nothing before: the first tape recording made a file of 14.5 GB, and the unit stood still while it grew. Marked sparse, the same recording takes 1.5 MB.
- `Sleep` and a socket wait's timeout move in steps of 15.6 ms unless the program asks for finer ones. The live view asks for 1 ms (`timeBeginPeriod`): it keeps pace with the clock in waits of a millisecond or two.
- `WSAPoll` returns at once when it is given no socket, where `poll` waits out its timeout: `sock_wait` sleeps then.
- A connection to a port nobody listens on fails only after about 2 s, not at once: the server gives each try a quarter of a second.
- Git for Windows checks text files out with CRLF unless told otherwise: `.gitattributes` keeps LF, for the shell scripts and the input scripts.
- NTFS is case-insensitive, as APFS is by default.

Checked on Windows 11, x86-64 (a Ryzen 9 9950X3D), clang 19.1.5, Python 3.13, Node 24, in the emulator only:

- `--self-test mult`, `slots`, `fast` and `cplb` pass.
- A boot of the OS 1.7.3 image with open-field's second loader and eight packs, on a copy of a unit's disk, reaches the tape screen ("8 pack(s) run, 0 left out").
- Four runs side by side with `input/modes.txt`, each on its own `--disk` and `--out`, wrote the same `boot.log`, shots and last frame, byte for byte. The same run with the build before the live view and with this one: the same three, byte for byte.
- Speed with the block engine alone: about 300 M instructions a second while booting, 120 to 140 M a second over a run (44 s of the unit's time in 35 s).
- The USB MIDI link on `tcp:PORT`: the unit answers a MIDI identity request, and a second client is refused. The door's whole change through a client of our own (a pack sent and checked, the unit's restart, the new start checked), about ten times: every restart came back on the same port 6 to 7 s later, with the logs before kept. After a restart the new run holds one handle on each of its own files (before the mark above: two on its log, on the emulator's notes and on the eMMC image, one of each the old run's).
- A client that connects in the first seconds, before the unit's USB is set up, has its bytes dropped, as on every host (`src/usbmidi.c`): a client does well to wait for an answer to an identity request before it sends anything else. A connection that follows another client's leaving at once can be refused once; try again.
- The live view in a Chromium browser: the tape screen, keys by click, a knob by the wheel, restart, and the page's sound (44,100 frames a second reach it; a held synth note at -19 dBFS). Idle on the tape screen the unit keeps real time: speed 0.98 to 1.01, 60 frames a second, about 90 M instructions a second. While the tape plays it leaves every second frame out to keep real time. A held note being recorded onto the tape runs at 0.9 to 1.0, the second after the stop at 0.5 to 0.8.
- The page's restart: the new session's first frame came 7 to 22 ms after the click when the spare was booted. The spare is booted about 14 s after a restart (2 s the copy of the disk, the rest the boot to 8000 ms); a restart 1.5 s after another waited 12.5 s for it. A waiting spare took 0.000 s of processor time in 3 s.
- `tools/live_test.mjs` with five restarts: every check passes but the two that need a tape with sound (the playing tape sounds, the mixer's meters move). The disk had no export of the tapes' audio (`tools/make_tapes.py`), so its tapes play silence. A note recorded onto the tape in the emulator does play back (-10 dBFS).
- The server stopped with Ctrl-C: it and its two emulators were gone at once. The server killed: its session and its spare ended by themselves within a second, six times of six.
- `tools/page_test.mjs` was not run: it starts Chrome from its macOS path and plays a pack this disk does not have.

Not compared with a Mac's run yet. A disk whose `.emmc.img` holds a tape recording is not served well yet: Python's copy of a folder writes a sparse file's holes out (a 2 GiB file with 1 MiB of data took 2 GiB as a copy here, Python 3.13), so each emulator's copy of such a disk would take the image's whole length, 14.5 GB for the recording above. The server needs a copy that keeps the holes.

**Not built on Windows yet (2026-11-30):** the four sources that came after this port, `src/parity.c`, `src/wbuf.c`, `src/msi.c` and `src/msi_sync.c` (the options `--msi`, `--wbuf`, `--sec-book`, `--sec-nest` and the parity modes). They are in `win/build.ps1`'s list, since the others call into them. They use nothing the port has not met (`pread`, `pwrite`, `dirent`, `stat`), but nobody has compiled or run them there; `--self-test msi` opens `/dev/null` for its log. Build, run `--self-test parity`, `msi` and `wbuf`, and change this paragraph.

## Scripts and tools

| File | What is Mac-specific | What a port needs |
| --- | --- | --- |
| `live.sh` | Runs `/opt/homebrew/bin/python3.12` for `tools/make_disk.py` and `tools/sync_packs.py` when it is there, else `python3` from the `PATH`; uses `lsof` to see whether port 8020 is taken. | `python3` from the `PATH`; `ss -ltn` or `fuser` on Linux. On Windows `win/live.ps1` stands in for it (it makes no disk and syncs no packs). |
| `live.command` | A Finder double-click file. Uses `lsof -t` to stop a view already on 8020 and `open URL` to open the browser. It exists because macOS runs processes started from background tools in a lower priority band (the live view ran at half speed); started from Terminal it gets the fast cores. | Not needed elsewhere. `xdg-open` on Linux, `start` on Windows. |
| `iter.sh`, `tools/ctx.sh` | `/opt/homebrew/bin/python3.12`. `ctx.sh` also calls open-field's `tools/bfin_sweep.py` from the layout below. | `python3` from the `PATH`. |
| `run.sh` | Plain `cp -R`, `sleep`, `kill`. | Portable. |
| `tools/live_server.py` | Copies the disk with `cp -c -R` (an APFS clone) and falls back to `shutil.copytree` when that fails. Uses `start_new_session`, `os.killpg` and `asyncio`'s `add_signal_handler`. | Portable on Linux as is. On Windows it takes another way for each (a plain copy, no process group, `signal.signal`) and keeps a spare emulator in place of the fork (`SpareEmulator`, "Windows, native" below). `--ldr FILE` and `--disk DIR` name the image and the disk when the layout below is not yours. |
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
