# Where op1emu is not a real OP-1 Field

op1emu runs the unit's own firmware image, but it is not the unit. This page lists every place we know where the emulator and a real OP-1 Field differ, and every hole we know of. It is meant for pack authors and for anyone porting or extending the emulator.

**Keep it current.** When you find a gap, or close one, change this page in the same pull request.

How sure we are, in the "Sure" column:

- **proven**: measured on a unit against the emulator, or a fault the emulator was shown to have.
- **seen**: observed in runs, not settled on a unit.
- **inferred**: from reading the firmware, ADI's books or the emulator's code.
- **guess**: a value or rule the emulator uses without a source.

"Where" points into this repository (`research/emulator.md` is the write-up, `research/knowledge/os/` the OS atlas) unless it says "open-field". "open-field" means the owner's open-field work folder, whose reports are not in this repository.

## What to trust, and what to check on a unit

**You can trust the emulator for:**

- **What an instruction computes.** The core is checked form by form (`--self-test mult`, `slots`, `fast`, `jit`). The firmware's own DSP self-test passes. A pack's DSP arithmetic has been held to its Mac build bit for bit.
- **What the firmware draws.** Screenshots come from the frame the firmware hands to the display, drawn by TE's own renderer.
- **What the firmware logs and writes.** Log lines, and the files and formats a pack or TE writes, are the firmware's own.
- **Whether packs load.** The loader places and joins packs as on the unit; its byte counts and checksums match the unit's logs.
- **The order of events inside one thread**, and anything that is the same every run (runs are deterministic).

**Check on a unit before you rely on it:**

- **Costs and timing of any kind.** By default the emulator counts about one cycle an instruction and has no memory latency. `--timing unit` is a fitted model: good for comparing two builds, not for the unit's own numbers.
- **Races** between threads, keys, the disk and interrupts.
- **Anything that must live through a reset or a freeze**, and anything about the caches (FLUSH, write-back).
- **Any read or write of a hardware register**, and any read of L1 instruction memory as data.
- **Storage under load:** the disk lock, yaffs's background work, and write latency.
- **Inputs and outputs other than the line in and the digital audio out**, and USB other than MIDI.
- **Hangs and freezes.** The unit's freezes of 2026-11-28 to 11-30 never happened in any emulator build. If your pack has hand-written DSP loops, read [FREEZE-ADVISORY.md](FREEZE-ADVISORY.md).

### The five gaps a pack author should know first

1. **No data cache in a normal run.** Every write lands in memory at once. On the unit a write to main memory stays in the L1 data cache until its line is evicted, and a reset loses it. Anything meant to survive a reset needs a `FLUSH` after the write. The emulator never shows this ([A1](#a-cpu-core-caches-and-memory)).
2. **The disk is instant and nobody else uses it.** yaffs calls are answered from a host folder when they are called. There is no disk lock held by TE's main loop, no background garbage collection and no write latency. A rule that waits for "a quiet disk" passes in the emulator and can wait minutes on the unit ([C1](#c-storage-yaffs-and-the-emmc)).
3. **Cycle counts are too cheap by default, and only roughly right with `--timing unit`.** Plain runs count 1.7 to 7 times fewer cycles than the unit. Under `--timing unit` most firmware targets are within 10 percent, but some packs read 0.15 to 1.7 times the unit ([A2, A3](#a-cpu-core-caches-and-memory)).
4. **Hardware access the unit forbids is allowed here.** A data read of L1 code faults on the unit and works in the emulator. Register reads that froze a unit read harmlessly here. Interrupts never nest, and most sources are never raised ([A6, A7, B1, B2](#b-interrupts-the-event-controller-the-watchdog)).
5. **Keys arrive from the main loop, not from the keyboard controller.** A key goes in at the main loop's 8 ms turn, so a race between a key and main-loop work cannot happen. A press of an encoder never becomes a click ([G1, G3](#g-keys-knobs-and-input)).

## A. CPU core, caches and memory

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| A1 | **No data or instruction cache** in a normal run. Writes reach memory at once; FLUSH and FLUSHINV cost nothing and change nothing. `--timing unit` models the caches' tags (for cost) but holds no data, so it cannot show a write lost or a stale read either. | Breadcrumbs and stop records survive in the emulator and are lost on the unit (watchdog 5: most were lost at the reset until `FLUSH` was added). DMA against cached memory is never incoherent here. | proven | `research/emulator.md` "Timing"; open-field `research/knowledge/lessons.md` (watchdog 5); `os/memory-map.md` | None. A data-holding cache model would be needed. |
| A2 | **Cycle counts without `--timing`**: GDB's counts, about one cycle an instruction (5 for a jump, 9 for a wrong guess), no cache misses, no DDR latency, and the boot ROM functions free. | Every cost line reads low: the same work counts 1.7 to 7 times fewer cycles than on the unit. A frame or audio budget that fits here may not fit on the unit. | proven | `research/emulator.md` "The boot log against the unit's", "Timing" | `--timing unit` exists (off by default). |
| A3 | **`--timing unit` is a fitted model.** Branch predictor, pointer-register latencies, L1 caches (16 KiB 4-way code, 16 KiB 2-way data, 32-byte lines), DDR latency fitted to the unit. 13 of 21 firmware targets within ±10 percent of the unit, 20 within ±20. Known outliers: deck's frame 1.4 to 1.6 times high, markers' frame 0.15 times, 8 tracks' chunk read 1.5 times, train's synth section 1.6 times; hasis's lanes about 1.7 times higher than its own unit measure. | Use it to compare two builds or to find cache conflicts (it does find them). Do not quote its numbers as the unit's. | seen | `research/emulator.md` "Calibration: the unit against the emulator"; open-field `research/reports/2026-11-30/lanes-vs-deck.md` | None scheduled. |
| A4 | **`--timing unit` changes the run.** It is off by default, turns the JIT off, runs 2 to 3 times slower, and the boot reaches its first frame at about 8.8 s of unit time instead of about 2.9 s. | An input script written for a plain run loses keys sent before about 11 s. Outputs of timing and plain runs never compare byte for byte. | proven | `research/emulator.md` "Timing"; open-field `lessons.md` (beignet-fast) | None: by design. |
| A5 | **The write buffers, store ordering, SSYNC and CSYNC** are not modelled. A sync costs only its cycle count. A parity build (open-field `emulator-parity/`, not in op1emu) has `--wbuf`, which counts stores pending at each sync and interrupt, but its depths are guesses (read/write buffer 8, fill/victim 2, 4 posted register writes, an 8-cycle acknowledgement). | Code that depends on a store reaching a device or main memory before something else cannot be checked here. | inferred | open-field `research/reports/2026-11-30/emulator-fidelity.md` §2 and `emulator-fidelity/wbuf-notes.md`; `os/memory-map.md` (last section) | `--wbuf` stays a parity tool until the depths are measured (the core's performance monitor on a unit) or found in ADI's documents. |
| A6 | **The core's performance monitor**, the DDR controller (DMC0), the system crossbar (SCB0) and the reset unit (RCU0) read 0 or keep what was written. Any register without a model is a plain store: it reads 0 at first, then what was written. | A pack that reads them sees zeros. What an unmapped address, or a refused crossbar read, does on the chip (exception, hardware error, nothing) is unknown. On the unit, reading registers has frozen it (zcap's register snapshot); the emulator showed nothing. Read only registers seen working on a unit. | proven (the zeros); the unit's side unknown | open-field `research/reports/2026-11-30/watchdog-22.md` "The emulator cannot model"; `os/cpu.md` (zcap row) | RCU0 MSG and STAT are modelled in the parity build only. |
| A7 | **A data read of L1 instruction memory** (`0x11a0xxxx`) works here. On the unit it faults. | watchdog 7 read L1 code to check a sum and stopped the unit's start at the boot screen. Check every data address against the unit's memory map, not the emulator's. | proven | open-field `lessons.md` (watchdog 7); `os/memory-map.md` | None yet. A check that stops on such a read would be small. |
| A8 | **ADI's silicon anomalies are not checked**: 19000058 (a system register read that can hang the core), 19000010 (STI then CLI), 19000047 (branch predictor and changed code). The parity build's `--hazards` checks them; op1emu does not. | Hand-written assembly that reads system registers without ADI's padding, or changes code that has run, is not flagged. | inferred | open-field `research/reports/2026-11-28/emulator-parity.md` (inventory items 5 to 9) | Parity tool; not planned for op1emu yet. |
| A9 | **L1 parity is not modelled.** TE switches L1 parity checking on; a parity error raises an NMI and ends in a silent stop. **Uninitialised memory reads 0** here, not what the chip holds. The parity build has `--l1-parity` and `--ram-garbage`. | A read of memory never written gives 0 here and anything on the unit. | inferred | `os/cpu.md` (2026-11-28 section); open-field `emulator-parity.md` items 1, 10 | Parity tool. |
| A10 | **Core rules not proven on a unit**: an `LSETUP` with a P-register count and its zero-trip bits (read as a loop of no trips when the count is 0); a slot's half-register load beside another write of the same register; circular addressing outside ADI's stated conditions (GDB's formula). `CMUL` is refused by the decoder. In a multi-issue instruction that faults, slot 0's flags and accumulators are written at once (the hardware may discard them). | Ordinary compiled code is fine: the firmware runs. Unusual hand-written forms may behave differently on the unit. GDB's own simulator differs from both in places (it writes slot 0's result before the other slots run). | inferred | `research/emulator.md` "The core: GDB's bfin-sim.c", "The tombola's assert"; `os/cpu.md` | None: each was settled by the firmware's own behaviour. |
| A11 | **Not in any timing model**: DMA's share of DDR bandwidth, L1 bank conflicts, the cost of an interrupt's entry (a guess, 6 cycles), the DDR controller's command buffers and refresh. | Costs under heavy DMA (tapes, display) read low. | inferred | `research/emulator.md` "Timing", "Not done" | None. |

## B. Interrupts, the event controller, the watchdog

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| B1 | **System interrupts never nest.** op1emu serves one system source at a time. The unit nests them: watchdog 15 counted up to 3 handlers at once and 3,694 cut-ins in 2,418 s, 1,314 of them by the eMMC's interrupt. | A handler is never interrupted by another system source here. Code in an interrupt (a card's input function on the audio thread, for example) meets less here than on the unit. | proven | open-field `research/reports/2026-11-30/emulator-fidelity.md` §3; `os/cpu.md` | `--sec-nest` in the parity build; proposed as the default after a soak. |
| B2 | **Most interrupt sources are never raised.** op1emu raises the core timer, the display's TE pulse (source 22), SPORT0's send DMA (35), and USB (77) only with the USB MIDI link. Never: the eMMC (72), the UARTs (49, 52), the timers, the codec, TWI, USB with a host's traffic. | The unit spends about 25,000 to 30,000 cycles a second inside renders on interrupt work the emulator has no source for (cedar's render: 46,208 cycles at most on the unit, 21,303 under `--timing unit`). Cost headroom reads larger here. | proven | `research/emulator.md` "Interrupts"; `os/cpu.md` (unit logs of 2026-11-28 row) | The eMMC's source with `--msi` (parity build); the UARTs not planned. |
| B3 | **Interrupts come at fixed phases.** SPORT0's interrupt falls on the same 441 phases of the tick every run; nothing jitters. The parity build has `--irq-jitter`. | A race window under about 900 cycles can never be hit here. A clean emulator run does not rule a race out. | inferred | open-field `emulator-parity.md` item 3 | Parity tool. |
| B4 | **A late audio interrupt never happens.** The firmware logs a warning from the interrupt itself when an audio block is late (over 2,176 us); it never fires here unless forced (`--late-irq`, parity build). | Logging from interrupt context, and the code paths after an overload, go untested here. | seen | open-field `emulator-parity.md` "The audio interrupt logs from interrupt context" | Parity tool. |
| B5 | **The watchdog, the trigger unit, the NMI path, the fault side of the event controller and the reset unit** are not modelled in op1emu: the watchdog's registers read 0, a reset request stops the emulator, a double fault stops it with a message. A register-level model (76 self-test checks) is in the parity build (`src/sec2.c`). | A watchdog pack cannot be tested end to end here. Its expiry, NMI and reset run only in the parity build or on the unit. | proven | open-field `emulator-fidelity.md` §3 and `emulator-fidelity/sec-notes.md`; `os/cpu.md` (2026-11-30 section) | Candidate for op1emu after a soak. |
| B6 | **Register details that read wrong in op1emu**, fixed in the parity build: the event controller's reset bits (the firmware writes `0x10003` here, `0x10001` on the unit), SEQSTAT's start value, the chip's id word. | Small; a pack that reads them gets other values here. | proven | open-field `sec-notes.md` | With B5. |
| B7 | **Nothing survives a reset here.** A restart (`--restart N`) boots a new process on the same disk: all memory is laid anew. On the unit, what was written back to main memory does survive a watchdog reset (L1 marks read 0 after a reset on the unit too, so L1 does not seem to). | A pack that keeps a record in main memory across a reset can only be tested on the unit (or with the watchdog job's reset patch, not in op1emu). | seen | open-field `research/reports/2026-11-30/watchdog.md`, `night.md` (08:14); `os/memory-map.md` | None in op1emu. |

## C. Storage: yaffs and the eMMC

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| C1 | **yaffs is answered at its functions** (`src/hle_fs.c`) from a host folder. No call waits; no disk lock is ever held by anyone else; no background garbage collection; mount, sync and unmount do nothing. | A gate that waits for the disk to be quiet passed every emulator test and waited 9 to 146 s on the unit (deck 32 to 36). A frame function's disk call can wait seconds on the unit while TE loads samples (deck's 6 M-cycle font read took 60 to 309 M). Test with a task that holds the lock (open-field's `diskhog` test pack) and read the unit's own counters. | proven | `research/emulator.md` "Devices answered at a function"; open-field `lessons.md` (deck 32 to 36, frame time) | `--msi yaffs` (parity build) runs TE's own yaffs on an emulated card. Into op1emu after a soak: owner's call. |
| C2 | **The eMMC's own traffic is missing.** On the unit yaffs rewrites whole 512 KiB blocks behind small writes (the log's among them): 95 to 165 eMMC interrupts a second while playing. op1emu has none. | Interrupt load and disk contention read low. `--msi yaffs` reproduces about 95 a second once the card has settled. | seen | open-field `emulator-fidelity.md` §1 | With C1. |
| C3 | **The tapes' raw partitions** are answered at TE's block read and write functions, from a sparse file (`.emmc.img`). No eMMC host, no DMA, no interrupt. The clips' padding blocks are not filled. | Tape audio is right (checked against the owner's export), its timing is not. | proven | `research/emulator.md` "The eMMC's raw partitions"; `os/tape.md` | `--msi raw` in the parity build. |
| C4 | **Disk timing.** Without `--timing dev` or `unit` the disk takes no time. With it, every call costs a fitted time; the write's busy time is a guess (80 ns a byte and 300 us; the unit seems to need about 1.3 ms for a 4 KiB write). Mount: 1 ms here, 107 to 144 ms on the unit, 1.24 to 1.35 s after an unclean stop. | Work that writes files inside a frame looks cheaper here. | seen | `research/emulator.md` "Timing"; open-field `emulator-fidelity.md` "What does not match yet" | Fit the write time on a unit (open). |
| C5 | **The log is written at once.** The unit writes a start's log to storage some seconds late (0 bytes 11 s after a restart). | A tool that reads the new start's log through the door must retry until the "ready" line is there. | proven | open-field `lessons.md` | None. |
| C6 | **The disk content** comes from a copy of your own unit's disk (`tools/make_disk.py`). Without one, the factory content is invented (`tools/standin_content.py`): about 200 extra log lines, and the invented drum slots 1 and 2 are a silent kit. | Results on an invented disk are not your unit's. Make the disk from your own unit. | proven | `research/emulator.md` "What is invented and not the unit's" | None. |
| C7 | **The SPI flash and OTP.** The SPI flash read fails (the firmware logs "failed to read metadata from spi" and goes on); the OTP serial is invented (`EMULATOR0000000000`). | Calibration and metadata from the flash are absent. | proven | `research/emulator.md` "Devices answered at a function"; `os/rom.md` | None. |
| C8 | **`--msi` is not in op1emu.** The register-level eMMC host and card exist only in the parity build, behind flags, for batch runs. It does not work with the live view, the door's file writes from the host side or `--json-keys`, and files the firmware writes on the emulated card are not copied back to the host folder. The card's identity (CID, EXT_CSD) is invented. | Nothing yet for op1emu users. | proven | open-field `emulator-fidelity.md` "What remains" | Planned after a soak, on the owner's word. |

## D. Audio: SPORT and its timing

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| D1 | **The input is silence** unless `--line-in FILE.wav` (line in only, receive slots 2 and 3, fed by block, not by time). No microphone, no FM radio sound, no USB audio, no Bluetooth. | An input page or effect can be tested only with line in. A guitar QA must also feed a full-scale (clipped) input: a quiet recording hid a fixed-point overflow. | proven | `research/emulator.md` "What is not done or not proven", "The line input"; `os/audio.md` | None. |
| D2 | **The FM radio**: every tune is taken as complete at once, and it plays nothing. Under `--timing unit` the radio's restart takes about 25 times longer than on the unit. | A long frame call after the input key in a timing run may be the radio model, not your pack. | proven | `research/emulator.md`; open-field `lessons.md` (frame call at the ceiling) | None. |
| D3 | **The output is the digital stream** SPORT0 sends (slots 0/1 in the WAV). No DAC, headphone amplifier, speaker or class-D behaviour; the codec and class-D are register files. The volume knob is not modelled (on the unit it acts after the firmware). | Level and clipping are the firmware's; the analog path is not. | inferred | `research/emulator.md` "Sound: SPORT0", "Devices answered at a function" | None. |
| D4 | **The audio clock is exact**: a block every 64/44,100 s of the unit's time, never drifting against the CPU's tick (see B3 for phase). | Drift and late blocks never happen. | inferred | `research/emulator.md` "Sound: SPORT0" | `--irq-jitter` (parity build) for phase. |
| D5 | **Comparing sound between two builds.** A pack file of another size shifts the boot, so keys land 1 to 17 ms apart and the input lands at another sub-sample phase. Two builds compare sample for sample only when the line input is the only source and every key falls in a silence. | An A/B by ear or by sample needs that setup, or a capture build. | proven | `research/emulator.md` "An exact A/B of two pack sets" | None. |
| D6 | **The live view's sound** has gaps when the host falls below real time; it is not the unit's. | Judge sound from a batch run's WAV, not the browser. | proven | `research/emulator.md` "The live view" | None. |

## E. USB and MIDI

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| E1 | **USB MIDI is answered at TE's USB glue** (`src/usbmidi.c`, opt-in), raising source 77 as the unit's interrupt does. The USB controller's registers, enumeration and the host's own traffic are not modelled. | The door, zprobe and MIDI tools work end to end. Anything below TE's MIDI events (timing on the wire, a host that stalls, unplugging) is untested. | proven | `research/emulator.md` "USB MIDI"; `os/midi-usb.md` | None. |
| E2 | **Not modelled at all**: USB audio, USB disk mode and MTP, Bluetooth (the nordic chip and its UART), MIDI over Bluetooth. The keyboard controller's charger request (0x33) fails at once. | Nothing about these can be learned from the emulator. | proven | `os/midi-usb.md`, `os/devices.md` | None. |
| E3 | **A restart through the door** boots a new process on the same disk and replays the whole input script (`--restart 0` stops at the restart instead). | Scripts that span a restart behave differently from the unit. | proven | open-field `lessons.md` (the emulator's USB MIDI link) | None. |

## F. The display

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| F1 | **The TE pulse is exactly 60 Hz** in plain runs. The unit's is 58.6 Hz (17,067 us); `--timing dev` and `unit` use the unit's value. | Frame-counted timing drifts against the unit by about 2 percent in plain runs. | proven | `research/emulator.md` "Timing" | Done under `--timing`. |
| F2 | **The frame clear is instant**: the CRC0 fill with its DMA is done at once. On the unit it takes time while the CPU waits. | Frame costs read slightly low. | inferred | `research/emulator.md` "Peripherals, as register models" | None. |
| F3 | **The panel transfer never runs.** The emulator takes the frame the firmware hands to the display; the bus to the panel (`0x70000000`) is skipped. | A pack that stands in the panel's path counts 0 calls in a soak: its real context runs first on the unit. | proven | open-field `lessons.md` (panel transfer) | None. |
| F4 | **No panel model**: screenshots are the RGB565 frame, not the OLED's light (no gamma, brightness or colour of the real panel). | Judge colours against unit photos as well. | inferred | `research/emulator.md` "Screens" | None. |
| F5 | **The live view leaves frames out** when the host falls behind (60, 30, 20 or 15 a second). | Motion in the live view is the host's pace, not the unit's. | proven | `research/emulator.md` "Speed: before and after" | None. |

## G. Keys, knobs and input

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| G1 | **Keys enter from the main thread's loop** (its 8 ms turn), through the key thread's own post function, not from the keyboard controller's thread over its UART. | A key sent while main-loop work runs arrives after it: a race between a key and main-loop work cannot be made here. Say "cannot be shown", not "fine". | proven | `research/emulator.md` "Devices answered at a function"; open-field `lessons.md` | None (the UARTs are not modelled). |
| G2 | **The keyboard controller's record of held keys** never changes unless `--kb-handler` (on with the USB MIDI link). | Code that reads that record (the door's confirm page) sees no key without it. | proven | `research/emulator.md` "What is invented" | Done with `--kb-handler`. |
| G3 | **An encoder press never makes a click.** The firmware makes the click (keys 54 to 57) from the controller's state, which is not modelled: `press 61..64` in a script never becomes a tap. A turn while pressed is not sent. The volume knob is not modelled. | Send the click itself (`press 54..57`) to test a tap. A pack that takes the press must also expect the firmware's click on the unit. | proven | `research/emulator.md` "What is not done"; `os/contradictions.md`; `os/keys-input.md` | Open (contradictions.md). |
| G4 | **Scripted turns are not a hand's.** `turn K N` past ±31 wraps. TE's lists answer scripted turns unevenly (some ignore 1-step turns, some move one row whatever N is). | Read the run's shots and log after each turn before trusting a count. | proven | `os/keys-input.md`; open-field `lessons.md` | None. |
| G5 | **The keyboard controller's other requests** (0x05, 0x73, 0x4c at the start, 0x33 every main-loop turn) fail at once; the key map answer is a fixed reply after the unit's measured stall. Four sound keys' numbers rest on the original OP-1's scan order alone. | Small. | inferred | `research/emulator.md` "The keyboard controller's requests"; `os/keys-input.md` | None. |

## H. Boot and the boot ROM

| # | Gap | What it means for a pack author | Sure | Where | Fix planned |
| --- | --- | --- | --- | --- | --- |
| H1 | **The bootloader is not run.** The emulator starts at the OS's entry in an assumed state (as after a core reset); the clocks' start values are invented; the unit's 0.55 s before its first log line is not there. | Boot times differ; nothing before the OS's entry is tested. | inferred | `research/emulator.md` "The state at entry" | None. |
| H2 | **The boot ROM's library is C stand-ins** (`src/rom.c`) unless you run `--rom` with your own capture of the ROM. Some stand-ins are named GUESS (sqrtf, fmodf, floorf, atan2f, frexpf, some division signs, float to double). libm differs from the ROM by an ulp in a fraction of cases. Integer division by 0 does not give the ROM's leftovers. Two ROM functions are missing (one only yaffs on the card needs). | Arithmetic through libm can differ in the last bit. Run `--rom` when it matters. | proven | `research/emulator.md` "The boot ROM's library (HLE)"; `os/rom.md` | None. |
| H3 | **rom.c's libm comes from the host.** Results can differ in the last bit between hosts and OS versions (macOS 27.2 against 15.7 in `logf`, about 1 input in 10,000, and `cosf` for large inputs). Linux and Windows libms will differ more. | A bit-exact A/B must run both sides on one machine. | proven | `research/emulator.md` "Runs on a second Mac" | Proposed: one correctly rounded implementation compiled in (e.g. CORE-MATH, MIT). |
| H4 | **The clock** reads 1970 unless `--rtc` is given (on purpose, for repeatable runs). | Log files are named `log_1970-…`; tools that pick "the newest log" by name pick wrong. Use `--rtc host` or `--rtc now`. | proven | `research/emulator.md` "The real-time clock" | None: by design. |

## I. Never modelled, or not understood

- **The hand-written DSP loop freeze is NOT reproducible in the emulator: it is a unit-only hazard.** A hand-written assembly render loop on the audio thread that stores and loads its state in multi-issue slots, with no `CSYNC` behind it, froze a unit within minutes; one `CSYNC` before the render returns cures it. Read [FREEZE-ADVISORY.md](FREEZE-ADVISORY.md) if your pack has such a loop. A clean emulator run proves nothing here.
- **The unit's freezes.** cedar 10 (and TE's mother under train before it) froze real units under scripted chords. No emulator build has frozen: not op1emu, not the parity build with nesting, jitter, the write-buffer model and TE's own yaffs on an emulated card (640 s of the cedar 10 set). The cause is still open. A clean emulator run says nothing about a freeze. (open-field `research/reports/2026-11-30/night.md`, `emulator-fidelity.md`, `research/reports/2026-11-28/emulator-parity.md`.)
- **The firmware's three silent stops** (an NMI's or an unhandled event's end: interrupts off, the core idles, nothing logged) are never reached in a normal run. (`os/cpu.md`, 2026-11-28 section.)
- **The UARTs** and what comes over them: the keyboard controller's own messages and the nordic chip's greeting.
- **General-purpose timers, the charger and battery, power-off and sleep.**
- **I2C devices** beyond the codec and class-D: device `0x10` answers 13 at the driver's entry (on the unit it fails and the driver logs ten error lines), all others read 0.
- **Hardware errors** (IVG5): masked by the firmware anyway.
- **The cost of FLUSHes and of cache line write-backs** in plain runs (A1, A2).

## Counts

| Group | Gaps |
| --- | ---: |
| A. CPU core, caches and memory | 11 |
| B. Interrupts, the event controller, the watchdog | 7 |
| C. Storage | 8 |
| D. Audio | 6 |
| E. USB and MIDI | 3 |
| F. Display | 5 |
| G. Keys, knobs and input | 5 |
| H. Boot and the boot ROM | 4 |
| I. Never modelled, or not understood | 8 |
| **All** | **57** |
