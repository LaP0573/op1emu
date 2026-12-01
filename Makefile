# open-field emulator of the OP-1 Field. `make` builds ./op1emu.
# Speed: -O3 for this Mac's core, link-time optimisation, and the profile of a boot (pgo/op1emu.profdata, made by
# `make pgo`: an instrumented build boots the unit's image for 1.5 G instructions). None of it changes what the
# emulator computes: the boot log, frames and shots of a run are byte for byte the same (research/emulator.md).
CC = clang
CFLAGS = -O3 -mcpu=apple-m1 -flto -g -w -I core -I src
SRC = src/emu.c src/devices.c src/hle.c src/rom.c src/hle_fs.c src/hle_dev.c src/hle_input.c src/live.c src/selftest.c src/usbmidi.c src/timing.c src/timing_cpu.c src/parity.c src/wbuf.c src/msi.c src/msi_sync.c core/bfin-sim.c
HDR = src/emu.h core/bfin-sim.h core/sim-main.h core/emu_bus.h src/timing_rom.h src/sec2.c src/sock.h
PROF = pgo/op1emu.profdata
PGOFLAGS = $(if $(wildcard $(PROF)),-fprofile-instr-use=$(PROF) -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled,)
# emulator-perf: the block engine (included by core/bfin-sim.c; core/bfin-fast-gen.c is made by tools/gen_fast.py)
HDR += core/bfin-fast.c core/bfin-fast-gen.c
# emulator-jit: the JIT (included by core/bfin-fast.c)
HDR += core/bfin-jit.c core/bfin-jit-a64.h
# the profile's run (make pgo): the disk, the image, what it runs, and a command to run it under (empty: as is)
DISK = disk
LDR = ../unit/install-folder/open-field-os.ldr
PGOARGS = --input input/play.txt --max 2000000000
PGORUN =

op1emu: $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(PGOFLAGS) -o $@ $(SRC)

# the profile: build an instrumented emulator, boot the image from a fresh copy of disk/ and play the tape (2 G
# instructions). The instrumented build cannot keep the block engine's guaranteed tail calls (TH_NO_MUSTTAIL,
# core/bfin-fast.c); only the profile it writes comes from it.
pgo: $(SRC) $(HDR)
	$(CC) -O2 -g -w -I core -I src -fprofile-instr-generate -DTH_NO_MUSTTAIL -o pgo/op1emu-gen $(SRC)
	rm -rf pgo/run && mkdir -p pgo/run && cp -c -R $(DISK)/ pgo/run/disk
	LLVM_PROFILE_FILE=pgo/run/op1emu.profraw $(PGORUN) ./pgo/op1emu-gen --syms syms.txt --disk pgo/run/disk --out pgo/run \
	  $(PGOARGS) $(LDR) > pgo/run/stdout.txt 2> pgo/run/stderr.txt
	xcrun llvm-profdata merge -o $(PROF) pgo/run/op1emu.profraw
	rm -rf pgo/run pgo/op1emu-gen pgo/op1emu-gen.dSYM
	rm -f op1emu && $(MAKE) op1emu

clean:
	rm -f op1emu
