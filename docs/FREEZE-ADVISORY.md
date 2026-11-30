# Advisory for pack authors: a hand-written DSP loop can freeze the OP-1 Field, and one CSYNC cures it

**2026-11-30.** For authors of open-field packs for the OP-1 Field, OS 1.7.3 (ADSP-BF707, silicon revision 1.1 by the chip's own id word). Found and tested on atticusmas's unit; nobody else has reproduced it yet.

## In short

- **Symptom.** The whole unit freezes. The screen stands, the audio output repeats its last buffer as a buzz, USB stays listed but answers nothing, and there is no crash text and no line in the log. Only a power cycle (or a hardware watchdog) ends it.
- **Trigger.** A hand-written assembly render loop on the audio thread that keeps its state in memory: it stores to and loads from the same few words of a work block on every frame, in the slots of multi-issue instructions. Under chords it froze within seconds to minutes. Most records end with the eMMC host's interrupt returning into the pack's code; the core stops within a millisecond.
- **Cure.** One `CSYNC` (or `SSYNC`) in the function that holds the loop, once a call. It changes no register and no memory, so the sound stays bit for bit, and its cost cannot be measured on the unit (under 30 cycles in a render of 16,500).
- **A `NOP` in the same place does not cure it.** So it is not layout and not timing.
- **The mechanism is not proven.** Read "What is not known" before you rely on any explanation.

## Who should check their pack

You are concerned if your pack has **hand-written assembly (a `.s` file or inline `asm`) that runs on the audio thread** and, inside a loop:

1. stores to memory on every turn, and
2. loads from the same words, or from words in the same 32 bytes, a few instructions before or after, and
3. does this in the load and store slots of multi-issue instructions (`a = b + c || [P5 + 4] = R0 || R1 = [I0++]`), and
4. returns with no `CSYNC` or `SSYNC` behind the loop.

The pack that froze does this about nine times a frame: the filter's state lives in a 140-byte block on the audio thread's stack, and each state word is loaded, worked on and stored back within a few instructions, 128 frames a call.

You are probably not concerned if:

- your pack is compiled C or C++ only. The same engine in compiled C, with the compiler's own hardware loops, ran 27 minutes clean in the same test and for days before. The compiler keeps state in registers through a loop and stores it once at the end. In our packs' compiled loops we count at most one or two slot stores a loop;
- your assembly is a stub: a jump, a call, a few loads and stores once a block with no loop;
- your loop only loads from memory and keeps its sums in registers or the accumulators (a FIR, a dot product).

Not on the audio thread: we have no record either way. Every freeze we recorded was on the audio thread.

## The cure

Put one `CSYNC` behind the loop, in the same function, before it returns.

```
    LSETUP (.Ltop, .Lend) LC0 = P1;
.Ltop:
    ...                 /* the frames */
.Lend:
    [P4++] = R4;
    [P5 + 56] = R7;     /* the state's last stores */
    CSYNC;              /* here */
    RETS = [SP++];
    (R7:4, P5:3) = [SP++];
    RTS;
```

- `CSYNC` and `SSYNC` both cure. `CSYNC` is the lighter one and enough.
- A sync **at an interrupt's entry or exit does not help** (tried in a test pack: a sync at every system interrupt's entry, and a sync behind every restore of the loop registers; both froze). It has to stand in the pack's own function.
- Masking interrupts over the loop does not help either: the freeze then came from a compiled loop next to it.
- Check the sound after the change the way you check any change. A sync touches no data, so every hash should stay the same; ours did.

## The evidence

All runs on one unit, the owner's usual set of 23 or 24 packs, TE's mother on the master, chords of one to four keys sent as USB MIDI notes, a hardware watchdog armed. "cedar" is our synth engine; cedar 10 is the version with the assembly loop and no sync. A round is about a minute of chords.

| Build | The one change against cedar 10 | Runs | Result |
| --- | --- | --- | --- |
| cedar 10 | none | 15 and more over two days, two bases (0.28, 0.31) | **froze every time but two**: 3 s to 14 min, most within 3 min. Two clean runs of 26 min each, back to back, never explained and not repeated |
| cedar 10Z | a `NOP` where 10Y has its `CSYNC`, the same layout | 1 | **froze** at about 1 min |
| cedar 10N | the loop's tail moved by 4 bytes | 1 | **froze** at 11 min |
| cedar 11 | no hardware loop, no circular buffer (a counted loop) | 2 | **froze** at 1.5 and 4.5 min |
| cedar 12m, 12d, 12s | one class of instruction written another way (no accumulator MAC; no saturating shift; no shift beside a store) | 1 each | **froze**, each within 2 to 5 min |
| cedar 13C | interrupts masked over the assembly loop | 1 | **froze** at 2.3 min, the last interrupt returning into a compiled loop of the same pack |
| cedar 10 + a sync at every system interrupt's entry (in a test pack) | | 1 | **froze** at 1.3 min |
| cedar 10 + loop counters rewritten and a `CSYNC` behind every restore of the loop registers (in a test pack) | | 1 | **froze** at 2.4 min |
| cedar 10S, 13S | an `SSYNC` behind the loop and the state's stores | 6 | **clean**: 17, 33, 33, 34 (13SB, with one more loop), 31, 31 min |
| cedar 10Y | a `CSYNC` in the same place | 1 | **clean**, 33 min |
| cedar 10T | an `SSYNC` at the start of each frame function, none behind | 1 | **clean**, 37 min |
| cedar pinC | a `CSYNC` as the last thing before `RTS`, behind the pops | 1 | **clean**, 20 min (stopped early) |
| cedar pinM2 | no sync: seven marks a render, each a store and a `FLUSH` of one line in main memory | 1 | **clean**, 33 min, 5.6 million renders |
| cedar 7 | no hand assembly at all (compiled C) | 1 | clean, 27 min, and days of playing before |
| cedar 10C, 10D, 10R, 10L | interrupts masked; a short delay; a longer mask; no hardware loop anywhere | 1 each | clean for 17 min each. Too short to count: 13C is 10C's machine code and froze |

With a sync behind the loop: more than 210 minutes clean over seven runs. Without one: a freeze in nearly every run, usually inside three minutes.

What the records of the freezes say (a watchdog pack of ours writes the last events to memory that lives through the reset):

- In seven records the last system interrupt is the eMMC host's (source 72). It returns into the pack's code on the audio thread, and no tick ever runs again: the core stops inside one millisecond. In three others the core went on a little, to the end of the render and into the next switch between tasks (up to 160,000 cycles), and stopped there.
- No exception, no handler under way, and no NMI is taken although the NMI's road was proven on the same unit.
- The eMMC interrupt is not rare: 95 to 165 a second, all the time, from the firmware's own file system work, with or without packs. It lands inside the render in almost every audio block; about one such hit in a thousand, or fewer, is the fatal one, and nothing in the records tells it from the others.
- The core's performance counters are ordinary to the last millisecond (cache line fills, buffer stalls, instructions). Nothing builds up.
- The DDR controller is not clogged at the end, and a system register read right behind the last eMMC handler still comes back.

## What is known and what is not

**Known (the unit's runs):** the loop without a sync freezes; a `CSYNC` or `SSYNC` in the pack's function cures; a `NOP` does not; a sync at interrupt level does not; no single class of instruction is needed (MAC, saturating shift, circular buffer and hardware loop were each taken out, and it still froze).

**Inferred, not proven:** the core's own memory pipeline stalls for good. ADI's programming reference says that the buffers between the core and the L1 cache (the store buffer, the fill and victim buffers) "can stall the L1 memory pipeline" when they cannot answer a request, and that a `CSYNC` empties the store buffer and settles speculative loads, which a `NOP` does not. A loop that stores and loads the same cache lines in neighbouring instructions, cut by an interrupt whose handler makes memory traffic of its own, is the place where such a state could arise. A stalled memory pipeline takes no exception, no tick and no NMI, which fits the records. The run with marks of store and `FLUSH` and no sync was clean, which also points at the memory side. Our weight on this reading is under one half.

**Not known:**

- why the eMMC interrupt and no other (others cut into the loop more often);
- whether a pack's assembly on another thread can freeze the same way;
- whether a compiled loop alone can ever do it (no record of one without the assembly in the same pack);
- whether another silicon revision or another unit behaves the same;
- why the sync may stand so far from the fatal interrupt (see the next section).

No entry of ADI's anomaly list for the BF70x (rev H) describes it. The nearest relative we found is an old, unsolved report against Linux on the classic Blackfin (BF537 and BF527, its bug 6014): a silent core stall at plain loads under heavy DMA, with no exception.

## Where the sync must stand

Every place tried between the end of the loop and the next render cures it. A `NOP` in the same bytes does not (10Z froze in about a minute).

| Place of the one sync | Result |
| --- | --- |
| Behind the loop, the exit's stores and the L register writes, before the pops (10S, 13S with SSYNC; 10Y with CSYNC) | clean, 210+ min |
| Directly behind the loop's last instruction, before the exit's stores (pinB, CSYNC) | clean, 31 min |
| The last thing before `RTS`, behind the pops (pinC, CSYNC) | clean, 20 + 33 min |
| At the start of the function, none behind (10T, SSYNC) | clean, 37 min (under chords the next voice's start sync follows the last voice's frames closely) |
| No sync at all: a store and a `FLUSH` seven times a render (pinM2) | clean twice, 33 + 31 min, about 11 million renders |
| A `NOP` where 10Y has its CSYNC (10Z) | **froze** in about 1 min |
| Nothing (cedar 10) | **froze** in seconds to minutes, every run |

**The simplest fix: one `CSYNC` as the last instruction before your render function returns.** It costs nothing measurable. A `FLUSH` alone also cured it, which says the cure is on the core's memory side (its store and fill buffers), not in the instruction pipeline.

## How to check your own pack

1. List your assembly: `.s` files and inline `asm` blocks. Leave out the generated tables, cards and pictures.
2. For each loop that runs on the audio thread, count the stores to memory a turn, and whether a load of the same word or its neighbours stands within a few instructions. One store of an output sample a turn is the mild form. State words loaded and stored every turn is the form that froze.
3. Search the function for `CSYNC` or `SSYNC`. None behind the loop: add one.
4. Compiled C needs no change by what we know. To see what the compiler made, disassemble your own pack's object and look for stores in the slots of multi-issue instructions inside loops.

## How to reproduce

It takes a unit, a pack with such a loop, and patience for up to half an hour a run.

1. **The load.** A synth sound of the engine under test, TE's mother as the master effect, and chords: one to four keys at once, full velocity, 80 to 600 ms apart, sent as USB MIDI notes for 30 minutes. Hands on the keys do it too. A freeze usually comes within three minutes; count a run as clean only after 30.
2. **A way back.** Without help the unit needs a power cycle. Our watchdog pack arms the chip's hardware watchdog, so a freeze ends in a reset after about four seconds, and it keeps the last interrupts and task switches in a part of main memory that lives through that reset, to print them at the next start. It is a development tool and not listed; ask if you want it.
3. **The control.** Run the same build with the sync, then the same with a `NOP` in its place, so that layout and timing are the same.
4. **Do not trust an emulator for this.** op1emu (and its parity build, which also runs the firmware's own eMMC driver) runs the same code for hours with no freeze. It is a unit-only hazard: see [GAPS.md](GAPS.md), section I.

Stop sending notes the moment the unit goes quiet: a start that receives MIDI notes froze once in our runs, for a reason not looked into.

## Credit and contact

The unit and every run: atticusmas. The test builds are one source with one change each, and each was held to the same output bit for bit in a simulator before it ran. Reports of a freeze like this on another unit, or of a pack with such a loop that never freezes, are both welcome: either would narrow the cause.
