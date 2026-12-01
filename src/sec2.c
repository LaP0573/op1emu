/* fidelity-sec (2026-11-30): the system event controller (SEC0), the trigger routing unit (TRU0), the watchdog timer
 * (WDOG0), the reset control unit (RCU0) and the chip's id word (TAPC0_IDCODE), written from ADI's ADSP-BF70x
 * Hardware Reference rev 1.0 (chapters 8, 9, 22, 35 and the list of register addresses) and the Blackfin+ Programming
 * Reference (chapter 4), and held against the register values read on the owner's unit that night
 * (research/reports/2026-11-30/emulator-fidelity/sec-notes.md has the table of every point, with the book's page).
 * It replaces the SEC of src/devices.c and "the watchdog job's copy" in src/emu.c.
 *
 * FROM THE BOOK: every register's address, reset value, bits and access kind; the flow issue -> acknowledge (a write of
 * SEC_CSID or of the core's CEC_SID) -> active -> SEC_END; the prioritizer (lowest PRIO value, then lowest source
 * number; the priority mask, the group mask, the priority levels); the fault interface (pending, FDLY, active, FSRDLY,
 * the trigger output at "pending" or "active", the system reset request, FEND, the next-pending bit); the trigger
 * unit's slave select registers, master trigger register and enable; the watchdog's three registers; the reset unit's
 * control and status bits.
 * FROM THE UNIT: SEC0_CCTL0 reads 0x10001 (the reset bits read 0); the fault's delay counts the 100 MHz system clock
 * (FDLY 100,000 = 1 ms); the expiry reaches the core as an NMI through trigger master 37 and slave 18; a level source
 * is not handed to the core a second time while its handler runs (the unit's count of system interrupts a second);
 * system interrupts nest on the unit (watchdog 15's count: the most handlers at once 3); the id word 0x2280a0cb.
 * GUESSES (the book is silent), each marked "guess" below: a level source's pending bit is set again at SEC_END when
 * its line is still high, and not while it is active; SEC_RAISE and SEC_END ignore the source's SEN bit; a write with
 * a reset bit and other bits does the reset first and then keeps the other bits; a source in several groups is masked
 * when any of them is; the watchdog's expiry line stays up until the count is loaded again or the timer is switched
 * off; CSTAT's NMI bit is set when an NMI reaches the SEC, let through or not; a fault source still pending after
 * SEC_FEND starts a new fault.
 * NOT MODELLED: the global lock (SPU), the fault pins and COP mode, SEC_CCTL's wait-for-idle (the bit is kept in
 * CSTAT and nothing waits), SSTAT's channel id, core target fields other than core 0.
 *
 * pa_sec_nest (--sec-nest): 1 = as the book: a pending source whose priority level is above the highest active one's
 * is issued while that one is active (IVG11 inside IVG11). 0 = the emulator's old way: nothing is issued while any
 * source is active. Everything else is the same in both.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "emu.h"

void mmr_add (u32 lo, u32 hi, u32 (*rd) (u32, int, int *), void (*wr) (u32, int, u32, int *), const char *name);
void emu_soft_reset (void);
void wdg_nmi (void);                         /* src/parity.c: SEQSTAT.SYSNMI and the core's NMI latched */
extern int pa_sec_nest, emu_restarted;
#define NOW_S ((double) emu_time / CCLK_HZ)
#define SCLK 4                               /* core clocks in one system clock (SCLK0, 100 MHz): proven by the unit's 1 ms */

/* ------------------------------------------------------------------ SEC0 at 0x20004000 */
#define SEC_N 256
#define S_IEN 1u
#define S_FEN 2u
#define S_SEN 4u
#define S_ES 8u
#define S_ERREN 0x10u
#define ST_ERR 2u
#define ST_PND 0x100u
#define ST_ACT 0x200u
#define F_PND 0x100u
#define F_ACT 0x200u
#define F_NPND 0x400u
static struct {
  u32 gctl, gstat, raise, end, fctl, fstat, fsid, fend, fdly, fsrdly, fcopp;
  u32 cctl, cstat, cpmsk, cgmsk, cplvl, csid;
  u32 sctl[SEC_N], sstat[SEC_N];
  u8 line[SEC_N];                            /* a level source's input line, as its device last said */
  u64 raised[SEC_N], issued_n[SEC_N];
  int issued;                                /* a source handed to the core whose acknowledge has not come */
  int fdly_ev, fsr_ev; u64 fdly_end, fsr_end;
  u64 nested, ack_err, end_err;
  struct { u8 in, by; u64 n; } pair[24];     /* which source cut into which (--sec-nest) */
  int depth, depth_max;
} sec = { .cpmsk = 0xff, .cplvl = 7, .fdly_ev = -1, .fsr_ev = -1 };

static void sec_eval (void);
static void sfi_eval (void);
void tru_trigger (int master);
void rcu_reset_request (const char *who);

static void sec_reg_reset (int all)
{
  if (all) {
    sec.gctl = sec.gstat = sec.raise = sec.end = sec.fctl = sec.fstat = sec.fsid = sec.fend = sec.fdly = sec.fsrdly = sec.fcopp = 0;
    memset (sec.sctl, 0, sizeof sec.sctl); memset (sec.sstat, 0, sizeof sec.sstat);
    if (sec.fdly_ev >= 0) event_cancel (sec.fdly_ev); if (sec.fsr_ev >= 0) event_cancel (sec.fsr_ev);
    sec.fdly_ev = sec.fsr_ev = -1; sec.depth = 0;
  }
  sec.cctl = sec.cstat = sec.cgmsk = sec.csid = 0; sec.cpmsk = 0xff; sec.cplvl = 7; sec.issued = 0;
}
static void sec_err (int n, int errc)       /* a source's error (ERREN): 0 an edge source raised while pending, 2 an end while not active */
{
  if (!(sec.sctl[n] & S_ERREN) || (sec.sstat[n] & ST_ERR)) return;
  sec.sstat[n] = (sec.sstat[n] & ~0x30u) | ST_ERR | errc << 4;
  if (!(sec.gstat & 2)) sec.gstat = (sec.gstat & ~0x00ff0030u) | 2 | 2 << 4 | (u32) n << 16;     /* GSTAT: an SSI error, its source */
  if (n != 1) { void sec_level (int, int); sec_level (1, 1); }                                   /* source 1 is the SEC's own error, a level */
}
static int masked (int n)
{
  u32 c = sec.sctl[n], grp = (c >> 16) & 0xf, prio = (c >> 8) & 0xff;
  if ((c >> 24) & 0xf) return 1;                              /* a core this chip does not have */
  if (prio > (sec.cpmsk & 0xff)) return 1;
  if (grp ? (grp & sec.cgmsk & 0xf) != 0 : (sec.cgmsk >> 8) & 1) return 1;   /* guess: masked when any of its groups is */
  return 0;
}
static int best (u32 statbit, u32 ctlbit, int mask)
{
  int b = -1, bp = 256;
  for (int n = 0; n < SEC_N; n++)
    if ((sec.sstat[n] & statbit) && (!ctlbit || (sec.sctl[n] & ctlbit)) && !(mask && masked (n))) {
      int p = (sec.sctl[n] >> 8) & 0xff;
      if (p < bp) { b = n; bp = p; }
    }
  return b;
}
static u32 cpnd (void) { int n = best (ST_PND, S_IEN, 1); return n < 0 ? 0 : (sec.sctl[n] & 0xff00) | n; }
static u32 cact (void) { int n = best (ST_ACT, 0, 0); return n < 0 ? 0 : (sec.sctl[n] & 0xff00) | n; }
static int in_reset;                          /* a system reset was let through: the SEC does nothing more in this start */
static void sec_eval (void)
{
  if (in_reset) return;
  sfi_eval ();
  if (!(sec.gctl & 1) || !(sec.cctl & 1) || sec.issued) return;
  int p = best (ST_PND, S_IEN, 1), a = best (ST_ACT, 0, 0);
  if (p < 0) return;
  if (a >= 0) {
    int sh = 7 - (sec.cplvl & 7);
    if (!pa_sec_nest) return;
    if ((int) ((sec.sctl[p] >> 8) & 0xff) >> sh >= (int) ((sec.sctl[a] >> 8) & 0xff) >> sh) return;
    sec.nested++;
    for (int i = 0; i < 24; i++)
      if (!sec.pair[i].n || (sec.pair[i].in == a && sec.pair[i].by == p)) { sec.pair[i].in = a; sec.pair[i].by = p; sec.pair[i].n++; break; }
  }
  sec.csid = p; sec.cstat |= 0x400;          /* SIDV; the pending bit stays until the acknowledge */
  sec.issued = 1; sec.issued_n[p]++;
  cec.sid = p;
  cec_latch (cpu, IVG11);
}
/* the acknowledge: a write of the core's CEC_SID (0x1fc02118) or of SEC0_CSID0 */
void sec_ack (void)
{
  if (!sec.issued) {                         /* CSTAT: an acknowledge with nothing issued */
    sec.ack_err++;
    if (!(sec.cstat & 2)) sec.cstat = (sec.cstat & ~0x30u) | 2 | 1 << 4;
    if (!(sec.gstat & 2)) sec.gstat = (sec.gstat & ~0x0f30u) | 2 | 1 << 4;
    return;
  }
  int n = sec.csid & 0xff;
  sec.issued = 0;
  sec.sstat[n] = (sec.sstat[n] & ~ST_PND) | ST_ACT;
  sec.cstat &= ~0x700u;
  if (++sec.depth > sec.depth_max) sec.depth_max = sec.depth;
  sec_eval ();
}
void sec_poll (void) { }
/* a level source's line. Pending is set when the line goes or is high and the source is not active; at SEC_END with the
   line still high (guess; the unit shows that a level source is not issued twice for one cause) */
void sec_level (int sid, int on)
{
  if (sid < 0 || sid >= SEC_N) return;
  if (on && !sec.line[sid]) sec.raised[sid]++;
  sec.line[sid] = on != 0;
  if (on && (sec.sctl[sid] & S_SEN) && !(sec.sstat[sid] & ST_ACT) && !(sec.sstat[sid] & ST_PND)) { sec.sstat[sid] |= ST_PND; sec_eval (); }
}
/* a pulse on a source's input (the devices that do not keep a line here), and SEC_RAISE (soft = 1) */
static void sec_pulse (int sid, int soft)
{
  if (sid < 0 || sid >= SEC_N) return;
  sec.raised[sid]++;
  if (!soft && !(sec.sctl[sid] & S_SEN)) return;               /* SEN off: the input does not reach the pending bit */
  if ((sec.sstat[sid] & ST_PND) && (sec.sctl[sid] & S_ES)) sec_err (sid, 0);
  sec.sstat[sid] |= ST_PND;
  sec_eval ();
}
void sec_raise (int sid) { sec_pulse (sid, 0); }

static u64 left (int ev, u64 end) { return ev >= 0 && end > emu_time ? (end - emu_time + SCLK - 1) / SCLK : 0; }
static void sfi_reset_now (void *arg)
{
  sec.fsr_ev = -1;
  LOG ("sec: %.6f s: the fault's system reset request (source %u)\n", NOW_S, sec.fsid & 0xff);
  rcu_reset_request ("the SEC's fault");
}
static void sfi_active (void *arg)
{
  sec.fdly_ev = -1;
  sec.fstat = (sec.fstat & ~F_PND) | F_ACT;
  LOG ("sec: %.6f s: the fault of source %u is active (fault control %x)\n", NOW_S, sec.fsid & 0xff, sec.fctl);
  if ((sec.fctl & 0x2020) == 0x20) tru_trigger (37);          /* the trigger output in "active" mode */
  if (sec.fctl & 0x40) {
    sec.fsr_end = emu_time + (u64) sec.fsrdly * SCLK;
    if (sec.fsrdly) sec.fsr_ev = event_at (sec.fsr_end, sfi_reset_now, 0); else sfi_reset_now (0);
  }
}
static void sfi_eval (void)
{
  if (!(sec.gctl & 1) || !(sec.fctl & 1)) return;
  int n = best (ST_PND, S_FEN, 0);
  if (sec.fstat & (F_PND | F_ACT)) {
    int other = 0;
    for (int k = 0; k < SEC_N && !other; k++) other = k != (int) (sec.fsid & 0xff) && (sec.sstat[k] & ST_PND) && (sec.sctl[k] & S_FEN);
    sec.fstat = other ? sec.fstat | F_NPND : sec.fstat & ~F_NPND;
    return;
  }
  sec.fstat &= ~F_NPND;
  if (n < 0) return;
  sec.fsid = n; sec.fstat |= F_PND;
  LOG ("sec: %.6f s: source %d is a pending fault; active in %u system clocks (fault control %x)\n", NOW_S, n, sec.fdly, sec.fctl);
  sec.fdly_end = emu_time + (u64) sec.fdly * SCLK;
  if ((sec.fctl & 0x2020) == 0x2020) tru_trigger (37);        /* the trigger output in "pending" mode */
  if (!(sec.fstat & F_PND)) return;                            /* the trigger's slave ended it (a reset) */
  if (sec.fdly) sec.fdly_ev = event_at (sec.fdly_end, sfi_active, 0); else sfi_active (0);
}
/* an NMI from a trigger slave (18, 19) on its way to the core */
static u64 nmi_in, nmi_unhandled;
void sec_nmi_in (void)
{
  nmi_in++;
  sec.cstat |= 0x10000;                                         /* guess: set whether it is let through or not */
  if (!(sec.cctl & 0x10000)) { LOG ("sec: %.6f s: an NMI from the trigger unit is not let through (SEC0_CCTL0 %x)\n", NOW_S, sec.cctl); return; }
  if (cec.ipend & 7) {                                          /* the core serves an NMI, the reset or an emulation event */
    nmi_unhandled++;
    LOG ("sec: %.6f s: an NMI while the core serves one (IPEND %04x): source 8, \"unhandled NMI\"\n", NOW_S, cec.ipend);
    sec_pulse (8, 0);
    return;
  }
  wdg_nmi ();
}
/* the core's own sources: 6 a double fault, 7 a hardware error, 8 an unhandled NMI or an L1 parity error (edges) */
void sec_core_event (int sid) { sec_pulse (sid, 0); }

static u32 sec_rd (u32 addr, int size, int *handled)
{
  u32 off = addr - 0x20004000;
  switch (off) {
  case 0x000: return sec.gctl;
  case 0x004: return sec.gstat;
  case 0x008: return sec.raise;
  case 0x00c: return sec.end;
  case 0x010: return sec.fctl;
  case 0x014: return sec.fstat;
  case 0x018: return sec.fsid;
  case 0x01c: return sec.fend;
  case 0x020: return sec.fdly;
  case 0x024: return (u32) left (sec.fdly_ev, sec.fdly_end);
  case 0x028: return sec.fsrdly;
  case 0x02c: return (u32) left (sec.fsr_ev, sec.fsr_end);
  case 0x030: return sec.fcopp;
  case 0x034: return 0;
  case 0x400: return sec.cctl;
  case 0x404: { u32 v = sec.cstat & ~0x300u; if (cpnd ()) v |= 0x100; if (cact ()) v |= 0x200; return v; }
  case 0x408: return cpnd ();
  case 0x40c: return cact ();
  case 0x410: return sec.cpmsk;
  case 0x414: return sec.cgmsk;
  case 0x418: return sec.cplvl;
  case 0x41c: return sec.csid;
  }
  if (off >= 0x800 && off < 0x800 + 8 * SEC_N) {
    int n = (off - 0x800) >> 3;
    return off & 4 ? sec.sstat[n] : sec.sctl[n];
  }
  *handled = 0;
  return 0;
}
static void sec_wr (u32 addr, int size, u32 v, int *handled)
{
  u32 off = addr - 0x20004000;
  if (off == 0x010 || off == 0x020 || off == 0x028 || off == 0x400 || off == 0x818)   /* the watchdog job's log lines, kept */
    LOG ("wdog: %.3f s: %s 0x%08x = %x, pc %08x\n", NOW_S, off == 0x010 ? "the fault control" : off == 0x020 ? "SEC0_FDLY" : off == 0x028 ? "SEC0_FSRDLY" : off == 0x400 ? "SEC0_CCTL0" : "source 3's control", addr, v, PCREG);
  switch (off) {
  case 0x000: if (v & 2) sec_reg_reset (1); sec.gctl = v & 0x80000001; sec_eval (); return;     /* bit 1 reads 0 */
  case 0x004: sec.gstat &= ~(v & 0xc0000002); if (!(sec.gstat & 2)) { void sec_level (int, int); sec_level (1, 0); } return;
  case 0x008: {
    static int nlog;
    if (nlog++ < 20) LOG ("sec: RAISE %u by the firmware at pc %08x\n", v & 0xff, PCREG);
    sec.raise = v & 0xff; sec_pulse (v & 0xff, 1); return; }
  case 0x00c: {
    int n = v & 0xff;
    sec.end = n;
    if (sec.sstat[n] & ST_ACT) { sec.sstat[n] &= ~ST_ACT; if (sec.depth) sec.depth--; }
    else { if (sec.end_err++ < 20) LOG ("sec: END %u, which is not active (pc %08x)\n", n, PCREG); sec_err (n, 2); }
    if (sec.line[n] && (sec.sctl[n] & S_SEN)) sec.sstat[n] |= ST_PND;                          /* a level still high */
    sec_eval (); return; }
  case 0x010: if (v & 2) sec_reg_reset (1); sec.fctl = v & 0x800030f1; sec_eval (); return;      /* bit 1: all of the SEC's registers */
  case 0x014: sec.fstat &= ~(v & 2); if (!(sec.fstat & 2)) sec.fstat &= ~0x30u; return;
  case 0x018: return;
  case 0x01c:
    sec.fend = v & 0x100ff;
    if ((sec.fstat & (F_PND | F_ACT)) && (v & 0xff) == (sec.fsid & 0xff) && !(v & 0x10000)) {
      sec.fstat &= ~(F_PND | F_ACT);
      if (sec.fdly_ev >= 0) event_cancel (sec.fdly_ev); if (sec.fsr_ev >= 0) event_cancel (sec.fsr_ev);
      sec.fdly_ev = sec.fsr_ev = -1;
      LOG ("sec: %.6f s: the fault of source %u is ended (pc %08x)\n", NOW_S, v & 0xff, PCREG);
      sec_eval ();                                                                             /* guess: a source still pending is a new fault */
    } else if (!(sec.fstat & 2)) sec.fstat = (sec.fstat & ~0x30u) | 2 | 2 << 4;                /* an end error: no such fault */
    return;
  case 0x020: sec.fdly = v; return;
  case 0x024: case 0x02c: case 0x034: return;
  case 0x028: sec.fsrdly = v; return;
  case 0x030: sec.fcopp = v; return;
  case 0x400:
    if (v & 2) sec_reg_reset (0);                                                              /* the core interface's registers */
    sec.cctl = v & 0x80010001;                                                                 /* bits 1 and 12 read 0 */
    if (v & 0x1000) sec.cstat |= 0x1000;
    sec_eval (); return;
  case 0x404: sec.cstat &= ~(v & 0x11002); if (!(sec.cstat & 2)) sec.cstat &= ~0x30u; return;
  case 0x408: case 0x40c: return;
  case 0x410: sec.cpmsk = v & 0x800000ff; sec_eval (); return;
  case 0x414: sec.cgmsk = v & 0x8000010f; sec_eval (); return;
  case 0x418: sec.cplvl = v & 0x80000007; sec_eval (); return;
  case 0x41c: sec_ack (); return;
  }
  if (off >= 0x800 && off < 0x800 + 8 * SEC_N) {
    int n = (off - 0x800) >> 3;
    if (off & 4) {                                                                             /* SSTAT: write 1 to clear */
      if ((v & sec.sstat[n] & ST_ACT) && sec.depth) sec.depth--;
      sec.sstat[n] &= ~(v & (ST_PND | ST_ACT | ST_ERR));
      if (!(sec.sstat[n] & ST_ERR)) sec.sstat[n] &= ~0x30u;
      sec_eval (); return;
    }
    if ((v & 1) != (sec.sctl[n] & 1)) LOG ("sec: source %d %s (sctl %08x) pc %08x\n", n, v & 1 ? "enabled" : "disabled", v, PCREG);
    sec.sctl[n] = v & 0x8f0fff1f;
    if (sec.line[n] && (v & S_SEN) && !(sec.sstat[n] & ST_ACT)) sec.sstat[n] |= ST_PND;
    sec_eval (); return;
  }
  *handled = 0;
}
void sec_report (void)
{
  LOG ("sec: at the stop: %d active (the most at once %d), an issue waits for its acknowledge %d (source %u), ILAT %04x IPEND %04x IMASK %04x gctl %x cctl %x cstat %x fctl %x fstat %x; pending:",
       sec.depth, sec.depth_max, sec.issued, sec.csid, cec.ilat, cec.ipend, cec.imask, sec.gctl, sec.cctl, sec_rd (0x20004404, 4, 0), sec.fctl, sec.fstat);
  for (int n = 0; n < SEC_N; n++) if (sec.sstat[n] & ST_PND) LOG (" %d", n);
  LOG ("; active:"); for (int n = 0; n < SEC_N; n++) if (sec.sstat[n] & ST_ACT) LOG (" %d", n);
  LOG ("\n");
  if (pa_sec_nest) {
    LOG ("sec: %llu sources handed to the core while another was being served (--sec-nest)\n", (unsigned long long) sec.nested);
    for (int i = 0; i < 24 && sec.pair[i].n; i++) LOG ("sec: nesting: source %u cut into source %u's handler %llu times\n", sec.pair[i].by, sec.pair[i].in, (unsigned long long) sec.pair[i].n);
  }
  if (sec.ack_err || sec.end_err || nmi_in) LOG ("sec: %llu acknowledges with nothing issued, %llu ends of a source not active, %llu NMIs from the trigger unit (%llu of them unhandled: source 8)\n",
       (unsigned long long) sec.ack_err, (unsigned long long) sec.end_err, (unsigned long long) nmi_in, (unsigned long long) nmi_unhandled);
  for (int n = 0; n < SEC_N; n++)
    if (sec.raised[n] || (sec.sctl[n] & 1))
      LOG ("sec: source %d sctl %08x raised %llu times, handler %08x arg %08x\n", n, sec.sctl[n],
           (unsigned long long) sec.raised[n], mem_read32 (0x11905d48 + 8 * mem_read8 (0x1190623c + n)),
           mem_read32 (0x11905d4c + 8 * mem_read8 (0x1190623c + n)));
  for (int n = 0; n < SEC_N; n++)
    if (sec.sctl[n] & 1) {
      u32 arg = mem_read32 (0x11905d4c + 8 * mem_read8 (0x1190623c + n));
      if (arg) LOG ("sec: source %d's wrapper words: %08x %08x %08x %08x\n", n, mem_read32 (arg), mem_read32 (arg + 4),
                    mem_read32 (arg + 8), mem_read32 (arg + 12));
    }
}

/* ------------------------------------------------------------------ TRU0 at 0x20001000
 * A slave's select register at +4 x slave (bits 7:0 its master, bit 31 lock), 102 slaves; MTR +0x7e0 (a master's number
 * written into any of its four bytes makes that trigger); ERRADDR +0x7e8; STAT +0x7ec; GCTL +0x7f4 (bit 0 on, 1 reset,
 * 2 and 31 locks). Masters known here: 37 the SEC's fault. Slaves acted on: 0 and 1 the reset unit's system reset,
 * 18 and 19 the core's NMI, 20..23 the SEC's sources 79..82, 46 the core's reset (stops the run). */
#define TRU_SLAVES 102
static struct { u32 ssr[TRU_SLAVES], mtr, gctl, stat, erraddr; u64 trig; } tru;
void tru_trigger (int master)
{
  if (!master || !(tru.gctl & 1)) return;
  for (int s = 0; s < TRU_SLAVES; s++)
    if ((int) (tru.ssr[s] & 0xff) == master) {
      tru.trig++;
      LOG ("tru: %.6f s: master %d triggers slave %d\n", NOW_S, master, s);
      if (s <= 1) rcu_reset_request ("the trigger unit");
      else if (s == 18 || s == 19) sec_nmi_in ();
      else if (s >= 20 && s <= 23) sec_pulse (79 + s - 20, 0);
      else if (s == 46) emu_stop ("the trigger unit resets the core (slave 46, master %d)", master);
    }
}
static u32 tru_rd (u32 addr, int size, int *handled)
{
  u32 off = addr - 0x20001000;
  if (off < 4 * TRU_SLAVES) return tru.ssr[off >> 2];
  switch (off) { case 0x7e0: return tru.mtr; case 0x7e8: return tru.erraddr; case 0x7ec: return tru.stat; case 0x7f4: return tru.gctl; }
  *handled = 0; return 0;
}
static void tru_wr (u32 addr, int size, u32 v, int *handled)
{
  u32 off = addr - 0x20001000;
  if (off < 4 * TRU_SLAVES) {
    if (off == 0x48) LOG ("wdog: %.3f s: TRU0_SSR18 0x20001048 = %x, pc %08x\n", NOW_S, v, PCREG);
    tru.ssr[off >> 2] = v & 0x800000ff; return;
  }
  switch (off) {
  case 0x7e0: tru.mtr = v; for (int i = 0; i < 4; i++) tru_trigger ((v >> 8 * i) & 0xff); return;
  case 0x7e8: tru.erraddr = v & 0xfff; return;
  case 0x7ec: tru.stat &= ~v; return;
  case 0x7f4:
    LOG ("wdog: %.3f s: TRU0_GCTL 0x200017f4 = %x, pc %08x\n", NOW_S, v, PCREG);
    if (v & 2) memset (&tru, 0, sizeof tru);
    tru.gctl = v & 0x80000005; return;
  }
  *handled = 0;
}

/* ------------------------------------------------------------------ WDOG0 at 0x20046000
 * CTL (reset 0x0ad0: bits 11:4 = 0xAD is off, anything else on; bit 15 the expiry, sticky, cleared by a 1 written
 * while the timer is off), CNT +4 (writes ignored while on; a write while off also loads STAT), STAT +8 (the count
 * now; any write loads it from CNT). On: it counts the system clock down from where it stands; at 0 it stops, sets
 * bit 15 and holds system source 3's line up. */
static struct { u32 ctl, cnt, stat; u64 base; int on, expired, wdro, ev; unsigned long long kicks; } wd = { .ctl = 0xad0, .ev = -1 };
static struct { u32 pc; u64 n; } wd_kick_pc[8];
void wdg_kick_report (void)
{
  for (int i = 0; i < 8 && wd_kick_pc[i].n; i++) LOG ("wdog: %llu kick(s) (writes of 0x20046008) from pc %08x\n", wd_kick_pc[i].n, wd_kick_pc[i].pc);
}
static u32 wd_now (void)
{
  if (!wd.on || wd.expired) return wd.expired ? 0 : wd.stat;
  u64 gone = (emu_time - wd.base) / SCLK;
  return gone >= wd.stat ? 0 : wd.stat - (u32) gone;
}
static void wd_expire (void *arg)
{
  wd.ev = -1;
  if (!wd.on) return;
  wd.expired = 1; wd.wdro = 1; wd.stat = 0;
  wdg_kick_report ();
  LOG ("wdog: %.3f s: the watchdog timer ran out (%llu kicks since it was switched on; source 3 control %x, fault control %x)\n", NOW_S, wd.kicks, sec.sctl[3], sec.fctl);
  if ((tru.ssr[18] & 0xff) == 37 && (tru.gctl & 1) && (sec.fctl & 0x21) == 0x21 && (sec.sctl[3] & 6) == 6)
    LOG ("wdog: the expiry goes to the core as an NMI (TRU slave 18 = master 37, NMIEN %d); the reset follows %s%u system clocks\n",
         (sec.cctl >> 16) & 1, sec.fctl & 0x2000 ? "in " : "the NMI by ", sec.fctl & 0x2000 ? sec.fdly : sec.fsrdly);
  sec_level (3, 1);
  if (!((sec.sctl[3] & 6) == 6 && (sec.fctl & 0x41) == 0x41 && (sec.gctl & 1))) LOG ("wdog: no reset: its event is not a fault that resets\n");
}
static void wd_arm (void)
{
  if (wd.ev >= 0) event_cancel (wd.ev);
  wd.ev = -1; wd.base = emu_time; wd.expired = 0;
  if (!wd.on) return;
  if (wd.stat) wd.ev = event_at (emu_time + (u64) wd.stat * SCLK, wd_expire, 0); else wd_expire (0);
}
static u32 wd_rd (u32 addr, int size, int *handled)
{
  switch (addr & 0xff) {
  case 0: return (wd.ctl & 0x0ff0) | (wd.wdro ? 0x8000 : 0);
  case 4: return wd.cnt;
  case 8: return wd_now ();
  }
  *handled = 0; return 0;
}
static void wd_wr (u32 addr, int size, u32 v, int *handled)
{
  switch (addr & 0xff) {
  case 0: {
    int on = ((v >> 4) & 0xff) != 0xad;
    if (on && !wd.on) { wd.kicks = 0; LOG ("wdog: %.3f s: switched on, count %u (%.3f s), pc %08x\n", NOW_S, wd.stat, wd.stat / 1e8, PCREG); }
    if (!on && wd.on) LOG ("wdog: %.3f s: switched off after %llu kicks, pc %08x\n", NOW_S, wd.kicks, PCREG);
    if (on != wd.on) {
      if (!on) { wd.stat = wd_now (); wd.on = 0; wd_arm (); sec_level (3, 0); }               /* the count stands still; guess: the line drops */
      else { wd.on = 1; wd_arm (); }
    }
    if (!on && (v & 0x8000)) wd.wdro = 0;
    wd.ctl = v & 0x0ff0; return; }
  case 4:
    LOG ("wdog: %.3f s: the count 0x20046004 = %u, pc %08x%s\n", NOW_S, v, PCREG, wd.on ? " (ignored: the timer is on)" : "");
    if (!wd.on) wd.cnt = wd.stat = v;
    return;
  case 8:
    for (int i = 0; i < 8; i++) if (wd_kick_pc[i].pc == PCREG || !wd_kick_pc[i].n) { wd_kick_pc[i].pc = PCREG; wd_kick_pc[i].n++; break; }
    wd.kicks++; wd.stat = wd.cnt;
    if (wd.on) { wd_arm (); sec_level (3, 0); }                                               /* guess: a new count takes the expiry's line down */
    return;
  }
  *handled = 0;
}

/* ------------------------------------------------------------------ RCU0 at 0x20000000
 * CTL (reset 0x300: bit 0 system reset, reads 0; bit 8 lets the SEC's and the TRU's reset requests through), STAT +4
 * (bit 0 hardware reset, 2 a reset by a system source, 3 a reset by software, written 1 to clear), CRCTL +8, CRSTAT
 * +0xc, SIDIS +0x10, SISTAT +0x14, SVECT_LCK +0x18, BCODE +0x1c, SVECT0 +0x20, SVECT1 +0x24, MSG +0x60 (its bits are
 * set through +0x64 and cleared through +0x68, which read 0), REVID +0x70. A system reset leaves the reset unit's own
 * registers as they are (the book: "all functional units except the RCU"): they are kept in OUT/rcu-kept.txt for the
 * next start of the emulator, as main memory is in ddr-kept.bin. */
static int st_noreset;                        /* the self-test: a reset is noted, not done */
static u32 rcu[0x20] = { [0] = 0x300, [1] = 0x21, [2] = 2, [3] = 1, [8] = 0x20, [9] = 0x00c81010, [0x1c] = 0x20 };
static void rcu_keep (void)
{
  char f[700]; snprintf (f, sizeof f, "%s/rcu-kept.txt", emu_out_dir);
  FILE *o = fopen (f, "w"); if (!o) return;
  for (int i = 0; i < 0x20; i++) fprintf (o, "%x\n", i == 0 ? rcu[0] & 0x100 : rcu[i]);
  fclose (o);
}
void rcu_reset_request (const char *who)
{
  if (!(rcu[0] & 0x100)) { LOG ("rcu: %.6f s: a system reset asked by %s is not let through (RCU0_CTL %x)\n", NOW_S, who, rcu[0]); return; }
  LOG ("rcu: %.6f s: a system reset by %s (RCU0_STAT's bit 2)\n", NOW_S, who);
  if (sec.fdly_ev >= 0) event_cancel (sec.fdly_ev); if (sec.fsr_ev >= 0) event_cancel (sec.fsr_ev);
  sec.fdly_ev = sec.fsr_ev = -1; sec.fstat &= ~(F_PND | F_ACT);
  rcu[1] |= 4; if (st_noreset) return;
  in_reset = 1;
  rcu_keep ();
  emu_soft_reset ();
}
static u32 rcu_rd (u32 addr, int size, int *handled)
{
  u32 off = addr - 0x20000000;
  if (off == 0x64 || off == 0x68) return 0;
  if (off < 0x80) return rcu[off >> 2];
  *handled = 0; return 0;
}
static void rcu_wr (u32 addr, int size, u32 v, int *handled)
{
  u32 off = addr - 0x20000000;
  switch (off) {
  case 0x00: rcu[0] = v & 0x80000300; if (v & 1) { rcu[1] |= 8; if (!st_noreset) { in_reset = 1; rcu_keep (); emu_soft_reset (); } } return;
  case 0x04: rcu[1] &= ~(v & 0x7000f); return;
  case 0x0c: rcu[3] &= ~(v & 3); return;
  case 0x14: case 0x70: return;
  case 0x64: rcu[0x18] |= v; return;
  case 0x68: rcu[0x18] &= ~v; return;
  }
  if (off < 0x80) { rcu[off >> 2] = v; return; }
  *handled = 0;
}

/* ------------------------------------------------------------------ TAPC0_IDCODE at 0x20048000: the chip's id word.
 * The book's reset value is 0x0280a0cb; bits 31:28 are the silicon's revision. The owner's unit reads 0x2280a0cb. */
u32 emu_idcode = 0x2280a0cb;
static u32 tapc_rd (u32 addr, int size, int *handled) { if (addr == 0x20048000) return emu_idcode; *handled = 0; return 0; }
static void tapc_wr (u32 addr, int size, u32 v, int *handled) { if (addr != 0x20048000) *handled = 0; }

void sec2_init (void)
{
  mmr_add (0x20004000, 0x20005000, sec_rd, sec_wr, "SEC");
  mmr_add (0x20001000, 0x20001800, tru_rd, tru_wr, "TRU0");
  mmr_add (0x20046000, 0x2004600c, wd_rd, wd_wr, "WDOG0");
  mmr_add (0x20000000, 0x20000080, rcu_rd, rcu_wr, "RCU0");
  mmr_add (0x20048000, 0x20048004, tapc_rd, tapc_wr, "TAPC0");
  if (emu_restarted > 0) {
    char f[700]; snprintf (f, sizeof f, "%s/rcu-kept.txt", emu_out_dir);
    FILE *i = fopen (f, "r");
    if (i) { for (int k = 0; k < 0x20; k++) { unsigned x; if (fscanf (i, "%x", &x) == 1) rcu[k] = k == 0 ? 0x200 | x : x; } fclose (i);
             LOG ("rcu: the reset unit's registers kept over the reset: RCU0_STAT %x, RCU0_MSG %x\n", rcu[1], rcu[0x18]); }
  }
}

/* ------------------------------------------------------------------ the self-test's cases (op1emu --self-test parity) */
#define W(a, v) mmr_write (a, 4, v)
#define R(a) mmr_read (a, 4)
#define SCTL(n) (0x20004800 + 8 * (n))
#define SSTAT(n) (0x20004804 + 8 * (n))
static void st_fresh (void)
{
  W (0x20004000, 2); W (0x200017f4, 2); W (0x20046000, 0x8ad0); W (0x20046004, 0);
  memset (sec.line, 0, sizeof sec.line); cec.ilat = 0; cec.ipend = 1u << 15; cec.imask = 0xffff; SEQSTATREG = 0;
  W (0x20004000, 1); W (0x20004400, 0x10001);
}
static void st_expire (void) { if (wd.ev >= 0) event_cancel (wd.ev); wd.ev = -1; wd_expire (0); }
static int took (int sid) { int ok = (cec.ilat >> 11 & 1) && cec.sid == (u32) sid && R (0x2000441c) == (u32) sid; cec.ilat &= ~0x800; return ok; }
void sec2_selftest (void (*expect) (const char *, int))
{
  int keep_nest = pa_sec_nest; u64 t0 = emu_time;
  st_noreset = 1;
  printf ("fidelity-sec: the SEC, the TRU, the watchdog, the reset unit by the hardware reference\n");
  /* read-back */
  st_fresh ();
  W (0x20004010, 0x2063); int rb = R (0x20004010) == 0x2061;
  W (0x20004000, 3); W (0x20004400, 0x10002); W (0x20004400, 0x11003);
  expect ("the reset bits of FCTL, GCTL and CCTL0 read 0: 0x2061, 1, 0x10001 (the unit's value)", rb && R (0x20004000) == 1 && R (0x20004400) == 0x10001);
  W (0x20004010, 0);
  expect ("the core interface's reset values: priority mask 0xff, priority levels 7, group mask 0", R (0x20004410) == 0xff && R (0x20004418) == 7 && R (0x20004414) == 0);
  W (SCTL (40), 0xffffffff);
  expect ("a source's control keeps its own bits only (0x8f0fff1f)", R (SCTL (40)) == 0x8f0fff1f);
  W (SCTL (40), 0); W (SCTL (22), 0x1405); W (0x20004010, 2);
  expect ("FCTL's reset bit resets all of the SEC's registers (a source's control, GCTL, CCTL0)", R (SCTL (22)) == 0 && R (0x20004000) == 0 && R (0x20004400) == 0);
  expect ("the chip's id word reads the unit's 0x2280a0cb", R (0x20048000) == 0x2280a0cb);
  /* the flow of one interrupt */
  for (int nest = 0; nest < 2; nest++) {
    pa_sec_nest = nest; st_fresh ();
    W (SCTL (22), 0x1405); W (SCTL (35), 0x105); W (SCTL (61), 0x1905);
    sec_raise (22);
    int a = took (22) && (R (SSTAT (22)) & 0x300) == 0x100 && (R (0x20004404) & 0x400);
    W (0x1fc02118, 0);
    int b = (R (SSTAT (22)) & 0x300) == 0x200 && !(R (0x20004404) & 0x400) && R (0x2000440c) == 0x1416;
    if (!nest) expect ("an issued source stays pending until the acknowledge (a write of CEC_SID), then it is active; CACT names it", a && b);
    sec_raise (61);
    int low = !(cec.ilat >> 11 & 1) && R (0x20004408) == 0x193d;
    sec_raise (35);
    int hi = took (35);
    if (nest) expect ("--sec-nest: a lower priority (61) waits and a higher one (35) is issued while 22 is active; CPND names the waiting one", low && hi);
    else expect ("without --sec-nest nothing is issued while a source is active", low && !hi);
    if (nest) { W (0x2000441c, 0); W (0x2000400c, 35); }
    int c = !(cec.ilat >> 11 & 1);
    W (0x2000400c, 22);
    int d = took (nest ? 61 : 35);
    if (nest) expect ("SEC_END of the inner source issues nothing below the outer one; SEC_END of the outer issues the next by priority", c && d);
    W (0x1fc02118, 0); W (0x2000400c, nest ? 61 : 35);
    if (!nest) { took (61); W (0x1fc02118, 0); W (0x2000400c, 61); }
  }
  pa_sec_nest = 1; st_fresh ();
  W (SCTL (30), 0x505); W (SCTL (20), 0x505); W (0x20004400, 0x10000); sec_raise (30); sec_raise (20); W (0x20004400, 0x10001);
  expect ("two sources of one priority: the lower number first", took (20));
  W (0x1fc02118, 0); W (0x20004418, 3);                           /* 4 MSBs: 16 levels */
  W (SCTL (21), 0x105); sec_raise (21);
  expect ("the priority levels register: priority 1 does not cut into priority 5 when only the top 4 bits count", !(cec.ilat >> 11 & 1));
  W (0x20004418, 7);
  expect ("... and does with all 8 bits", took (21));
  W (0x1fc02118, 0); W (0x2000400c, 21); W (0x2000400c, 20); took (30); W (0x1fc02118, 0); W (0x2000400c, 30);
  /* masks and enables */
  st_fresh (); W (SCTL (22), 0x1404); sec_raise (22);
  int e0 = !(cec.ilat >> 11 & 1) && (R (SSTAT (22)) & 0x100);
  W (SCTL (22), 0x1405);
  expect ("a source with IEN off becomes pending and is not issued; it is when IEN is set", e0 && took (22));
  W (0x1fc02118, 0); W (0x2000400c, 22);
  W (0x20004410, 0x10); sec_raise (22); int m0 = !(cec.ilat >> 11 & 1); W (0x20004410, 0xff);
  expect ("the priority mask holds back a lower priority (0x14 under mask 0x10) until it is opened", m0 && took (22));
  W (0x1fc02118, 0); W (0x2000400c, 22);
  W (0x20004414, 0x100); sec_raise (22); int g0 = !(cec.ilat >> 11 & 1); W (0x20004414, 0);
  expect ("the group mask's ungrouped bit holds back a source in no group", g0 && took (22));
  W (0x1fc02118, 0); W (0x2000400c, 22);
  W (0x20004400, 0x10000); sec_raise (22); int c0 = !(cec.ilat >> 11 & 1); W (0x20004400, 0x10001);
  expect ("CCTL0's enable off: nothing is issued; on again: it is", c0 && took (22));
  W (SSTAT (22), 0x100); W (0x1fc02118, 0);
  expect ("an acknowledge is still taken after the pending bit was cleared by hand; SSTAT's bits are write-1-to-clear", (R (SSTAT (22)) & 0x300) == 0x200);
  W (SSTAT (22), 0x200);
  expect ("... the active bit too", (R (SSTAT (22)) & 0x300) == 0);
  /* SEC_RAISE, edge and level */
  st_fresh (); W (SCTL (86), 0x30d); W (0x20004008, 86);
  expect ("SEC_RAISE makes a source pending and it is issued; the register reads back", took (86) && R (0x20004008) == 86);
  W (SCTL (86), 0x31d); W (0x20004008, 86);
  expect ("an edge source raised while pending, with ERREN: SSTAT's error (overflow), GSTAT's error names it", (R (SSTAT (86)) & 0x32) == 2 && (R (0x20004004) & 0xff0032) == 0x560022);
  W (SSTAT (86), 2); W (0x20004004, 2); W (0x1fc02118, 0); W (0x2000400c, 86); W (0x2000400c, 86);
  expect ("SEC_END of a source not active, with ERREN: the end error", (R (SSTAT (86)) & 0x32) == 0x22);
  W (0x1fc02118, 0);
  expect ("an acknowledge with nothing issued: CSTAT0's error, cause 1", (R (0x20004404) & 0x32) == 0x12);
  W (0x20004404, 2);
  expect ("... cleared by writing 1", !(R (0x20004404) & 0x32));
  st_fresh (); W (SCTL (22), 0x1405);
  sec_level (22, 1); int l0 = took (22); W (0x1fc02118, 0);
  int l1 = !(R (SSTAT (22)) & 0x100);                               /* active, the line still high: not pending again */
  W (0x2000400c, 22);
  int l2 = took (22);                                               /* the cause was not cleared: again after the end */
  W (0x1fc02118, 0); sec_level (22, 0); W (0x2000400c, 22);
  expect ("a level source: not pending again while active; issued again after SEC_END while its line is high; not once the cause is cleared", l0 && l1 && l2 && !(cec.ilat >> 11 & 1) && !(R (SSTAT (22)) & 0x300));
  W (SCTL (22), 0x1401); sec_level (22, 1);
  int s0 = !(R (SSTAT (22)) & 0x100);
  W (SCTL (22), 0x1405);
  expect ("SEN off keeps the line from the pending bit; set, a line still high makes it pending", s0 && took (22));
  W (0x1fc02118, 0); sec_level (22, 0); W (0x2000400c, 22);
  /* the watchdog's registers */
  st_fresh (); W (SCTL (3), 4);
  expect ("the watchdog's control reads 0x0ad0 (off)", R (0x20046000) == 0xad0);
  W (0x20046004, 1000);
  expect ("a count written while off also loads the status", R (0x20046004) == 1000 && R (0x20046008) == 1000);
  W (0x20046000, 0);
  emu_time += 100 * SCLK;
  int w0 = R (0x20046008) == 900;
  W (0x20046004, 5);
  expect ("on: the status counts the system clock down; a write of the count is ignored", w0 && R (0x20046004) == 1000);
  W (0x20046008, 0x1234);
  expect ("any write of the status loads the count again", R (0x20046008) == 1000);
  emu_time += 2000 * SCLK; st_expire ();
  expect ("at 0 it stops, the control's bit 15 is set, source 3 (a level) is pending", R (0x20046008) == 0 && R (0x20046000) == 0x8000 && (R (SSTAT (3)) & 0x100));
  W (0x20046000, 0x8000);
  expect ("bit 15 is not cleared by a 1 written while the timer is on", R (0x20046000) & 0x8000);
  W (0x20046000, 0x8ad0);
  expect ("... and is when the timer is off", R (0x20046000) == 0xad0);
  /* the fault interface and the NMI's road, as watchdog 17 sets them */
  st_fresh ();
  W (SCTL (3), 6); W (SCTL (8), 4); W (0x20004010, 0x2061); W (0x20004020, 100000); W (0x20004028, 50); W (0x20001048, 37); W (0x200017f4, 1);
  expect ("the trigger unit: SSR18 and GCTL read back (37, 1)", R (0x20001048) == 37 && R (0x200017f4) == 1);
  W (0x20046004, 10); W (0x20046000, 0); emu_time += 100 * SCLK; st_expire ();
  int f0 = (R (0x20004014) & 0x300) == 0x100 && R (0x20004018) == 3 && (cec.ilat & 4) && (SEQSTATREG & 0x400) && (R (0x20004404) & 0x10000);
  expect ("the expiry as a fault in pending mode: FSTAT pending, FSID 3, and at once the NMI (SEQSTAT bit 10, CSTAT0 bit 16)", f0);
  emu_time += 40000 * SCLK;
  expect ("the fault's delay counts down in FDLY_CUR", R (0x20004024) == 60000);
  cec.ilat &= ~4; cec.ipend |= 4; W (0x200017e0, 37 << 8);
  expect ("a second NMI (a software trigger of master 37 through MTR) while the core serves one: source 8 pending, no NMI latched", (R (SSTAT (8)) & 0x100) && !(cec.ilat & 4));
  cec.ipend &= ~4;
  W (0x2000401c, 5);
  int f1 = (R (0x20004014) & 0x332) == 0x122; W (0x20004014, 2);
  expect ("SEC_FEND with another number than FSID's: the end error, the fault stays", f1 && (R (0x20004014) & 0x332) == 0x100);
  W (0x20046000, 0x8ad0); W (SSTAT (3), 0x100); W (0x2000401c, 3);
  expect ("SEC_FEND with FSID's number ends the fault before it is active (its cause cleared first)", (R (0x20004014) & 0x300) == 0);
  W (0x20046004, 10); W (0x20046000, 0); st_expire ();
  if (sec.fdly_ev >= 0) { event_cancel (sec.fdly_ev); sec.fdly_ev = -1; }
  emu_time += 100000 * SCLK; sfi_active (0);
  expect ("after FDLY the fault is active; the reset waits FSRDLY (FSRDLY_CUR 50, RCU0_STAT's bit 2 clear)", (R (0x20004014) & 0x300) == 0x200 && R (0x2000402c) == 50 && !(R (0x20000004) & 4));
  if (sec.fsr_ev >= 0) { event_cancel (sec.fsr_ev); sec.fsr_ev = -1; }
  sfi_reset_now (0);
  expect ("then the reset unit is asked: RCU0_STAT's bit 2 (a reset by a system source), written 1 to clear", (R (0x20000004) & 4) && (W (0x20000004, 4), !(R (0x20000004) & 4)));
  st_fresh (); W (SCTL (3), 6); W (0x20004010, 0x41); W (0x20000000, 0);
  W (0x20046004, 10); W (0x20046000, 0); st_expire ();
  expect ("FDLY 0 and FSRDLY 0: active at once; with RCU0_CTL's bit 8 off the SEC's reset request is not let through", !(R (0x20000004) & 4) && (R (0x20004014) & 0x300) == 0x200);
  W (0x20000000, 0x300); W (0x20046000, 0x8ad0); W (SSTAT (3), 0x100); W (0x2000401c, 3);
  W (0x20000000, 0x301);
  expect ("RCU0_CTL's bit 0 is the software's system reset: RCU0_STAT's bit 3; the bit reads 0", (R (0x20000004) & 8) && R (0x20000000) == 0x300);
  W (0x20000004, 8);
  W (0x20000064, 0x10000); int r0 = R (0x20000060) == 0x10000 && R (0x20000064) == 0; W (0x20000068, 0x10000);
  expect ("RCU0_MSG's bits are set through MSG_SET and cleared through MSG_CLR, which read 0", r0 && R (0x20000060) == 0);
  expect ("the revision id reads 0x20", R (0x20000070) == 0x20);
  st_fresh (); W (0x20004010, 0); memset (&sec.pair, 0, sizeof sec.pair); sec.nested = sec.ack_err = sec.end_err = 0; sec.depth = sec.depth_max = 0; nmi_in = nmi_unhandled = 0;
  memset (sec.raised, 0, sizeof sec.raised); memset (wd_kick_pc, 0, sizeof wd_kick_pc); rcu[1] = 0x21; rcu[0x18] = 0;
  pa_sec_nest = keep_nest; emu_time = t0; st_noreset = 0;
}
