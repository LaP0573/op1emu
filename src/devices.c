/* open-field emulator: peripheral models of the BF707 as the OP-1 Field's firmware uses them.
 * Each model says what it is built on: a register layout read from the firmware's own accesses (the
 * constants it loads, research/emulator.md), and, where the layout is a common one, the part it resembles.
 * Registers no model claims fall through to the generic store in emu.c, which logs the first access.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include "emu.h"

void mmr_add (u32 lo, u32 hi, u32 (*rd) (u32, int, int *), void (*wr) (u32, int, u32, int *), const char *name);

/* Two models of the system event controller, chosen at the start (sec_book):
   0, the default: the model below, the one the emulator has had since 2026-11-24, kept word for word, so a run with
      none of the new options is the earlier build's byte for byte. One source at a time; the registers it does not
      name (and the trigger unit, the watchdog, the reset unit, the id word) are plain stores.
   1, with --sec-book, --sec-nest or --msi: src/sec2.c, included at the end of this file: the SEC, the TRU, the
      watchdog, the reset unit and the id word written from ADI's hardware reference; sec_level is its level source. */
int sec_book;
extern int pa_sec_nest, pa_jitter;
void sec_raise (int sid); void sec_level (int sid, int on); void sec2_init (void); void sec_report (void);
/* ------------------------------------------------------------------ SEC: the system event controller at 0x20004000
 * The layout of ADI's SEC: GCTL +0, GSTAT +4, RAISE +8, END +0xc, the core interface CCTL0 +0x400 ..., and per
 * source n SCTL at +0x800 + 8n and SSTAT at +0x804 + 8n. The core sees one interrupt, IVG11, and reads the source's
 * number from CEC_SID (0x1fc02118); the firmware's IVG11 handler (0x11a09ef8) then writes the number into END. */
#define SEC_N 256
static struct { u32 gctl, cctl, sctl[SEC_N], pend[SEC_N], active; int busy; u64 raised[SEC_N]; } sec1;

static void sec1_deliver (void)
{
  if (sec1.busy) return;
  if (!(sec1.gctl & 1) || !(sec1.cctl & 1)) return;
  int best = -1, bestprio = 1 << 30;
  for (int n = 0; n < SEC_N; n++)
    if (sec1.pend[n] && (sec1.sctl[n] & 1)) {
      int prio = (sec1.sctl[n] >> 8) & 0xff;
      if (prio < bestprio) { best = n; bestprio = prio; }
    }
  if (best < 0) return;
  sec1.pend[best] = 0;
  sec1.busy = 1;
  sec1.active = best;
  cec.sid = best;
  cec_latch (cpu, IVG11);
}

static void sec1_raise (int sid)
{
  if (sid < 0 || sid >= SEC_N) return;
  sec1.raised[sid]++;
  sec1.pend[sid] = 1;
  sec1_deliver ();
}

static u32 sec1_rd (u32 addr, int size, int *handled)
{
  u32 off = addr - 0x20004000;
  if (off == 0x000) return sec1.gctl;
  if (off == 0x004) return sec1.busy ? 0x0 : 0;
  if (off == 0x400) return sec1.cctl;
  if (off == 0x404) return 0;
  if (off == 0x41c) return sec1.active;
  if (off >= 0x800 && off < 0x800 + 8 * SEC_N) {
    int n = (off - 0x800) >> 3;
    if (off & 4) return (sec1.pend[n] ? 1 << 8 : 0) | (sec1.busy && sec1.active == n ? 1 << 9 : 0);
    return sec1.sctl[n];
  }
  *handled = 0;
  return 0;
}

static void sec1_wr (u32 addr, int size, u32 v, int *handled)
{
  u32 off = addr - 0x20004000;
  if (off == 0x000) { sec1.gctl = v; sec1_deliver (); return; }
  if (off == 0x008) {
    static int nlog;
    if (nlog++ < 20) LOG ("sec: RAISE %u by the firmware at pc %08x\n", v & 0xff, PCREG);
    sec1_raise (v & 0xff);
    return;
  }
  if (off == 0x00c) {
    if (sec1.busy && (v & 0xff) == sec1.active) sec1.busy = 0;
    else if (sec1.busy) LOG ("sec: END %u while %u active\n", v, sec1.active);
    sec1.busy = 0;
    sec1_deliver ();
    return;
  }
  if (off == 0x400) { sec1.cctl = v; sec1_deliver (); return; }
  if (off >= 0x800 && off < 0x800 + 8 * SEC_N) {
    int n = (off - 0x800) >> 3;
    if (off & 4) { if (v & (1 << 8)) sec1.pend[n] = 0; return; }
    if ((v & 1) != (sec1.sctl[n] & 1)) LOG ("sec: source %d %s (sctl %08x) pc %08x\n", n, v & 1 ? "enabled" : "disabled", v, PCREG);
    sec1.sctl[n] = v;
    sec1_deliver ();
    return;
  }
  *handled = 0;
}
static void sec1_report (void)
{
  for (int n = 0; n < SEC_N; n++)
    if (sec1.raised[n] || (sec1.sctl[n] & 1))
      LOG ("sec: source %d sctl %08x raised %llu times, handler %08x arg %08x\n", n, sec1.sctl[n],
           (unsigned long long) sec1.raised[n], mem_read32 (0x11905d48 + 8 * mem_read8 (0x1190623c + n)),
           mem_read32 (0x11905d4c + 8 * mem_read8 (0x1190623c + n)));
  for (int n = 0; n < SEC_N; n++)
    if (sec1.sctl[n] & 1) {
      u32 arg = mem_read32 (0x11905d4c + 8 * mem_read8 (0x1190623c + n));
      if (arg) LOG ("sec: source %d's wrapper words: %08x %08x %08x %08x\n", n, mem_read32 (arg), mem_read32 (arg + 4),
                    mem_read32 (arg + 8), mem_read32 (arg + 12));
    }
}

/* ------------------------------------------------------------------ CGU0, the clock generation unit at 0x20002000
 * The firmware waits for bit 2 of +8 (PLL locked) after it writes the PLL (read from its own code: the function at
 * 0x8fcc8f0a reads +8 with a mask, the caller loops until it is set). The layout is ADI's CGU: CTL +0, PLLCTL +4,
 * STAT +8, DIV +0xc. The status says: PLL on and locked, clocks aligned. CTL and DIV start as te-boot is assumed
 * to leave them (VCO 800 MHz from a 25 MHz input: MSEL 32; CCLK = VCO/2, SYSCLK = VCO/4, SCLK0 = SYSCLK/2). */
static u32 cgu_regs[0x20];
static u32 cgu_rd (u32 addr, int size, int *handled)
{
  u32 off = (addr - 0x20002000) >> 2;
  if (off == 2) return 0x5;              /* PLLEN | PLOCK, CLKSALGN clear */
  return cgu_regs[off & 0x1f];
}
static void cgu_wr (u32 addr, int size, u32 v, int *handled)
{
  u32 off = (addr - 0x20002000) >> 2;
  if (off != 2) cgu_regs[off & 0x1f] = v;
  LOG ("cgu: write +%02x = %08x pc %08x\n", off * 4, v, PCREG);
}

/* ------------------------------------------------------------------ PINT2, a pin interrupt block at 0x20041200
 * Its SEC source is 22: the firmware's interrupt wrapper for 22 carries {2, 0x20041200, 0x20041204, 0x20041208}.
 * ADI's PINT layout: MSK_SET +0, MSK_CLR +4, REQ +8, ASSIGN +0xc, EDGE_SET +0x10, EDGE_CLR +0x14, INV_SET +0x18,
 * INV_CLR +0x1c, PINSTATE +0x20, LATCH +0x24 (write 1 to clear). REQ is LATCH & MSK.
 * The display's TE line: the firmware registers 0x8c0ddca4 for pin mask 0x80 (0x8c0de3ce), which hands the
 * display thread its next frame (0x8c0b1998 gives its semaphore). Here bit 7 is pulsed 60 times a second. */
static struct { u32 msk, latch, assign, edge, inv; int ev; u64 pulses; } pint2 = { .ev = -1 };
/* fidelity-sec: with --sec-nest the block's request is a level line for the SEC (source 22 is level sensitive) */
static void pint2_check (void) { if (pa_sec_nest) sec_level (22, (pint2.latch & pint2.msk) != 0); else if (pint2.latch & pint2.msk) sec_raise (22); }
static u32 pint_rd (u32 addr, int size, int *handled)
{
  switch (addr & 0xff) {
  case 0x00: case 0x04: return pint2.msk;
  case 0x08: return pint2.latch & pint2.msk;
  case 0x0c: return pint2.assign;
  case 0x10: case 0x14: return pint2.edge;
  case 0x18: case 0x1c: return pint2.inv;
  case 0x20: return 0;
  case 0x24: return pint2.latch;
  }
  *handled = 0; return 0;
}
static void pint_wr (u32 addr, int size, u32 v, int *handled)
{
  switch (addr & 0xff) {
  case 0x00: pint2.msk |= v; LOG ("pint2: mask %08x (set %08x) pc %08x\n", pint2.msk, v, PCREG); pint2_check (); return;
  case 0x04: pint2.msk &= ~v; if (pa_sec_nest) pint2_check (); return;                /* fidelity-sec */
  case 0x08: case 0x24: pint2.latch &= ~v; if (pa_sec_nest) pint2_check (); return;   /* fidelity-sec */
  case 0x0c: pint2.assign = v; return;
  case 0x10: pint2.edge |= v; return;
  case 0x14: pint2.edge &= ~v; return;
  case 0x18: pint2.inv |= v; return;
  case 0x1c: pint2.inv &= ~v; return;
  }
  *handled = 0;
}
/* live mode's frame skipping (src/live.c): when it answers 0 this pulse is left out, the display thread draws no frame
   for it, and the unit's time keeps up with the wall clock better. 0 (no gate): every pulse, as on the unit. */
int (*te_gate) (void) = 0;
/* the pulse's period: 60 a second; with --timing the unit's (src/timing.c, te_period_us) */
static u64 te_period (void)
{
  extern int tm_dev;
  u64 tm_te_period (void);
  return tm_dev ? tm_te_period () : CCLK_HZ / 60;
}
static void te_pulse (void *arg)
{
  if (!te_gate || te_gate ()) {
    pint2.pulses++;
    pint2.latch |= 0x80;
    pint2_check ();
  }
  { u64 pa_jit_te (u64); event_at (emu_time + (pa_jitter ? pa_jit_te (te_period ()) : te_period ()), te_pulse, 0); }
}

/* ------------------------------------------------------------------ CRC0/CRC1 in fill mode, with their DMA
 * ADI's CRC block can fill memory with a value through a DMA channel: the firmware clears a frame this way
 * (0x8c0e4110 (frame, wait), called at the start of a full redraw, 0x11a0a0cc): CRC0 at 0x200b0000 gets a count
 * (+4, 480 x 224 / 2 words), its fill value (+0x18, 0) and CTL 0x20 then bit 0 (go); its DMA at 0x200a1000 writes
 * the frame (ADI DMA layout: ADDRSTART +4, CFG +8 (0x04200427: on, to memory, 2D, 16-byte bursts), XCNT +0xc 28,
 * XMOD +0x10 16, YCNT +0x14 480, YMOD +0x18 80: 448 bytes of each 512-byte column) and the caller waits for its
 * STAT (+0x30) to show it idle. The display driver (boe_239.cpp) uses CRC1 at 0x200b1000 with the DMA at 0x200a3000
 * the same way towards the display's bus at 0x70000000 (not memory here: skipped).
 * The emulator does the fill at once when CTL's bit 0 is set and reads the DMA as idle. */
static u32 crc_regs[2][0x20], fdma_regs[2][0x10];
static u64 fills[2];
static u64 fill_end[2];           /* emulator-gaps (--timing with --tp fit=2): until when the fill's DMA says it runs */
u64 tm_fill_cycles (u32 n);
static const u32 crc_base[2] = { 0x200b0000, 0x200b1000 }, fdma_base[2] = { 0x200a1000, 0x200a3000 };
static void crc_fill (int k)
{
  u32 *d = fdma_regs[k];
  u32 addr = d[1], cfg = d[2], xcnt = d[3], ycnt = d[5];
  int32_t xmod = d[4], ymod = d[6];
  u32 fill = crc_regs[k][0x18 >> 2], msize = 1u << ((cfg >> 8) & 7);
  if (!(cfg & 1) || !(cfg & 2)) { LOG ("crc%d: fill with its DMA off (cfg %08x)\n", k, cfg); return; }
  if (!mem_ptr (addr)) { fills[k]++; return; }
  int twod = (cfg >> 26) & 1;
  if (!twod) ycnt = 1;
  fill_end[k] = emu_time + tm_fill_cycles (ycnt * xcnt * msize);
  for (u32 y = 0; y < ycnt; y++)
    for (u32 x = 0; x < xcnt; x++) {
      for (u32 i = 0; i < msize; i += 4) if (mem_ptr (addr + i)) mem_write32 (addr + i, fill);
      { extern int pa_cache; void tm_dma (u32, u32, int, const char *); if (pa_cache && mem_ptr (addr)) tm_dma (addr, msize, 1, k ? "CRC1's fill DMA" : "CRC0's fill DMA (the frame clear)"); }
      addr += (x + 1 < xcnt || !twod) ? xmod : ymod;
    }
  if (fills[k]++ < 3) LOG ("crc%d: filled from %08x, %u x %u x %u bytes with %08x\n", k, d[1], ycnt, xcnt, msize, fill);
}
static u32 crc_rd (u32 addr, int size, int *handled)
{
  int k = addr >= 0x200b1000;
  u32 off = (addr - crc_base[k]) >> 2;
  if (off == 0) return crc_regs[k][0] & ~1u;     /* done at once */
  return crc_regs[k][off & 0x1f];
}
static void crc_wr (u32 addr, int size, u32 v, int *handled)
{
  int k = addr >= 0x200b1000;
  u32 off = (addr - crc_base[k]) >> 2;
  crc_regs[k][off & 0x1f] = v;
  if (off == 0 && (v & 1) && ((v >> 4) & 0xf) == 2) crc_fill (k);
}
static u32 fdma_rd (u32 addr, int size, int *handled)
{
  int k = addr >= 0x200a3000;
  u32 off = (addr - fdma_base[k]) >> 2;
  if (off == 0x30 >> 2) return emu_time < fill_end[k] ? 0x200 : 0;   /* STAT: idle (with the second fit of --timing: running while the fill would be) */
  return fdma_regs[k][off & 0xf];
}
static void fdma_wr (u32 addr, int size, u32 v, int *handled)
{
  int k = addr >= 0x200a3000;
  fdma_regs[k][((addr - fdma_base[k]) >> 2) & 0xf] = v;
}

/* ------------------------------------------------------------------ SPORT0 and its two DMA channels: the codec's audio
 * The audio driver (0x8d4e5e3c..0x8d4e606a) sets SPORT0's half A (0x2004e000: CTL +0, DIV +4, MCTL +8, CS0 +0xc)
 * to receive and half B (0x2004e080) to send, each through a DMA channel in ADI's layout (CFG +8, XCNT +0xc, XMOD
 * +0x10, YCNT +0x14, YMOD +0x18, the first descriptor +0, STAT +0x30): receive 0x2007e000 (384 words a block), send
 * 0x2007f000 (2D, 64 rows: 64 frames a block), both on descriptor lists in L1 scratch. Its start (0x8d4e5f5c)
 * enables both DMAs, then both halves.
 * The send DMA's interrupt handler (0x8d4e6078) reads the send DMA's STAT, clears bit 0 (done) by writing 1, notes
 * the time, and gives the audio thread's semaphore; it logs a late block when two come more than 2176 us apart:
 * 1.5 blocks of 64 frames at 44.1 kHz (1451 us). So a block is 64 frames at 44,100 Hz.
 * The model: while the send DMA and half B are on, every 64/44100 s of the unit's time the send DMA "finishes" a
 * block: STAT bit 0 set, SEC source raised (35 by default, --sport-sid N; the source the firmware enables right
 * after it sets the DMAs up). What the DMA would move is not moved (the receive buffer keeps what it has: silence,
 * unless --line-in feeds a WAV into it, below);
 * the block of output is handed to sport_out (live mode's sound), read from the send descriptor's buffer.
 * --no-sport leaves SPORT0 silent, as before (the audio thread never runs). */
int emu_sport = 1, emu_sport_sid = 35;
static u32 sport_regs[2][0x20], sdma_regs[2][0x20];
static int sport_ev = -1;
static u64 sport_t0, sport_n, sport_blocks;
static const u32 sport_base[2] = { 0x2004e000, 0x2004e080 }, sdma_base[2] = { 0x2007e000, 0x2007f000 };
void (*sport_out) (u32 cfg, u32 desc) = 0;
/* --audio-raw FILE: every block the send DMA moves, as it moves it: YCNT frames of XCNT elements of MSIZE bytes (the 2D
   pattern of its registers: CFG 0x04a14325 is MSIZE 8 bytes, XCNT 4 with XMOD 512, YCNT 64 with YMOD -1528, so a
   frame is 8 words, the 8 slots of SPORT0 B's TDM frame (its CS0 0xff), from 4 planes of 512 bytes), from the descriptor
   it is on; the descriptors are {next, start} (NDSIZE 1: two words; the send list is one descriptor that points
   to itself, so the DMA plays the same 2048 bytes over and over and the audio thread refills them each block) */
FILE *sport_raw;
static void sport_dump (void)
{
  u32 d = sdma_regs[1][0x24 >> 2], start = mem_read32 (d + 4);
  u32 xcnt = sdma_regs[1][3], ycnt = sdma_regs[1][5];
  int32_t xmod = sdma_regs[1][4], ymod = sdma_regs[1][6];
  u32 a = start;
  for (u32 y = 0; y < ycnt; y++)
    for (u32 x = 0; x < xcnt; x++) {
      u32 msize = 1u << ((sdma_regs[1][2] >> 8) & 7);
      for (u32 i = 0; i < msize; i += 4) { u32 w = mem_read32 (a + i); fwrite (&w, 4, 1, sport_raw); }
      a += x + 1 < xcnt ? xmod : ymod;
    }
}
/* the block the send DMA just moved, slots 0 and 1 (the codec's left and right: a synth note there has the note's
   pitch), as 16-bit stereo; answers the frames written (64), 0 when the DMA's form is not the one above */
int sport_block_lr (int16_t *out)
{
  u32 d = sdma_regs[1][0x24 >> 2], start = mem_read32 (d + 4);
  u32 xcnt = sdma_regs[1][3], ycnt = sdma_regs[1][5], msize = 1u << ((sdma_regs[1][2] >> 8) & 7);
  int32_t ymod = sdma_regs[1][6], xmod = sdma_regs[1][4];
  if (xcnt < 1 || ycnt > 256 || msize < 8 || !mem_ptr (start)) return 0;
  u32 a = start;
  for (u32 y = 0; y < ycnt; y++) {
    for (int c = 0; c < 2; c++) {
      int32_t v = (int32_t) mem_read32 (a + 4 * c);       /* Q31 */
      out[2 * y + c] = (int16_t) (v >> 16);
    }
    a += (xcnt - 1) * xmod + ymod;                         /* the next row: element 0 of the next frame */
  }
  return (int) ycnt;
}
/* --line-in FILE.wav: a WAV fed into the receive side as the line input, looped (off by default: without it the
 * receive buffers keep what they hold, silence).
 * What the firmware reads (research/knowledge/os/audio.md, "Loopback's four places" and "The line input in the
 * emulator"): SPORT0 A's receive DMA moves 384 words a block into two buffers on a two-descriptor list
 * (0x11b01d64 -> 0x119015a0, 0x11b01d6c -> 0x11901ba0); a frame is 6 slots of Q1.31: 0/1 the microphone, 2/3 line
 * in (left, right), 4/5 the FM radio; 64 frames a block at 44.1 kHz. TE's input fill (0x8d504fe0) takes slots 2
 * and 3 when the input screen's source is line in.
 * The model: at every block the send DMA finishes, the receive DMA "finishes" too: the next 64 frames of the file go
 * into slots 2 and 3 of the buffer of its current descriptor (the other slots are left as they are), its
 * previous-descriptor register (+0x28) becomes that descriptor and its current one (+0x24) the next of the list, as
 * a DMA that has just filled one buffer and started on the next. A mono file is the left only (slot 3 silent), as a
 * mono (TS) cable in the stereo line jack gives; a stereo file gives both. The file's own rate is resampled to
 * 44.1 kHz (linear) when it differs. --line-in-start MS: silence until MS of the unit's time, then the file from its
 * first frame (the block it starts in is logged, so an output can be lined up with the file). */
const char *emu_line_in_path;
u64 emu_line_in_start_ms;
static int32_t *li_l, *li_r;                              /* the file at 44.1 kHz, Q1.31; li_r 0 for a mono file */
static u32 li_frames, li_pos, li_started;
static u64 li_blocks;
static u32 li_rd16 (const u8 *p) { return p[0] | p[1] << 8; }
static u32 li_rd32 (const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32) p[3] << 24; }
static void line_in_load (void)
{
  FILE *f = fopen (emu_line_in_path, "rb");
  if (!f) { fprintf (stderr, "--line-in: cannot open %s\n", emu_line_in_path); exit (2); }
  fseek (f, 0, SEEK_END); long n = ftell (f); fseek (f, 0, SEEK_SET);
  u8 *b = malloc (n > 0 ? n : 1);
  if (!b || fread (b, 1, n, f) != (size_t) n) { fprintf (stderr, "--line-in: cannot read %s\n", emu_line_in_path); exit (2); }
  fclose (f);
  if (n < 12 || memcmp (b, "RIFF", 4) || memcmp (b + 8, "WAVE", 4)) { fprintf (stderr, "--line-in: %s is not a WAV\n", emu_line_in_path); exit (2); }
  u32 fmt = 0, ch = 0, rate = 0, bits = 0, dlen = 0; const u8 *data = 0;
  for (long p = 12; p + 8 <= n; ) {
    u32 len = li_rd32 (b + p + 4);
    if (!memcmp (b + p, "fmt ", 4) && len >= 16) {
      fmt = li_rd16 (b + p + 8); ch = li_rd16 (b + p + 10); rate = li_rd32 (b + p + 12); bits = li_rd16 (b + p + 22);
      if (fmt == 0xfffe && len >= 26) fmt = li_rd16 (b + p + 32);          /* WAVE_FORMAT_EXTENSIBLE: the subformat */
    } else if (!memcmp (b + p, "data", 4)) { data = b + p + 8; dlen = len; if (p + 8 + (long) dlen > n) dlen = n - p - 8; }
    p += 8 + len + (len & 1);
  }
  int ok = data && ch >= 1 && rate > 0 && ((fmt == 1 && (bits == 16 || bits == 24 || bits == 32)) || (fmt == 3 && bits == 32));
  if (!ok) { fprintf (stderr, "--line-in: %s: only PCM 16/24/32-bit or float 32-bit WAVs are taken (format %u, %u bits, %u channels)\n", emu_line_in_path, fmt, bits, ch); exit (2); }
  u32 bps = bits / 8, nin = dlen / (bps * ch);
  if (nin == 0) { fprintf (stderr, "--line-in: %s holds no frames\n", emu_line_in_path); exit (2); }
  int stereo = ch >= 2;
  /* one channel's frame i as Q1.31 */
  #define LI_SAMPLE(i, c) ({ const u8 *s = data + ((u64) (i) * ch + (c)) * bps; int64_t v; \
    if (fmt == 3) { float x; memcpy (&x, s, 4); double d = x * 2147483648.0; v = d > 2147483647.0 ? 2147483647 : d < -2147483648.0 ? -2147483648LL : (int64_t) d; } \
    else if (bits == 16) v = (int64_t) (int16_t) li_rd16 (s) << 16; \
    else if (bits == 24) v = (int64_t) ((int32_t) (s[0] << 8 | s[1] << 16 | (u32) s[2] << 24)); \
    else v = (int32_t) li_rd32 (s); (int32_t) v; })
  u64 nout = rate == 44100 ? nin : (u64) nin * 44100 / rate;
  if (nout == 0) nout = 1;
  li_frames = (u32) nout;
  li_l = malloc (nout * 4); li_r = stereo ? malloc (nout * 4) : 0;
  for (u64 i = 0; i < nout; i++) {
    if (rate == 44100) {
      li_l[i] = LI_SAMPLE (i, 0);
      if (stereo) li_r[i] = LI_SAMPLE (i, 1);
    } else {                                                                /* linear, from the file's rate */
      double t = (double) i * rate / 44100.0; u64 i0 = (u64) t; double fr = t - i0; u64 i1 = i0 + 1 < nin ? i0 + 1 : i0;
      li_l[i] = (int32_t) ((1 - fr) * LI_SAMPLE (i0, 0) + fr * LI_SAMPLE (i1, 0));
      if (stereo) li_r[i] = (int32_t) ((1 - fr) * LI_SAMPLE (i0, 1) + fr * LI_SAMPLE (i1, 1));
    }
  }
  #undef LI_SAMPLE
  free (b);
  LOG ("line-in: %s: %u frames at %u Hz, %u channel(s), %s %u bits -> %u frames at 44100 Hz into receive slots 2%s, looped%s\n",
       emu_line_in_path, nin, rate, ch, fmt == 3 ? "float" : "PCM", bits, li_frames, stereo ? " and 3" : " (left; 3 silent: a mono cable)",
       emu_line_in_start_ms ? ", from the start time" : "");
}
/* the receive DMA's block: the next 64 frames of the file into the buffer of its current descriptor */
static void line_in_block (void)
{
  u32 d = sdma_regs[0][0x24 >> 2];
  if (!mem_ptr (d) || !mem_ptr (d + 4)) return;
  u32 buf = mem_read32 (d + 4);
  if (!mem_ptr (buf) || !mem_ptr (buf + 384 * 4 - 4)) return;
  int on = emu_time >= emu_line_in_start_ms * (CCLK_HZ / 1000);
  if (on && !li_started) {
    li_started = 1; li_pos = 0;
    LOG ("line-in: the file starts at receive block %llu (send block %llu), %.6f s, into %08x\n", (unsigned long long) li_blocks,
         (unsigned long long) sport_blocks, (double) emu_time / CCLK_HZ, buf);
  }
  for (u32 i = 0; i < 64; i++) {
    int32_t l = 0, r = 0;
    if (on) {
      l = li_l[li_pos]; r = li_r ? li_r[li_pos] : 0;
      if (++li_pos >= li_frames) li_pos = 0;
    }
    mem_write32 (buf + i * 24 + 8, (u32) l);                /* slot 2: line in, left */
    mem_write32 (buf + i * 24 + 12, (u32) r);               /* slot 3: line in, right */
  }
  li_blocks++;
  sdma_regs[0][0x28 >> 2] = d;                              /* the previous descriptor: the one just filled */
  u32 next = mem_read32 (d);
  if (mem_ptr (next)) sdma_regs[0][0x24 >> 2] = next;       /* the current: the next of the list */
  /* ADDRSTART (+4) is the start of the buffer the DMA fills now (a descriptor list loads it from each descriptor).
     The SPORT thread (0x8d4e61b0) reads it after every block and hands its handler the other buffer of the two,
     the one just filled: 0x11901ba0 when ADDRSTART is 0x119015a0, else 0x119015a0 */
  sdma_regs[0][0x04 >> 2] = sdma_regs[0][0x2c >> 2] = mem_ptr (next) ? mem_read32 (next + 4) : buf;
  sdma_regs[0][0x30 >> 2] |= 1;
}
static void sport_block (void *arg)
{
  sport_ev = -1;
  sport_n++;
  sport_blocks++;
  if (li_l) line_in_block ();
  sdma_regs[1][0x30 >> 2] |= 1;                           /* the send DMA: done */
  { extern int pa_l1par; void pa_l1_sport (u32 txd, u32 rxd); if (pa_l1par) pa_l1_sport (sdma_regs[1][0x24 >> 2], sdma_regs[0][0x24 >> 2] ? sdma_regs[0][0x24 >> 2] : sdma_regs[0][0]); }
  { extern int pa_cache; void pa_sport_dma (u32 txd, u32 rxd); if (pa_cache) pa_sport_dma (sdma_regs[1][0x24 >> 2], sdma_regs[0][0x24 >> 2] ? sdma_regs[0][0x24 >> 2] : sdma_regs[0][0]); }
  if (sport_raw) sport_dump ();
  if (sport_out) sport_out (sdma_regs[1][2], sdma_regs[1][0x24 >> 2]);
  /* on to the next descriptor of the list */
  { u32 d = sdma_regs[1][0x24 >> 2]; if (mem_ptr (d)) sdma_regs[1][0x24 >> 2] = mem_read32 (d); }
  sec_raise (emu_sport_sid);
  /* 64 frames at 44.1 kHz in core cycles, exact over time: 64 * 400 MHz / 44100 per block */
  { u64 pa_jit_sport (u64, u64); void pa_block (u64); pa_block (sport_blocks);
    u64 when = pa_jitter ? pa_jit_sport (sport_t0, sport_n + 1) : sport_t0 + (sport_n + 1) * (64ull * CCLK_HZ) / 44100;
    { extern u64 pa_late_at, pa_late_us; extern int pa_late_n;   /* --late-irq MS[,US[,N]]: SPORT0's block held back, N times */
      if (pa_late_n > 0 && emu_time >= pa_late_at && (pa_late_n == 1 || sport_blocks % 137 == 0)) { pa_late_n--; when += pa_late_us * (CCLK_HZ / 1000000); sport_t0 += pa_late_us * (CCLK_HZ / 1000000);
        LOG ("parity: SPORT0's next block held back by %llu us at %.3f s (--late-irq); the log verbosity word [0x11802ff4] is %u\n", (unsigned long long) pa_late_us, (double) emu_time / CCLK_HZ, mem_read32 (0x11802ff4)); } }
    if (when <= emu_time) when = emu_time + 1;
    sport_ev = event_at (when, sport_block, 0); }
}
static void sport_check (void)
{
  int on = emu_sport && (sport_regs[1][0] & 1) && (sdma_regs[1][2] & 1);
  if (on && sport_ev < 0) {
    sport_t0 = emu_time; sport_n = 0;
    sdma_regs[1][0x24 >> 2] = sdma_regs[1][0];          /* the current descriptor: the first */
    if (emu_line_in_path && !li_l) line_in_load ();
    if (li_l && mem_ptr (sdma_regs[0][0])) {              /* --line-in: the receive DMA starts on its first descriptor */
      sdma_regs[0][0x24 >> 2] = sdma_regs[0][0];
      sdma_regs[0][0x04 >> 2] = sdma_regs[0][0x2c >> 2] = mem_read32 (sdma_regs[0][0] + 4);
    }
    sport_ev = event_at (sport_t0 + (64ull * CCLK_HZ) / 44100, sport_block, 0);
    LOG ("sport: on at %.6f s (send cfg %08x, first descriptor %08x; receive cfg %08x, descriptor %08x), source %d\n",
         (double) emu_time / CCLK_HZ, sdma_regs[1][2], sdma_regs[1][0], sdma_regs[0][2], sdma_regs[0][0], emu_sport_sid);
    for (int k = 0; k < 2; k++) {
      u32 d = sdma_regs[k][0];
      for (int i = 0; i < 4 && mem_ptr (d); i++, d = mem_read32 (d))
        LOG ("sport: %s descriptor %08x: next %08x start %08x\n", k ? "send" : "receive", d, mem_read32 (d), mem_read32 (d + 4));
    }
  } else if (!on && sport_ev >= 0) {
    event_cancel (sport_ev); sport_ev = -1;
    LOG ("sport: off at %.6f s after %llu blocks\n", (double) emu_time / CCLK_HZ, (unsigned long long) sport_blocks);
  }
}
static u32 sport_rd (u32 addr, int size, int *handled)
{
  int k = addr >= 0x2004e080;
  return sport_regs[k][((addr - sport_base[k]) >> 2) & 0x1f];
}
static void sport_wr (u32 addr, int size, u32 v, int *handled)
{
  int k = addr >= 0x2004e080;
  sport_regs[k][((addr - sport_base[k]) >> 2) & 0x1f] = v;
  sport_check ();
}
static u32 sdma_rd (u32 addr, int size, int *handled)
{
  int k = addr >= 0x2007f000;
  return sdma_regs[k][((addr - sdma_base[k]) >> 2) & 0x1f];
}
static void sdma_wr (u32 addr, int size, u32 v, int *handled)
{
  int k = addr >= 0x2007f000;
  u32 off = ((addr - sdma_base[k]) >> 2) & 0x1f;
  if (off == (0x30 >> 2)) { sdma_regs[k][off] &= ~(v & 0x7); return; }   /* STAT: write 1 to clear */
  sdma_regs[k][off] = v;
  sport_check ();
}

/* ------------------------------------------------------------------ init and report */

/* The real-time clock: RTC0's clock word at 0x200d1280, the one register the firmware reads for the time (its ADI
 * driver, 0x8fcc9f16; rtc.cpp logs "RTC: dd/mm yyyy hh:mm:ss" when the seconds are 0). The word is packed: seconds in
 * bits 5:0, minutes 11:6, hours 16:12, days since 1970-01-01 from bit 17 (the driver's unpacking at 0x8fcc9e26, its
 * base date at 0x8491c270: 1970, 1, 1). The unit's RTC keeps local time (its log said "RTC: 24/11 2026 13:51:00" at
 * 13:51 on this Mac, and its struct tm at 0x08014440 read 13:52:02 at the capture).
 * --rtc host: the Mac's local time at every read (the live view, paced to the wall clock); --rtc now or --rtc
 * YYYY-MM-DDTHH:MM:SS: that time when the emulator starts, then the unit's own time goes by (repeatable); without
 * --rtc the word reads 0, 1970-01-01, as before, so batch runs stay byte for byte repeatable. A write sets the clock.
 * The day field has 15 bits: the firmware's clock ends in 2059.
 * The RTC's other registers stay in the MMR store. */
int emu_rtc_mode;                  /* 0 off, 1 from a start time, 2 the host's clock */
static long long rtc_base;         /* mode 1: local seconds since 1970 at the unit's time 0; mode 2: an offset */
static int rtc_set;                /* the firmware wrote the clock */
static long long rtc_host_local (void)
{
  time_t now = time (0);
  struct tm lt;
  localtime_r (&now, &lt);
  return (long long) timegm (&lt);
}
void emu_rtc_option (const char *arg)
{
  if (!strcmp (arg, "host")) { emu_rtc_mode = 2; rtc_base = 0; return; }
  emu_rtc_mode = 1;
  if (!strcmp (arg, "now")) { rtc_base = rtc_host_local (); return; }
  struct tm t = { 0 };
  if (sscanf (arg, "%d-%d-%dT%d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) >= 3) {
    t.tm_year -= 1900; t.tm_mon -= 1;
    rtc_base = (long long) timegm (&t);
  }
}
static long long rtc_now (void)
{
  long long unit = (long long) (emu_time / CCLK_HZ);
  if (emu_rtc_mode == 2 && !rtc_set) return rtc_host_local () + rtc_base;
  return rtc_base + unit;
}
static u32 rtc_rd (u32 addr, int size, int *handled)
{
  if (!emu_rtc_mode) { *handled = 0; return 0; }
  long long t = rtc_now ();
  if (t < 0) t = 0;
  long long days = t / 86400, sec = t % 86400;
  /* the firmware's own reading of the day count skips 2000-12-30 and -31 (day 11321 reads as 2001-01-01, every later
     day two days on: measured in the emulator, the ROM's code and rom.c alike); its setting does the same the other
     way, so the unit's word for a date after 2000 is two days less than a plain count, and the unit shows the right
     date. The same here */
  if (days >= 11323) days -= 2;
  else if (days >= 11321) days = 11321;
  return (u32) (days << 17) | (u32) (sec / 3600) << 12 | (u32) (sec / 60 % 60) << 6 | (u32) (sec % 60);
}
static void rtc_wr (u32 addr, int size, u32 v, int *handled)
{
  if (!emu_rtc_mode) { *handled = 0; return; }
  long long d = v >> 17;
  if (d >= 11321) d += 2;
  long long t = d * 86400 + ((v >> 12) & 0x1f) * 3600 + ((v >> 6) & 0x3f) * 60 + (v & 0x3f);
  rtc_base = t - (long long) (emu_time / CCLK_HZ);
  rtc_set = 1;
  LOG ("rtc: the firmware set the clock word to %08x\n", v);
}

void devices_init (void)
{
  mmr_add (0x200d1280, 0x200d1284, rtc_rd, rtc_wr, "RTC0 clock");
  if (sec_book) sec2_init (); else mmr_add (0x20004000, 0x20005000, sec1_rd, sec1_wr, "SEC");
  cgu_regs[0] = 32 << 8;
  cgu_regs[3] = 2 | (2 << 5) | (4 << 8) | (2 << 13) | (2 << 16);
  mmr_add (0x20002000, 0x20002080, cgu_rd, cgu_wr, "CGU0");
  mmr_add (0x20041200, 0x20041228, pint_rd, pint_wr, "PINT2");
  mmr_add (0x200b0000, 0x200b0080, crc_rd, crc_wr, "CRC0");
  mmr_add (0x200b1000, 0x200b1080, crc_rd, crc_wr, "CRC1");
  mmr_add (0x200a1000, 0x200a1040, fdma_rd, fdma_wr, "DMA of CRC0");
  mmr_add (0x200a3000, 0x200a3040, fdma_rd, fdma_wr, "DMA of CRC1");
  if (emu_sport) {
    mmr_add (0x2004e000, 0x2004e100, sport_rd, sport_wr, "SPORT0");
    mmr_add (0x2007e000, 0x2007e080, sdma_rd, sdma_wr, "DMA of SPORT0 A");
    mmr_add (0x2007f000, 0x2007f080, sdma_rd, sdma_wr, "DMA of SPORT0 B");
  }
  event_at (te_period (), te_pulse, 0);
}

void devices_report (void)
{
  LOG ("pint2: %llu display TE pulses, mask %08x\n", (unsigned long long) pint2.pulses, pint2.msk);
  LOG ("crc: %llu fills by CRC0, %llu by CRC1\n", (unsigned long long) fills[0], (unsigned long long) fills[1]);
  LOG ("sport: %llu blocks of 64 frames\n", (unsigned long long) sport_blocks);
  sec_report ();   /* fidelity-sec */
}

/* src/sec2.c under names of its own; the names the rest of the emulator calls choose the model */
#define sec_raise sec2_raise
#define sec_level sec2_level
#define sec_ack sec2_ack
#define sec_poll sec2_poll
#define sec_core_event sec2_core_event
#define sec_report sec2_report
#define wdg_kick_report wdg2_kick_report
#include "sec2.c"   /* fidelity-sec: one more file of this unit, so the Makefile stays as it is */
#undef sec_raise
#undef sec_level
#undef sec_ack
#undef sec_poll
#undef sec_core_event
#undef sec_report
#undef wdg_kick_report
void sec_raise (int sid) { if (sec_book) sec2_raise (sid); else sec1_raise (sid); }
void sec_level (int sid, int on) { if (sec_book) sec2_level (sid, on); else if (on) sec1_raise (sid); }
void sec_ack (void) { if (sec_book) sec2_ack (); }
void sec_poll (void) { if (sec_book) sec2_poll (); }
void sec_core_event (int sid) { if (sec_book) sec2_core_event (sid); }
void sec_report (void) { if (sec_book) sec2_report (); else sec1_report (); }
void wdg_kick_report (void) { if (sec_book) wdg2_kick_report (); }
