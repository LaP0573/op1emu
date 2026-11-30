/* emulator-jit: a JIT under the block engine (core/bfin-fast.c), included at the end of bfin-fast.c.

   What it is. The block engine runs each instruction of a block through its threaded handler, which does the
   instruction and then the run loop's per-instruction steps. The JIT turns a run of consecutive instructions of a
   hot block (a "region") into ARM64 code that does the same: each instruction's own work with its fields known (the
   decoders' field extraction runs here, at compile time, with bfin-sim.c's own macros), and the per-instruction
   steps once for the region where that gives the same result. A region's code replaces the threaded handler of its
   first instruction (struct fins .h): whoever would have called that handler calls the region. Everything the JIT
   does not translate stays the threaded engine's.

   What a region keeps exact, and how:
     - the guest state stays in memory (bfin_cpu_state, the globals): native code loads and stores it as the
       decoders do, in their order; host registers between instructions hold only the clock (x19 = emu_time,
       x20 = emu_insns at the region's entry), the ring's place (x21), the leave flag a slow path sets (x22), the
       bus's tables (x23-x25) and event_next (x26), reloaded after any C call that can change them;
     - events, interrupts, the 65536th instruction and the ring: at its entry a region checks that nothing the run
       loop would do between its instructions can happen inside it: no event due before its last instruction's end
       (emu_time + the region's cycles < event_next), no 65536th instruction and the ring not wrapping
       ((emu_insns & 4095) + n < 4096), and, at its C entry, no interrupt latched (cec_pending); else it hands the
       instruction to its threaded handler (the "bail"), which does what the block engine does. A link or a loop
       turn follows region code, where only a C call can latch an interrupt or stop the emulator, and every C call
       is followed by the region's look at both (stop_flag is 0 at any handler's entry);
     - hardware loops: LB0 and LB1 are checked at the entry; an instruction at LB0 or LB1 is compiled as the loop's
       end when it was there at compile time (the region then requires it there), else the region requires that
       neither LB0 nor LB1 is at any of its instructions; no region holds a write of LB. A loop whose LT was the
       region's start turns straight to its body (the entry requires LT there; a region that may write LT reads it);
     - memory: the bus's own fast path inline (the core's page tables, the page's offset limit, the code-page test
       for a store); anything else goes to the bus's C path (bus_read32 ... bus_write8) out of line, with the state
       made exact first (PCREG, emu_time, emu_insns, the ring), so an exception, a device or a stop sees what the
       interpreter would show. After such a call the region checks that nothing it assumed changed (the clock,
       event_next, cec_pending, stop_flag, the arena's epoch, its page's count of writes); if anything did, it
       leaves after the instruction through th_slow's steps (jit_resume: th_slow itself);
     - a region ends with a branch (BRCC taken, JUMP.S, CALL/JUMP.L, RTS: TH_LAST's steps, jit_last), or by handing
       the next instruction to its handler (TH_MID's steps), or by looping to its own start (a hardware loop's turn
       or a branch back, when no event is due: the entry's checks again). A branch to a static target, and RTS, go
       through a link slot: once filled, straight to the target's region past its C entry, after the target's own
       event and ring checks (and its page's count of writes when another page, or the pc for RTS).
   Off with --no-jit, with the cycle model (--timing cpu / unit: the blocks then carry th_tm), and with any debugging
   option the block engine is off for. */

#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#include "bfin-jit-a64.h"

int emu_jit = 1;                       /* --no-jit: 0 */
extern uint32_t emu_watch_lo, emu_watch_hi;
unsigned long long jit_regions, jit_region_insns, jit_compiles, jit_fail_room, jit_fail_reach, jit_code_bytes, jit_links;
static unsigned jit_thresh = 16, jit_minrun = 2, jit_minnat = 2;   /* a region: at least minrun instructions, minnat translated */
static int jit_nodse;                  /* OP1EMU_JIT_NODSE=1: every flag stored (no dead stores left out) */
static int jit_nolink;                 /* OP1EMU_JIT_NOLINK=1: no links (every exit through C) */
static int jit_nodirect;               /* OP1EMU_JIT_NODIRECT=1: every handler called through jit_slow_call */
static unsigned long long jit_dump_hot;  /* (--self-test jitdump: the hot words compiled) */
static int jit_noloopfast;             /* OP1EMU_JIT_NOLOOPFAST=1: a loop's LT not taken as known */
/* OP1EMU_JIT_PROF=1: the regions count what they run (instructions, entries, bails) into these; off, no code for it */
static int jit_prof;
unsigned long long jit_prof_insns, jit_prof_entries, jit_prof_bails;
unsigned long long jit_prof_slow, jit_prof_calls, jit_prof_last, jit_prof_lastlink, jit_prof_resume, jit_prof_relink_miss;

/* the code buffer, close to the binary so adrp reaches its globals and functions */
#define JIT_SIZE (256u << 20)
static uint32_t *jit_buf, *jit_wp, *jit_end;
static int jit_dead;                   /* the JIT gave up (no buffer) */
static th_fn *jit_orig;                /* per arena entry: a block's first handler before counting */
static uint16_t *jit_cnt;
static uint32_t *jit_meta_c, *jit_meta_n;   /* per arena entry where a region starts: its C and n (for links) */
extern bu32 ring[4096];
extern uint64_t emu_time, emu_insns, event_next;
extern SIM_CPU cpu0;                   /* (src/emu.c: static; reached through cpu) */

static void
jit_init (void)
{
  if (jit_buf || jit_dead)
    return;
  uintptr_t near = ((uintptr_t) &emu_time & ~(uintptr_t) 0xffffff) + 0x10000000u;
  void *m = mmap ((void *) near, JIT_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (m == MAP_FAILED)
    m = mmap (0, JIT_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (m == MAP_FAILED)
    {
      jit_dead = 1;
      return;
    }
  jit_buf = jit_wp = m;
  jit_end = jit_buf + JIT_SIZE / 4;
  jit_orig = calloc (FB_ARENA, sizeof *jit_orig);
  jit_cnt = calloc (FB_ARENA, sizeof *jit_cnt);
  jit_meta_c = calloc (FB_ARENA, sizeof *jit_meta_c);
  jit_meta_n = calloc (FB_ARENA, sizeof *jit_meta_n);
  const char *e = getenv ("OP1EMU_JIT_THRESH");
  if (e) jit_thresh = atoi (e);
  e = getenv ("OP1EMU_JIT_MINRUN");
  if (e) jit_minrun = atoi (e);
  e = getenv ("OP1EMU_JIT_MINNAT");
  if (e) jit_minnat = atoi (e);
  e = getenv ("OP1EMU_JIT_PROF");
  if (e) jit_prof = atoi (e);
  e = getenv ("OP1EMU_JIT_NODSE");
  if (e) jit_nodse = atoi (e);
  e = getenv ("OP1EMU_JIT_NOLINK");
  if (e) jit_nolink = atoi (e);
  e = getenv ("OP1EMU_JIT_NODIRECT");
  if (e) jit_nodirect = atoi (e);
  e = getenv ("OP1EMU_JIT_NOLOOPFAST");
  if (e) jit_noloopfast = atoi (e);
}

/* every region made again (bfin_fast_flush: the arena flushed; nothing runs in the old code then) */
static void
jit_flush (void)
{
  jit_wp = jit_buf;
}

static int
jit_on (void)
{
  return emu_jit && !tm_cpu && emu_watch_lo == emu_watch_hi && !jit_dead;
}

/* ------------------------------------------------------------------ the runtime's C side */

static int th_count (SIM_CPU *cpu, const struct fins *x, bu32 pc);

/* the bus's own paths for a slow access: what GET_LONG ... PUT_BYTE do */
static bu32 jit_rd32 (bu32 a) { return bus_read32 (a); }
static bu32 jit_rd16 (bu32 a) { return bus_read16 (a); }
static bu32 jit_rd8 (bu32 a) { return bus_read8 (a); }
static void jit_wr32 (bu32 a, bu32 v) { bus_write32 (a, v); }
static void jit_wr16 (bu32 a, bu32 v) { bus_write16 (a, (bu16) v); }
static void jit_wr8 (bu32 a, bu32 v) { bus_write8 (a, (bu8) v); }

/* x the sentinel (the region ended at its block's end; pc the next pc): TH_MID's ring entry for it, written where
   th_slow writes it (after the events, an interrupt, the 65536th instruction and a stop; only when the PC goes on to
   pc and the block still holds), before the sentinel's th_again, which may hand the pc to the plain path without
   writing it */
static inline void
jit_mid_ring (const struct fins *x, bu32 pc)
{
  if (x->x.len == 0 && PCREG == pc && fb_epoch == x->epoch && emu_code_gen[(pc - x->off) >> 12] == x->gen)
    ring[emu_insns & 4095] = pc;
}

/* TH_LAST's steps after a region's last instruction (emu_time, emu_insns and PCREG already as after it) */
static int
jit_last (SIM_CPU *cpu, const struct fins *x, bu32 pc)
{
  if (jit_prof) jit_prof_last++;
  /* (j13) x at LB0 or LB1: a hardware loop's end in its block's middle (a branch or a handler-run instruction at LB
     is kept out of regions; no region writes LB), whose turn the interpreter takes by th_mid_lb, then th_slow: on
     in its block when the PC is pc + len (LT just after LB: the ring's next entry and the next handler, maybe the
     sentinel's), else th_again. The self-test found the first case (a stop at the plain path after it) */
  if (__builtin_expect ((pc == LBREG (0) || pc == LBREG (1)) && x->x.len, 0))     /* (not the sentinel: its pc may be LB) */
    TH_TAIL return th_slow (cpu, x, pc);
  if (__builtin_expect (emu_time >= event_next, 0))
    events_run ();
  if (__builtin_expect (cec_pending, 0))
    cec_check ();
  if (__builtin_expect ((emu_insns & 0xffff) == 0, 0))
    return 0;
  if (__builtin_expect (stop_flag, 0))
    return 2;
  jit_mid_ring (x, pc);
  TH_TAIL return th_again (cpu, x, pc);
}

/* a link slot: an exit to a static target (a branch taken, the block's end) jumps straight to the target block's
   first region when the slot holds it (entry: the region's code past its prologue; the exit checked first what
   TH_LAST checks between the instructions, and the target page's count of writes when another page) */
/* entry: the target region's code past its event and ring checks (the exit makes them with C and n, the target's
   cycles and length); dyn: the target is the PC found (RTS): filled once */
struct jslot { uint64_t entry; bu32 target, gen, dyn, C, n, pad; };

#define JIT_LINK_OFF 80               /* a region's prologue: five STPs, the bus's tables and event_next, the clock, the latch test; then its checks */
#define JIT_LINK_LB 104               /* past its event and ring checks: its LB check (a link's entry) */
#define JT_DYN 1u                      /* a link slot's target known only when the exit runs (odd: no pc is) */
static int
jit_is_region (th_fn h)
{
  return (uint32_t *) (void *) h >= jit_buf && (uint32_t *) (void *) h < jit_end;
}
static void
jit_link (struct jslot *slot, const struct fins *t)
{
  if (jit_nolink || !jit_is_region (t->h))
    return;
  if (slot->dyn ? slot->entry != 0 : PCREG != slot->target)
    {
      if (jit_prof) jit_prof_relink_miss++;
      return;
    }
  size_t ti = t - fb_arena;
  pthread_jit_write_protect_np (0);
  slot->target = PCREG;
  slot->gen = t->gen;
  slot->C = jit_meta_c[ti];
  slot->n = jit_meta_n[ti];
  slot->entry = (uintptr_t) (void *) t->h + JIT_LINK_LB;
  pthread_jit_write_protect_np (1);
  jit_links++;
}
/* jit_last with the link made on the way: th_again's steps, the slot (jit_cur_slot, set by the exit: a handler's
   signature has three arguments) filled when the block found has a region first */
static struct jslot *jit_cur_slot;
static int
jit_last_link (SIM_CPU *cpu, const struct fins *x, bu32 pc)
{
  struct jslot *slot = jit_cur_slot;
  if (jit_prof) jit_prof_lastlink++;
  if (__builtin_expect (emu_time >= event_next, 0))
    events_run ();
  if (__builtin_expect (cec_pending, 0))
    cec_check ();
  if (__builtin_expect ((emu_insns & 0xffff) == 0, 0))
    return 0;
  if (__builtin_expect (stop_flag, 0))
    return 2;
  jit_mid_ring (x, pc);
  /* (j14, Fable's second read) x at LB: a loop's end (only jloop_end's exits come here with one), whose turn the
     interpreter takes by th_mid_lb, then th_slow: after its checks, on in the block when the PC is pc + len (an
     interrupt's vector there, say), with the ring's next entry */
  if (__builtin_expect ((pc == LBREG (0) || pc == LBREG (1)) && x->x.len && PCREG == pc + x->x.len
			&& fb_epoch == x->epoch && emu_code_gen[pc >> 12] == x->gen, 0))
    {
      pc += x->x.len;
      x++;
      ring[emu_insns & 4095] = pc;
      TH_TAIL return x->h (cpu, x, pc);
    }
  if (PCREG == pc - x->off && fb_epoch == x->epoch && emu_code_gen[pc >> 12] == x->gen)
    {
      const struct fins *first = x - x->idx;
      jit_link (slot, first);
      ring[emu_insns & 4095] = PCREG;
      TH_TAIL return first->h (cpu, first, PCREG);
    }
  if (x->x.len != 8)
    {
      const struct fins *t = x->succ;
      if (t && PCREG == x->succ_pc && x->succ_epoch == fb_epoch && emu_code_gen[PCREG >> 12] == t->gen)
	{
	  jit_link (slot, t);
	  ring[emu_insns & 4095] = PCREG;
	  TH_TAIL return t->h (cpu, t, PCREG);
	}
    }
  TH_TAIL return th_dispatch (cpu, x, pc);
}

/* after instruction x at pc whose slow path changed what the region assumed (PCREG and the clock as after it):
   th_slow's steps, as TH_MID takes them then (on in the block when nothing calls for more: the ring's next entry
   and the next handler; else th_again) */
static int
jit_resume (SIM_CPU *cpu, const struct fins *x, bu32 pc)
{
  if (jit_prof) jit_prof_resume++;
  TH_TAIL return th_slow (cpu, x, pc);
}
/* after instruction x at pc run through its own handler, when its cycles were not those the region counted:
   TH_MID's steps from there (the loop's end when pc is LB0 or LB1: th_mid_lb; else PCREG, the clock by
   CYCLE_DELAY, th_slow's steps) */
static int
jit_mid (SIM_CPU *cpu, const struct fins *x, bu32 pc)
{
  if (jit_prof) jit_prof_resume++;
  if (pc == LBREG (0) || pc == LBREG (1))
    TH_TAIL return th_mid_lb (cpu, x, pc);
  PCREG = pc + x->x.len;
  emu_time += CYCLE_DELAY;
  emu_insns++;
  TH_TAIL return th_slow (cpu, x, pc);
}

/* the entry's checks failed: the ring's entry for the instruction (as the caller of a handler writes it), then the
   instruction's own threaded handler */
static int
jit_bail (SIM_CPU *cpu, const struct fins *x, bu32 pc)
{
  ring[emu_insns & 4095] = pc;
  TH_TAIL return jit_orig[x - fb_arena] (cpu, x, pc);
}

/* the slow paths' C side. A region's slow path (a memory access its fast path did not take, an instruction run
   through its own handler) calls these with its site's descriptor (struct jdesc: the instruction's pc, its index j in
   the region, the cycles of the instructions before it, the ring's entries not yet written, what the region
   assumed) and the region's registers x19-x22 as stored on the stack (struct jsave). They make the state exact
   (jit_slow_sync: the ring, PCREG, emu_time, emu_insns), do what the interpreter does (the bus's own path, the
   instruction's handler), then look whether anything the region assumed changed (jit_slow_check: xf = 1, and the
   region's clock follows a clock that moved) */
struct jdesc_c { bu32 pc, cum, j, C, epoch, page, gen, rfrom, rcount, cost, kind, pad; const bu32 *pool; const void *fn; const struct fins *fx; };
struct jsave { uint64_t t0, n0; bu32 *ring; uint64_t xf; };
static inline void
jit_slow_sync (const struct jdesc_c *d, struct jsave *s)
{
  if (jit_prof) { if (d->kind == 0 && !d->fn) jit_prof_slow++; else jit_prof_calls++; }
  for (bu32 k = 0; k < d->rcount; k++)
    s->ring[d->rfrom + k] = d->pool[d->rfrom + k];
  PCREG = d->pc;
  emu_time = s->t0 + d->cum;
  emu_insns = s->n0 + d->j;
}
static inline void
jit_slow_check (const struct jdesc_c *d, struct jsave *s)
{
  uint64_t t = emu_time, n = emu_insns;
  if (t != s->t0 + d->cum)
    s->xf = 1;
  s->t0 = t - d->cum;
  if (n != s->n0 + d->j)
    s->xf = 1;
  s->n0 = n - d->j;
  if (s->t0 + d->C >= event_next)
    s->xf = 1;
  if (cec_pending || stop_flag)
    s->xf = 1;
  if (fb_epoch != d->epoch)
    s->xf = 1;
  if (emu_code_gen[d->page] != d->gen)
    s->xf = 1;
  if (!emu_page_x[d->page])             /* (j11: the CPLBs no longer let the core fetch from the page: th_uncached_mid's
					   IFETCH would fault at the next 8-byte form; the threaded engine takes it) */
    s->xf = 1;
}
static bu32 jit_slow_rd32 (bu32 a, const struct jdesc_c *d, struct jsave *s) { jit_slow_sync (d, s); bu32 v = bus_read32 (a); jit_slow_check (d, s); return v; }
static bu32 jit_slow_rd16 (bu32 a, const struct jdesc_c *d, struct jsave *s) { jit_slow_sync (d, s); bu32 v = bus_read16 (a); jit_slow_check (d, s); return v; }
static bu32 jit_slow_rd8 (bu32 a, const struct jdesc_c *d, struct jsave *s) { jit_slow_sync (d, s); bu32 v = bus_read8 (a); jit_slow_check (d, s); return v; }
static bu32 jit_slow_wr32 (bu32 a, bu32 v, const struct jdesc_c *d, struct jsave *s) { jit_slow_sync (d, s); bus_write32 (a, v); jit_slow_check (d, s); return 0; }
static bu32 jit_slow_wr16 (bu32 a, bu32 v, const struct jdesc_c *d, struct jsave *s) { jit_slow_sync (d, s); bus_write16 (a, (bu16) v); jit_slow_check (d, s); return 0; }
static bu32 jit_slow_wr8 (bu32 a, bu32 v, const struct jdesc_c *d, struct jsave *s) { jit_slow_sync (d, s); bus_write8 (a, (bu8) v); jit_slow_check (d, s); return 0; }
/* an instruction through its own plain handler (kind 0, a decoder that may touch memory or a device; 2, one that
   cannot: no check after it), or interp_insn_bfin (1, an 8-byte Blackfin+ form): 1 when its cycles are not the
   region's count (it then leaves with CYCLE_DELAY) */
static int
jit_slow_call (const struct jdesc_c *d, struct jsave *s)
{
  jit_slow_sync (d, s);
  if (d->kind == 1)
    interp_insn_bfin (cpu, d->pc);
  else
    ((fh_fn) d->fn) (cpu, d->fx, d->pc);
  if (d->kind != 2)
    jit_slow_check (d, s);
  return CYCLE_DELAY != d->cost;
}

/* the decoders' own shift and rotate helpers, for the translated shifts (32 bits: they only set flags, cannot raise) */
static bu32 jh_lshift (bu32 v, int cnt, int sat, int ovf) { return lshift (cpu, v, cnt, 32, sat, ovf); }
static bu32 jh_ashiftrt (bu32 v, int cnt) { return ashiftrt (cpu, v, cnt, 32); }
static bu32 jh_lshiftrt (bu32 v, int cnt) { return lshiftrt (cpu, v, cnt, 32); }
/* dsp32shiftimm sop 3 sopcde 2's rotate: rot32 through CC, CC written when the shift is not 0 (the decoder's lines) */
static bu32 jh_rot32 (bu32 v, int shift) { bu32 cc = CCREG; bu32 r = rot32 (v, shift, &cc); if (shift) SET_CCREG (cc); return r; }

/* ------------------------------------------------------------------ the compiler */

/* host registers in region code: x0 the core's state (cpu); x19 emu_time and x20 emu_insns at the region's entry,
   x21 &ring[emu_insns & 4095] at the entry, x22 "leave after this instruction" (set by a slow path): callee-saved,
   so C calls keep them (the region saves the caller's at its entry and puts them back at every exit); x4-x8 and
   x12-x15 a translation's own temporaries; x9-x11 and x16 the memory paths' and the flags' (never live across
   anything) */
#define R_CPU 0
#define R_T0 19
#define R_N0 20
#define R_RING 21
#define R_XF 22
#define R_PR 23                 /* emu_page_r, emu_page_w, emu_code_page: the bus's tables, loaded at the region's */
#define R_PW 24                 /* entry and again after any C call (a CPLB write can change them) */
#define R_CP 25
#define R_EV 26                 /* event_next (only C changes it: loaded with the tables, after any C call but a pure one) */
#define TA 4
#define TB 5
#define TC 6
#define TD 7
#define TE 8
#define TF 12
#define TG 13
#define S9 9
#define S10 10
#define S11 11
#define S16 16

#define JMAXLAB 1024
#define JMAXFIX 4096
#define JHOT 16384
#define JCOLD 32768
enum { FX_B, FX_BCOND, FX_CBZ, FX_CBNZ, FX_CBZX, FX_TBZ, FX_TBNZ, FX_ADR, FX_LDRLIT, FX_ADRP_ADD, FX_ADRP_LDST, FX_ABS64 };
typedef struct jfix { uint8_t cold, kind, a, b; uint32_t at; uint64_t target; int label; } jfix;
typedef struct jctx
{
  a64buf hot, cold, *cur;
  uint32_t hotw[JHOT], coldw[JCOLD];
  struct { int cold; int at; } lab[JMAXLAB];
  int nlab;
  jfix fix[JMAXFIX];
  int nfix;
  int fail;
  /* the region */
  struct fins *f;               /* the block's first entry */
  int k0, n;                    /* f[k0 .. k0 + n - 1] */
  bu32 pcs[FB_MAXN + 1];        /* each instruction's pc, and the one after the last */
  bu32 cost[FB_MAXN];           /* each instruction's cycles when it goes on (a branch: not taken) */
  int lbat[2];                  /* the region's index where LB0 / LB1 was at compile time, or -1 */
  bu32 lb[2];                   /* LB0, LB1 at compile time */
  int ltat[2];                  /* 1: loop l's LT was the region's start at compile time (the entry then requires it) */
  int has8;                     /* 1: an 8-byte Blackfin+ form translated (the entry then tests the page's fetch) */
  bu32 C;                       /* the cycles the entry's event check covers */
  bu32 gen, epoch, page;
  /* the instruction being translated */
  int j;
  bu32 pc, cum;                 /* its pc; the cycles of the region's instructions before it */
  int slow;                     /* it has a slow path: test x22 at its end */
  int ringw;                    /* the ring's entries the hot path has written: the region's first .. ringw - 1 */
  int L_pool;                   /* the pcs (pcs[0 .. n]) as words, in the cold code: the ring's entries copied from there */
  /* the slow paths' descriptors (struct jdesc), written after the pool */
  struct jdesc { bu32 pc, cum, j, C, epoch, page, gen, rfrom, rcount, cost, kind, pad; uint64_t pool, fn, fx; } desc[256];
  int L_desc[256], ndesc;
  bu32 slot_target[64];         /* the link slots (struct jslot), written after the descriptors */
  int L_slot[64], nslot;
  uint64_t lit[64];             /* 64-bit constants, loaded pc-relative */
  int L_lit[64], nlit;
  uint32_t need[FB_MAXN];       /* per instruction: the flags whose stores are needed (jt_need) */
  uint32_t needc;               /* the current instruction's */
  int mi;                       /* a multi-issue instruction: register writes queued to its end */
  int nq;
  struct { uint32_t off; int reg; } q[6];
  int L_entry, L_link, L_rp, L_body;
} jctx;

static int jlabel (jctx *J) { if (J->nlab >= JMAXLAB) { J->fail = 1; return 0; } J->lab[J->nlab].at = -1; return J->nlab++; }
static void jbind (jctx *J, int L) { J->lab[L].cold = J->cur == &J->cold; J->lab[L].at = J->cur->p - J->cur->start; }
static void jfixup (jctx *J, int kind, int label, uint64_t target, int a, int b)
{
  if (J->nfix >= JMAXFIX) { J->fail = 1; return; }
  jfix *x = &J->fix[J->nfix++];
  x->cold = J->cur == &J->cold;
  x->at = J->cur->p - J->cur->start;
  x->kind = kind; x->label = label; x->target = target; x->a = a; x->b = b;
}
#define E (J->cur)
static void jlogi (jctx *J, int op, int sf, int rd, int rn, uint64_t v) { if (!a64_logi (J->cur, op, sf, rd, rn, v)) J->fail = 1; }
static void jb (jctx *J, int L) { jfixup (J, FX_B, L, 0, 0, 0); a64_w (E, 0); }
static void jbc (jctx *J, int cond, int L) { jfixup (J, FX_BCOND, L, 0, cond, 0); a64_w (E, 0); }
static void jcbz (jctx *J, int r, int L) { jfixup (J, FX_CBZ, L, 0, r, 0); a64_w (E, 0); }
static void jcbnz (jctx *J, int r, int L) { jfixup (J, FX_CBNZ, L, 0, r, 0); a64_w (E, 0); }
static void jcbzx (jctx *J, int r, int L) { jfixup (J, FX_CBZX, L, 0, r, 0); a64_w (E, 0); }
/* Xr = the address (adrp + add) */
static void jaddr (jctx *J, int r, const void *p) { jfixup (J, FX_ADRP_ADD, -1, (uintptr_t) p, r, 0); a64_w (E, 0); a64_w (E, 0); }
/* a load or store of a global (adrp x16 + the access at its low 12 bits); op: A64_LDRW ... */
static void jglob (jctx *J, int op, int rt, const void *p) { jfixup (J, FX_ADRP_LDST, -1, (uintptr_t) p, op, rt); a64_w (E, 0); a64_w (E, 0); }
/* Xr = the pool's address + addend (ADR) */
static void jadr (jctx *J, int r, int L, uint32_t addend) { jfixup (J, FX_ADR, L, addend, r, 0); a64_w (E, 0); }
/* Xr = a 64-bit constant, from the region's literals (LDR literal) */
static void
jlit (jctx *J, int r, uint64_t v)
{
  int i;
  for (i = 0; i < J->nlit; i++)
    if (J->lit[i] == v)
      break;
  if (i == J->nlit)
    {
      if (J->nlit >= 64) { a64_movx (J->cur, r, v); return; }
      J->lit[i] = v;
      J->L_lit[i] = jlabel (J);
      J->nlit++;
    }
  jfixup (J, FX_LDRLIT, J->L_lit[i], 0, r, 0);
  a64_w (J->cur, 0);
}
static void jcold (jctx *J) { J->cur = &J->cold; }
static void jhot (jctx *J) { J->cur = &J->hot; }

#define SOFF(field) ((uint32_t) offsetof (struct bfin_cpu_state, field))
#define DOFF(r) (SOFF (dpregs) + 4 * (r))
#define POFF(r) (SOFF (dpregs) + 4 * (8 + (r)))
/* the ASTAT flags a region tracks for its dead stores: a store of one is left out when a later instruction of the
   region writes it again before anything can see it (jt_need) */
enum { F_CC = 1, F_AZ = 2, F_AN = 4, F_AC0 = 8, F_AC0C = 16, F_V = 32, F_VC = 64, F_VS = 128, F_VI = 256, F_ALL = 511 };
static uint32_t
jflag_bit (uint32_t off)
{
  if (off == SOFF (cc)) return F_CC;
  if (off == SOFF (az)) return F_AZ;
  if (off == SOFF (an)) return F_AN;
  if (off == SOFF (ac0)) return F_AC0;
  if (off == SOFF (ac0_copy)) return F_AC0C;
  if (off == SOFF (v)) return F_V;
  if (off == SOFF (v_copy)) return F_VC;
  if (off == SOFF (vs)) return F_VS;
  if (off == SOFF (v_internal)) return F_VI;
  return 0;
}
static int jdead (jctx *J, uint32_t off) { uint32_t b = jflag_bit (off); return b && !(J->needc & b); }
static void ldw (jctx *J, int rt, uint32_t off) { a64_ldst (E, A64_LDRW, rt, R_CPU, off); }
static void stw (jctx *J, int rt, uint32_t off) { if (!jdead (J, off)) a64_ldst (E, A64_STRW, rt, R_CPU, off); }
/* a flag (a bu32 of 0 or 1) from a condition of the host's NZCV */
static void stflag (jctx *J, int cond, uint32_t off) { if (jdead (J, off)) return; a64_cset (E, S9, cond); stw (J, S9, off); }
/* SET_ASTATREG (ac0, ...) and (v, ...) also set their copies */
static void stflag2 (jctx *J, int cond, uint32_t off, uint32_t off2)
{ if (jdead (J, off) && jdead (J, off2)) return; a64_cset (E, S9, cond); stw (J, S9, off); stw (J, S9, off2); }
static void stzero (jctx *J, uint32_t off) { stw (J, A64_ZR, off); }   /* (stw leaves out a dead flag) */
/* SET_xREG: a register written at once, or, in a multi-issue instruction, queued to its end (bfin-sim.h's queue:
   every slot reads the registers as they were before the instruction) in one of the queue's registers */
static const int jq_regs[6] = { 12, 13, 14, 15, 7, 8 };
static void
jset (jctx *J, int reg, uint32_t off)
{
  if (!J->mi)
    {
      stw (J, reg, off);
      return;
    }
  if (J->nq >= 6)
    {
      J->fail = 1;
      return;
    }
  int q = jq_regs[J->nq];
  a64_mov (E, 0, q, reg);
  J->q[J->nq].off = off;
  J->q[J->nq].reg = q;
  J->nq++;
}
/* the queue's registers in use: live across a slot's memory access */
static uint32_t
jlive (jctx *J)
{
  uint32_t m = 0;
  for (int i = 0; i < J->nq; i++)
    m |= 1u << J->q[i].reg;
  return m;
}

/* the offset in bfin_cpu_state of register grp/reg as get_allreg finds it, for the groups the JIT moves (D, P,
   I, M, B, L); -1 for any other */
static int
jreg_off (int grp, int reg)
{
  int fullreg = (grp << 3) | reg;
  switch (fullreg >> 2)
    {
    case 0: case 1: return DOFF (reg);
    case 2: case 3: return POFF (reg);
    case 4: return SOFF (iregs) + 4 * (reg & 3);
    case 5: return SOFF (mregs) + 4 * (reg & 3);
    case 6: return SOFF (bregs) + 4 * (reg & 3);
    case 7: return SOFF (lregs) + 4 * (reg & 3);
    }
  return -1;
}

/* (OP1EMU_JIT_PROF) *ctr += k, with x16, x9 */
static void
jprof (jctx *J, unsigned long long *ctr, int k)
{
  if (!jit_prof)
    return;
  jglob (J, A64_LDRX, S9, ctr);
  a64_addi (E, 1, S9, S9, k, 0);
  jglob (J, A64_STRX, S9, ctr);
}

/* the ring's entries of the region's instructions from .. to (each instruction's pc at ring[emu_insns & 4095] as the
   run loop writes it before the instruction runs), copied from the pool of pcs: what the instructions run so far
   have written, before anything can look (a C call) and at every exit. The entry's check keeps the ring from
   wrapping inside the region, so the entries are x21[0 ..] */
static void
jring (jctx *J, int from, int to)
{
  int c = to - from + 1;
  if (c <= 0)
    return;
  jadr (J, S9, J->L_pool, 4 * from);
  a64_addi (E, 1, S10, R_RING, 4 * from, 0);
  uint32_t off = 0;
  for (; c >= 8; c -= 8, off += 32)
    {
      a64_ldpq (E, 0, 1, S9, off);
      a64_stpq (E, 0, 1, S10, off);
    }
  if (c >= 4) { a64_ldrq (E, 0, S9, off); a64_strq (E, 0, S10, off); off += 16; c -= 4; }
  if (c >= 2) { a64_ldrd (E, 0, S9, off); a64_strd (E, 0, S10, off); off += 8; c -= 2; }
  if (c) { a64_ldrs (E, 0, S9, off); a64_strs (E, 0, S10, off); }
}

/* a call from region code: the live temporaries (mask of x4..x15) and the frame (x29, x30: the chain's return
   address) kept on the stack. args: x0 <- a0, x1 <- a1 (registers, or -1). The result (x0) is left in x11
   (jcheck_after_call keeps x11); x0 is the cpu again after jcheck_after_call (or jcpu) */
static void
jcall (jctx *J, const void *fn, int a0, int a1, uint32_t live)
{
  int regs[16], n = 0;
  for (int r = 4; r <= 15; r++)
    if (live & (1u << r))
      regs[n++] = r;
  if (n & 1)
    regs[n++] = A64_ZR;              /* (a pair's filler: stores XZR, loads into XZR) */
  int frame = 16 + 8 * n;
  /* (no pair at all: the frame alone) */
  frame = (frame + 15) & ~15;
  a64_stpx_pre (E, 29, 30, A64_SP, -frame);
  for (int i = 0; i < n; i += 2)
    a64_stpx (E, regs[i], regs[i + 1], A64_SP, 16 + 8 * i);
  a64_addi (E, 1, 29, A64_SP, 0, 0);    /* mov x29, sp */
  /* the arguments: a1 first when a0 is x1's register would be clobbered */
  if (a1 >= 0 && a0 == 1)
    { J->fail = 1; return; }
  if (a0 >= 0 && a0 != 0) a64_mov (E, 0, 0, a0);
  if (a1 >= 0 && a1 != 1) a64_mov (E, 0, 1, a1);
  jaddr (J, S16, fn);
  a64_blr (E, S16);
  a64_mov (E, 1, S11, 0);
  for (int i = 0; i < n; i += 2)
    a64_ldpx (E, regs[i], regs[i + 1], A64_SP, 16 + 8 * i);
  a64_ldpx_post (E, 29, 30, A64_SP, frame);
}

/* a slow path's descriptor for the current instruction (jit_slow_sync's ring entries: those the hot path has not
   written, to the instruction's own) */
static int
jdesc (jctx *J, int kind, const void *fn, const struct fins *fx)
{
  if (J->ndesc >= 256)
    {
      J->fail = 1;
      return 0;
    }
  int i = J->ndesc++;
  struct jdesc *d = &J->desc[i];
  memset (d, 0, sizeof *d);
  d->pc = J->pc; d->cum = J->cum; d->j = J->j; d->C = J->C; d->epoch = J->epoch; d->page = J->page; d->gen = J->gen;
  d->rfrom = J->ringw; d->rcount = J->j + 1 > J->ringw ? J->j + 1 - J->ringw : 0;
  d->cost = J->cost[J->j]; d->kind = kind; d->fn = (uintptr_t) fn; d->fx = (uintptr_t) fx;
  J->L_desc[i] = jlabel (J);
  return i;
}
/* the bus's tables into x23-x25 (emu_page_r and emu_page_w change with the CPLBs and the core's mode) */
static void
jtables (jctx *J)
{
  jglob (J, A64_LDRX, R_PR, &emu_page_r);
  jglob (J, A64_LDRX, R_PW, &emu_page_w);
  jglob (J, A64_LDRX, R_CP, &emu_code_page);
  jglob (J, A64_LDRX, R_EV, &event_next);
}

/* a call of a slow path's C side: fn (args..., desc, save) with args from registers a0, a1 (or -1); the live
   temporaries kept on the stack, x19-x22 stored for it (struct jsave) and loaded back after (it may move the clock,
   set xf). The result is left in w11; x0 is the cpu again. */
static void
jslow (jctx *J, const void *fn, int a0, int a1, int di, uint32_t live)
{
  int regs[16], n = 0;
  for (int r = 4; r <= 15; r++)
    if (live & (1u << r))
      regs[n++] = r;
  if (n & 1)
    regs[n++] = A64_ZR;
  if (n)
    {
      a64_subi (E, 1, A64_SP, A64_SP, 8 * n, 0);
      for (int i = 0; i < n; i += 2)
	a64_stpx (E, regs[i], regs[i + 1], A64_SP, 8 * i);
    }
  a64_stpx_pre (E, 19, 20, A64_SP, -32);
  a64_stpx (E, 21, 22, A64_SP, 16);
  int an = 0;
  if (a0 >= 0) a64_mov (E, 0, an++, a0);
  if (a1 >= 0) a64_mov (E, 0, an++, a1);
  jadr (J, an, J->L_desc[di], 0);
  a64_addi (E, 1, an + 1, A64_SP, 0, 0);       /* mov x(an+1), sp: the jsave */
  jaddr (J, S16, fn);
  a64_blr (E, S16);
  a64_ldpx (E, 21, 22, A64_SP, 16);
  a64_ldpx_post (E, 19, 20, A64_SP, 32);
  a64_mov (E, 0, S11, 0);
  if (n)
    {
      for (int i = 0; i < n; i += 2)
	a64_ldpx (E, regs[i], regs[i + 1], A64_SP, 8 * i);
      a64_addi (E, 1, A64_SP, A64_SP, 8 * n, 0);
    }
  jlit (J, R_CPU, (uintptr_t) cpu);
  jtables (J);
}

/* a call of a pure C helper (no state to make exact: it cannot raise, reach memory or a device, or read the
   clock): fn (w0 = ra, w1..w3 = constants); the live temporaries kept; the result in w11, x0 the cpu again */
static void
jhelper (jctx *J, const void *fn, int ra, int nimm, int32_t i1, int32_t i2, int32_t i3, uint32_t live)
{
  int regs[16], n = 0;
  for (int r = 4; r <= 15; r++)
    if (live & (1u << r))
      regs[n++] = r;
  if (n & 1)
    regs[n++] = A64_ZR;
  if (n)
    {
      a64_subi (E, 1, A64_SP, A64_SP, 8 * n, 0);
      for (int i = 0; i < n; i += 2)
	a64_stpx (E, regs[i], regs[i + 1], A64_SP, 8 * i);
    }
  a64_mov (E, 0, 0, ra);
  if (nimm >= 1) a64_movw (E, 1, (bu32) i1);
  if (nimm >= 2) a64_movw (E, 2, (bu32) i2);
  if (nimm >= 3) a64_movw (E, 3, (bu32) i3);
  jaddr (J, S16, fn);
  a64_blr (E, S16);
  a64_mov (E, 0, S11, 0);
  if (n)
    {
      for (int i = 0; i < n; i += 2)
	a64_ldpx (E, regs[i], regs[i + 1], A64_SP, 8 * i);
      a64_addi (E, 1, A64_SP, A64_SP, 8 * n, 0);
    }
  jlit (J, R_CPU, (uintptr_t) cpu);
}

/* the memory paths. A load: Wd = [Wa] of size 1, 2 or 4, sign-extended when sx. live: the temporaries the
   instruction still needs after the access. The fast path is the bus's (src/emu_bus.h): the page from the core's
   read table, the access inside the page; the slow path calls the bus's C path with the state exact. */
static void
jload (jctx *J, int size, int sx, int rd, int ra, uint32_t live)
{
  int L_slow = jlabel (J), L_back = jlabel (J);
  a64_lsri (E, 0, S9, ra, 12);
  a64_ldstrs (E, A64_LDRX, S16, R_PR, S9);
  jlogi (J, 0, 0, S10, ra, 0xfff);
  if (size > 1)
    {
      a64_subsi (E, 0, A64_ZR, S10, 0x1000 - size);
      jbc (J, A64_HI, L_slow);
    }
  jcbzx (J, S16, L_slow);
  int op = size == 4 ? A64_LDRW : size == 2 ? (sx ? A64_LDRSHW : A64_LDRH) : (sx ? A64_LDRSBW : A64_LDRB);
  a64_ldstr (E, op, rd, S16, S10);
  jbind (J, L_back);
  /* the slow path */
  jcold (J);
  jbind (J, L_slow);
  int di = jdesc (J, 0, 0, 0);
  jslow (J, size == 4 ? (void *) jit_slow_rd32 : size == 2 ? (void *) jit_slow_rd16 : (void *) jit_slow_rd8, ra, -1, di, live);
  if (size == 2 && sx) a64_sxth (E, rd, S11);
  else if (size == 1 && sx) a64_sxtb (E, rd, S11);
  else a64_mov (E, 0, rd, S11);
  jb (J, L_back);
  jhot (J);
  J->slow = 1;
}

/* a store: [Wa] = Wv (size 1, 2, 4). A page that holds decoded instructions goes to the slow path (the bus counts
   the page's writes there) */
static void
jstore (jctx *J, int size, int ra, int rv, uint32_t live)
{
  int L_slow = jlabel (J), L_back = jlabel (J);
  a64_lsri (E, 0, S9, ra, 12);
  a64_ldstr (E, A64_LDRB, S10, R_CP, S9);
  jcbnz (J, S10, L_slow);
  a64_ldstrs (E, A64_LDRX, S16, R_PW, S9);
  jlogi (J, 0, 0, S10, ra, 0xfff);
  if (size > 1)
    {
      a64_subsi (E, 0, A64_ZR, S10, 0x1000 - size);
      jbc (J, A64_HI, L_slow);
    }
  jcbzx (J, S16, L_slow);
  a64_ldstr (E, size == 4 ? A64_STRW : size == 2 ? A64_STRH : A64_STRB, rv, S16, S10);
  jbind (J, L_back);
  jcold (J);
  jbind (J, L_slow);
  int di = jdesc (J, 0, 0, 0);
  jslow (J, size == 4 ? (void *) jit_slow_wr32 : size == 2 ? (void *) jit_slow_wr16 : (void *) jit_slow_wr8, ra, rv, di, live);
  jb (J, L_back);
  jhot (J);
  J->slow = 1;
}

/* the caller's x19-x26 and x29, x30 (the chain's return address: region code calls C with BLR) back, as the
   region's entry saved them, before every exit */
static void
jrestore (jctx *J)
{
  a64_ldpx (E, 29, 30, A64_SP, 64);
  a64_ldpx (E, 25, 26, A64_SP, 48);
  a64_ldpx (E, 23, 24, A64_SP, 32);
  a64_ldpx (E, 21, 22, A64_SP, 16);
  a64_ldpx_post (E, 19, 20, A64_SP, 80);
}

/* the exits. Before any of them the instruction j is done. jexit_regs: emu_time and emu_insns as after it into x12,
   x13; jexit_clock: those, and into the globals. (Region code keeps the clock in x19, x20 from its entry; the globals
   are written before any C call and on the way out; a link or a loop back carries x19, x20 on) */
static void
jexit_regs (jctx *J, bu32 d)
{
  a64_addi (E, 1, 12, R_T0, J->cum + d, 0);
  a64_addi (E, 1, 13, R_N0, J->j + 1, 0);
}
static void
jexit_clock (jctx *J, bu32 d)
{
  jexit_regs (J, d);
  jglob (J, A64_STRX, 12, &emu_time);
  jglob (J, A64_STRX, 13, &emu_insns);
}
/* TH_LAST's steps after instruction j (emu_time and emu_insns as after it in x12, x13, not yet in the globals): the
   ring's entries to j, PCREG (target: a static pc; JT_DYN: the pc is in w14; 0: PCREG already written), then
   jit_last (cpu, &f[xi], xpc). With a target (but 0), through a link slot: straight to the target's region when
   the slot holds it, it is not the 65536th instruction, and the target's own entry checks pass (no event before
   its end: C, its ring not wrapping: n; from the slot): x19, x20 the clock as after this instruction, the target's
   ring entry written, the target entered at its LB check. Else jit_last_link, which fills the slot */
static void
jexit_to (jctx *J, int xi, bu32 xpc, bu32 target)
{
  jprof (J, &jit_prof_insns, J->j + 1);
  jring (J, J->ringw, J->j);
  int L_c = jlabel (J), si = -1;
  if (target && J->nslot < 64)
    {
      si = J->nslot++;
      J->slot_target[si] = target;
      J->L_slot[si] = jlabel (J);
      jlogi (J, 3, 0, A64_ZR, 13, 0xffff);     /* the 65536th instruction */
      jbc (J, A64_EQ, L_c);
      jadr (J, S9, J->L_slot[si], 0);
      /* the target's entry checks first (an empty slot's C and n are 0: they pass, then the empty entry sends to C):
	 emu_time + C < event_next, (emu_insns & 4095) + n <= 4095. (event_next through x16: before x16 holds the
	 entry) */
      a64_ldpw (E, S10, S11, S9, 20);
      a64_addr (E, 1, S10, 12, S10, 0);
      a64_subsr (E, 1, A64_ZR, S10, R_EV);
      jbc (J, A64_HS, L_c);
      jlogi (J, 0, 0, S10, 13, 4095);
      a64_addr (E, 0, S10, S10, S11, 0);
      a64_subsi (E, 0, A64_ZR, S10, 4095);
      jbc (J, A64_HI, L_c);
      a64_ldst (E, A64_LDRX, S16, S9, 0);
      jcbzx (J, S16, L_c);
      int rt = 14;                              /* the target pc */
      if (target == JT_DYN)
	{
	  /* the PC (w14) the one the slot was filled for; its page's count of writes as then */
	  a64_ldst (E, A64_LDRW, S10, S9, 8);
	  a64_subsr (E, 0, A64_ZR, S10, rt);
	  jbc (J, A64_NE, L_c);
	  a64_ldst (E, A64_LDRW, S10, S9, 12);
	  jlit (J, S11, (uintptr_t) emu_code_gen);
	  a64_lsri (E, 0, 15, rt, 12);
	  a64_ldstrs (E, A64_LDRW, S11, S11, 15);
	  a64_subsr (E, 0, A64_ZR, S10, S11);
	  jbc (J, A64_NE, L_c);
	}
      else
	{
	  if ((target >> 12) != J->page)
	    {
	      a64_ldst (E, A64_LDRW, S10, S9, 12);
	      jlit (J, S11, (uintptr_t) &emu_code_gen[target >> 12]);
	      a64_ldst (E, A64_LDRW, S11, S11, 0);
	      a64_subsr (E, 0, A64_ZR, S10, S11);
	      jbc (J, A64_NE, L_c);
	    }
	  a64_movw (E, rt, target);
	}
      /* the target's ring entry, as th_again writes it before its handler (the entry checked keeps it in place) */
      a64_ldst (E, A64_STRW, rt, R_RING, 4 * (J->j + 1));
      a64_mov (E, 1, R_T0, 12);
      a64_mov (E, 1, R_N0, 13);
      a64_br (E, S16);
    }
  jbind (J, L_c);
  if (target == JT_DYN)
    stw (J, 14, SOFF (pc));
  else if (target)
    {
      a64_movw (E, 14, target);
      stw (J, 14, SOFF (pc));
    }
  jglob (J, A64_STRX, 12, &emu_time);
  jglob (J, A64_STRX, 13, &emu_insns);
  jlit (J, 1, (uintptr_t) &J->f[xi]);
  a64_movw (E, 2, xpc);
  if (si >= 0)
    {
      jadr (J, S9, J->L_slot[si], 0);
      jglob (J, A64_STRX, S9, &jit_cur_slot);
      jaddr (J, S16, (const void *) jit_last_link);
    }
  else
    jaddr (J, S16, (const void *) jit_last);
  jrestore (J);
  a64_br (E, S16);
}
static void
jexit_last (jctx *J)
{
  jexit_to (J, J->k0 + J->j, J->pc, 0);
}
/* a branch taken to `target` (a static pc; 0: PCREG written, a loop's LT), d its cycles: a loop back into the
   region when the target is its start (no event due before the region's end, not the 65536th instruction, the
   ring not wrapping: the entry's checks, made here; LB as at the entry: no write of it inside a region; the
   ring's entries of this turn and the next turn's first, as th_again writes it; x19, x20 carried on), else
   TH_LAST's steps */
static void
jexit_taken (jctx *J, bu32 d, int loopable, bu32 target)
{
  jexit_regs (J, d);
  if (loopable)
    {
      int L_last = jlabel (J);
      a64_addi (E, 1, S10, 12, J->C, 0);
      a64_subsr (E, 1, A64_ZR, S10, R_EV);
      jbc (J, A64_HS, L_last);
      jlogi (J, 3, 0, A64_ZR, 13, 0xffff);
      jbc (J, A64_EQ, L_last);
      jlogi (J, 0, 0, S10, 13, 4095);
      a64_subsi (E, 0, A64_ZR, S10, 4095 - J->n);
      jbc (J, A64_HI, L_last);
      jprof (J, &jit_prof_insns, J->j + 1);
      jring (J, J->ringw, J->j);
      a64_mov (E, 1, R_T0, 12);
      a64_mov (E, 1, R_N0, 13);
      if (loopable == 2)
	{
	  /* the ring's place moves on by the turn's instructions (no wrap: (emu_insns & 4095) + n <= 4095 held at the
	     turn's start and was tested again above), the next turn's first entry; x22 is 0 here (else it left) */
	  a64_addi (E, 1, R_RING, R_RING, 4 * (J->j + 1), 0);
	  a64_movw (E, S11, J->pcs[0]);
	  a64_ldst (E, A64_STRW, S11, R_RING, 0);
	  jb (J, J->L_body);
	}
      else
	{
	  jaddr (J, S9, ring);
	  jlogi (J, 0, 0, S10, 13, 4095);
	  a64_movw (E, S11, J->pcs[0]);
	  a64_ldstrs (E, A64_STRW, S11, S9, S10);
	  jb (J, J->L_rp);
	}
      jbind (J, L_last);
    }
  jexit_to (J, J->k0 + J->j, J->pc, target);
}

/* the handover: the region's instructions all done, instruction k0 + n (in its block, maybe the sentinel) next, by
   TH_MID's steps: PCREG, the clock, the ring's entries (the next one's too), then its handler */
static void
jexit_handover (jctx *J)
{
  bu32 pc = J->pcs[J->n];
  if (J->f[J->k0 + J->n].x.len == 0 && J->n >= 1)
    {
      /* the block's end (its sentinel next: th_again's steps for the instruction after the last): as a branch to
         the next pc, through a link slot */
      J->j = J->n - 1;
      J->cum -= J->cost[J->j];
      /* (TH_MID's ring entry for the next pc: a link writes it after the target's checks, jit_last / jit_last_link
	 after theirs, as th_slow does: jit_mid_ring) */
      jexit_regs (J, J->cost[J->j]);
      jexit_to (J, J->k0 + J->n, pc, pc);
      return;
    }
  jprof (J, &jit_prof_insns, J->n);
  jring (J, J->ringw, J->n);
  a64_movw (E, 2, pc);
  stw (J, 2, SOFF (pc));
  a64_addi (E, 1, S9, R_T0, J->cum, 0);
  jglob (J, A64_STRX, S9, &emu_time);
  a64_addi (E, 1, S10, R_N0, J->n, 0);
  jglob (J, A64_STRX, S10, &emu_insns);
  jlit (J, 1, (uintptr_t) &J->f[J->k0 + J->n]);
  a64_ldst (E, A64_LDRX, S16, 1, offsetof (struct fins, h));
  jrestore (J);
  a64_br (E, S16);
}

/* after instruction j when a slow path set x22: the ring, PCREG (when not written), the clock, th_slow's steps */
static void
jexit_side (jctx *J, bu32 next_pc, int pc_written)
{
  jring (J, J->ringw, J->j);
  if (!pc_written)
    {
      a64_movw (E, S9, next_pc);
      stw (J, S9, SOFF (pc));
    }
  jexit_clock (J, J->cost[J->j]);
  jprof (J, &jit_prof_insns, J->j + 1);
  jlit (J, 1, (uintptr_t) &J->f[J->k0 + J->j]);
  a64_movw (E, 2, J->pc);
  jaddr (J, S16, (const void *) jit_resume);
  jrestore (J);
  a64_br (E, S16);
}

/* ------------------------------------------------------------------ the translations

   jt_can (x): the instruction (decoded form x) has a translation; jt_emit (J, x) emits it (instruction J->j at
   J->pc). Each mirrors its decoder in core/bfin-sim.c: the same fields (the same macros), the same order of memory
   accesses and register writes (an exception in a slow path leaves what the decoder would have left). Forms a
   decoder refuses (illegal_instruction) are not translated. kind: what the instruction is to the region. */
enum { JK_NO, JK_MID, JK_BRCC, JK_TERM, JK_CALL };


/* the 32-bit DSP forms translated (as an instruction alone, or as slot 0 of a multi-issue instruction): dsp32alu
   aopcde 4 aop 0 / 1 (add32 / sub32, s saturating), aopcde 7 aop 0 / 1 (max32 / min32, s 0); the 32-bit multiply
   R = R * R with MM set, P clear, not mixed, mode 1 (T: fractional, signed, truncated) or 3 (IS NS: integer, signed,
   no saturation). Their register writes: *wr (an offset) */
static int
jt_dsp_ok (int d, bu16 iw0, bu16 iw1, uint32_t *wr)
{
  if (d == D_dsp32alu)
    {
      int s = (iw1 >> DSP32Alu_s_bits) & DSP32Alu_s_mask, x = (iw1 >> DSP32Alu_x_bits) & DSP32Alu_x_mask;
      int aop = (iw1 >> DSP32Alu_aop_bits) & DSP32Alu_aop_mask, HL = (iw0 >> (DSP32Alu_HL_bits - 16)) & DSP32Alu_HL_mask;
      int aopcde = (iw0 >> (DSP32Alu_aopcde_bits - 16)) & DSP32Alu_aopcde_mask;
      int dst0 = (iw1 >> DSP32Alu_dst0_bits) & DSP32Alu_dst0_mask;
      if (x || HL)
	return 0;
      if (!((aopcde == 4 && aop <= 1) || (aopcde == 7 && aop <= 1 && s == 0)))
	return 0;
      *wr = DOFF (dst0);
      return 1;
    }
  if (d == D_mult32)
    {
      int mmod = (iw0 >> 5) & 0xf, MM = (iw0 >> 4) & 1, P = (iw0 >> 3) & 1, dst = (iw1 >> 6) & 7;
      if (!MM || P || (mmod != 1 && mmod != 3))
	return 0;
      *wr = DOFF (dst);
      return 1;
    }
  if (d == D_dsp32shiftimm)
    {
      /* sopcde 2: the 32-bit shifts and the rotate by an immediate (the decoder's helpers) */
      int sopcde = (iw0 >> (DSP32ShiftImm_sopcde_bits - 16)) & DSP32ShiftImm_sopcde_mask;
      int dst0 = (iw1 >> DSP32ShiftImm_dst0_bits) & DSP32ShiftImm_dst0_mask;
      int HLs = (iw1 >> DSP32ShiftImm_HLs_bits) & DSP32ShiftImm_HLs_mask;
      /* (HLs != 0 with sopcde 2: the decoder's "else if (HLs != 0) illegal_instruction": not translated; j10 took it
	 and shifted, the self-test's part 1 found 3,139 such forms) */
      if (sopcde != 2 || HLs != 0)
	return 0;
      *wr = DOFF (dst0);
      return 1;
    }
  return 0;
}

/* a 16-bit slot of a multi-issue instruction the JIT translates (the memory forms jt_mem16 emits, with the rules
   of their decoders), and its register writes */
static int
jt_slot_ok (int d, bu16 w, uint32_t *wr, int *nwr)
{
  *nwr = 0;
  if (!w)
    return 1;                              /* NOP: passed by */
  switch (d)
    {
    case D_LDST:
      {
	int Z = (w >> LDST_Z_bits) & LDST_Z_mask, W = (w >> LDST_W_bits) & LDST_W_mask;
	int sz = (w >> LDST_sz_bits) & LDST_sz_mask, aop = (w >> LDST_aop_bits) & LDST_aop_mask;
	int reg = (w >> LDST_reg_bits) & LDST_reg_mask, ptr = (w >> LDST_ptr_bits) & LDST_ptr_mask;
	if (aop == 3 || sz == 3)
	  return 0;
	if (W == 0 && sz == 0 && Z == 1 && aop < 2 && ptr == reg)
	  return 0;
	if (W == 1 && Z == 1 && sz != 0)
	  return 0;
	if (W == 0)
	  wr[(*nwr)++] = (sz == 0 && Z) ? POFF (reg) : DOFF (reg);
	if (aop < 2)
	  wr[(*nwr)++] = POFF (ptr);
	return 1;
      }
    case D_LDSTii:
      {
	int op = (w >> LDSTii_op_bit) & LDSTii_op_mask, W = (w >> LDSTii_W_bit) & LDSTii_W_mask;
	int reg = (w >> LDSTii_reg_bit) & LDSTii_reg_mask;
	if (W == 1 && op == 2)
	  return 0;
	if (W == 0)
	  wr[(*nwr)++] = op == 3 ? POFF (reg) : DOFF (reg);
	return 1;
      }
    case D_LDSTiiFP:
      {
	int grp = (w >> 3) & 0x1, reg = w & 7, W = (w >> LDSTiiFP_W_bits) & LDSTiiFP_W_mask;
	if (W == 0)
	  wr[(*nwr)++] = jreg_off (grp, reg);
	return 1;
      }
    case D_dspLDST:
      {
	int i = (w >> DspLDST_i_bits) & DspLDST_i_mask, m = (w >> DspLDST_m_bits) & DspLDST_m_mask;
	int W = (w >> DspLDST_W_bits) & DspLDST_W_mask, aop = (w >> DspLDST_aop_bits) & DspLDST_aop_mask;
	int reg = (w >> DspLDST_reg_bits) & DspLDST_reg_mask;
	if (aop != 3 && m == 3)
	  return 0;
	if (aop != 2)
	  wr[(*nwr)++] = SOFF (iregs) + 4 * i;
	if (W == 0)
	  wr[(*nwr)++] = DOFF (reg);
	return 1;
      }
    }
  return 0;
}

/* a multi-issue instruction the JIT translates: slot 0 MNOP or a translated DSP form, each slot NOP or a translated
   memory form, and no register written twice (the queue's merging, bfin-sim.h, then needs no thought) */
static int
jt_mi_ok (const struct dce_x *x)
{
  uint32_t wr[8];
  int n = 0, k;
  if (x->d0 == D_MNOP_OR_MAC)
    {
      if ((x->w[1] & 0xfe00) != 0x1800)
	return 0;
    }
  else if (!jt_dsp_ok (x->d0, x->w[0], x->w[1], &wr[n]))
    return 0;
  else
    n++;
  if (!jt_slot_ok (x->d1, x->w[2], &wr[n], &k))
    return 0;
  n += k;
  if (!jt_slot_ok (x->d2, x->w[3], &wr[n], &k))
    return 0;
  n += k;
  for (int i = 0; i < n; i++)
    for (int j = i + 1; j < n; j++)
      if (wr[i] == wr[j])
	return 0;
  return 1;
}

/* an 8-byte Blackfin+ form the decoded cache does not keep (fb_build took it only where its page may be fetched
   from at once and it does not cross the page): its words */
static void
jt_words8 (bu32 pc, bu16 w[4])
{
  /* (j11, Fable's review: read through the fetch table without IFETCH's fault, which here would raise the
     exception at the block's first instruction: a page the core may not fetch from now gives no translation) */
  const uint8_t *p = emu_page_x[pc >> 12];
  for (int i = 0; i < 4; i++)
    w[i] = p ? *(const uint16_t *) (p + ((pc + 2 * i) & 0xfff)) : 0;
}

static int
jt_native (const struct dce_x *x, bu32 pc)
{
  bu16 iw0 = x->w[0], iw1 = x->w[1];
  if (x->len == 8 && x->d0 == D_ILL)
    {
      /* decode_bfplus64's register = imm32 (D, P, I, M, B, L) and absolute loads and stores */
      bu16 w[4];
      jt_words8 (pc, w);
      if ((w[0] & 0xff00) == 0xda00 && w[3] == 0)
	return ((w[0] >> 3) & 0x1f) < 4 ? JK_MID : JK_NO;
      if (w[0] == 0xd800 && (w[3] & ~0x0e47) == 0)
	{
	  int bit6 = (w[3] >> 6) & 1, store = (w[3] >> 9) & 1, width = (w[3] >> 10) & 3;
	  if (store && bit6 && (width == 1 || width == 2))
	    return JK_NO;
	  return JK_MID;
	}
      return JK_NO;
    }
  if (x->len == 2)
    switch (x->d0)
      {
      case D_CCflag:
	{
	  int opc = (iw0 >> CCflag_opc_bits) & CCflag_opc_mask;
	  return opc <= 4 ? JK_MID : JK_NO;
	}
      case D_BRCC: return JK_BRCC;
      case D_UJUMP: return JK_TERM;
      case D_ProgCtrl: return iw0 == 0x0010 ? JK_TERM : iw0 == 0x0000 ? JK_MID : JK_NO;    /* RTS, NOP */
      case D_REGMV:
	{
	  int gs = (iw0 >> RegMv_gs_bits) & RegMv_gs_mask, gd = (iw0 >> RegMv_gd_bits) & RegMv_gd_mask;
	  return gs < 4 && gd < 4 ? JK_MID : JK_NO;
	}
      case D_COMP3op: return JK_MID;
      case D_COMPI2opD: case D_COMPI2opP: return JK_MID;
      case D_LOGI2op:
	{
	  return JK_MID;                         /* the bit operations; the shifts by the decoder's helpers */
	}
      case D_ALU2op:
	{
	  int opc = (iw0 >> ALU2op_opc_bits) & ALU2op_opc_mask;
	  return opc == 3 || opc >= 10 ? JK_MID : JK_NO;
	}
      case D_PTR2op:
	{
	  int opc = (iw0 >> PTR2op_opc_bits) & PTR2op_opc_mask;
	  return opc != 2 && opc != 5 ? JK_MID : JK_NO;
	}
      case D_LDST:
	{
	  int Z = (iw0 >> LDST_Z_bits) & LDST_Z_mask, W = (iw0 >> LDST_W_bits) & LDST_W_mask;
	  int sz = (iw0 >> LDST_sz_bits) & LDST_sz_mask, aop = (iw0 >> LDST_aop_bits) & LDST_aop_mask;
	  int reg = (iw0 >> LDST_reg_bits) & LDST_reg_mask, ptr = (iw0 >> LDST_ptr_bits) & LDST_ptr_mask;
	  if (aop == 3 || sz == 3)
	    return JK_NO;
	  if (W == 0)
	    return (sz == 0 && Z == 1 && aop < 2 && ptr == reg) ? JK_NO : JK_MID;
	  return (Z == 0 || sz == 0) ? JK_MID : JK_NO;
	}
      case D_LDSTii:
	{
	  int op = (iw0 >> LDSTii_op_bit) & LDSTii_op_mask, W = (iw0 >> LDSTii_W_bit) & LDSTii_W_mask;
	  return (W == 1 && op == 2) ? JK_NO : JK_MID;
	}
      case D_LDSTiiFP: return JK_MID;
      case D_dspLDST:
	{
	  uint32_t wr[4];
	  int k;
	  return jt_slot_ok (D_dspLDST, iw0, wr, &k) ? JK_MID : JK_NO;
	}
      case D_CC2dreg:
	{
	  int op = (iw0 >> CC2dreg_op_bits) & CC2dreg_op_mask, reg = (iw0 >> CC2dreg_reg_bits) & CC2dreg_reg_mask;
	  return op < 3 || (op == 3 && reg == 0) ? JK_MID : JK_NO;
	}
      case D_ccMV: return JK_MID;
      case D_PushPopReg:
	{
	  int W = (iw0 >> PushPopReg_W_bits) & PushPopReg_W_mask, grp = (iw0 >> PushPopReg_grp_bits) & PushPopReg_grp_mask;
	  int reg = (iw0 >> PushPopReg_reg_bits) & PushPopReg_reg_mask;
	  if (grp == 4 && reg == 7)
	    return JK_MID;                       /* [--SP] = RETS, RETS = [SP++] */
	  if (W == 1 && grp < 4)
	    return JK_MID;                       /* [--SP] = D, P, I, M, B, L */
	  if (W == 0 && (grp == 2 || grp == 3))
	    return JK_MID;                       /* I, M, B, L = [SP++] */
	  return JK_NO;
	}
      default: return JK_NO;
      }
  if (x->len == 4)
    switch (x->d0)
      {
      case D_LDIMMhalf:
	{
	  int H = (iw0 >> (LDIMMhalf_H_bits - 16)) & LDIMMhalf_H_mask;
	  int Z = (iw0 >> (LDIMMhalf_Z_bits - 16)) & LDIMMhalf_Z_mask;
	  int S = (iw0 >> (LDIMMhalf_S_bits - 16)) & LDIMMhalf_S_mask;
	  if (!((H == 0 && S == 1 && Z == 0) || (H == 0 && S == 0 && Z == 1) || (H == 0 && S == 0 && Z == 0) || (H == 1 && S == 0 && Z == 0)))
	    return JK_NO;
	  return JK_MID;                         /* grp 0..3: D, P, I/M, B/L */
	}
      case D_LDSTidxI:
	{
	  int Z = (iw0 >> (LDSTidxI_Z_bits - 16)) & LDSTidxI_Z_mask, W = (iw0 >> (LDSTidxI_W_bits - 16)) & LDSTidxI_W_mask;
	  int sz = (iw0 >> (LDSTidxI_sz_bits - 16)) & LDSTidxI_sz_mask;
	  if (sz == 3) return JK_NO;
	  if (W == 1 && sz != 0 && Z != 0) return JK_NO;
	  return JK_MID;
	}
      case D_linkage: return JK_MID;
      case D_CALLa: return JK_TERM;
      case D_dsp32alu: case D_mult32: case D_dsp32shiftimm:
	{
	  uint32_t wr;
	  return jt_dsp_ok (x->d0, iw0, iw1, &wr) ? JK_MID : JK_NO;
	}
      default: return JK_NO;
      }
  if (x->len == 8)
    return jt_mi_ok (x) ? JK_MID : JK_NO;
  return JK_NO;
}

/* the decoders that touch neither memory nor a device (tools/gen_fast.py's PURE16, PURE32): run through their handler
   they cannot change what a region assumed but by an exception's longjmp */
static int
jt_pure (const struct dce_x *x)
{
  static const unsigned char pure16[] = { D_CCflag, D_COMP3op, D_COMPI2opD, D_COMPI2opP, D_LOGI2op, D_ALU2op, D_ccMV,
					  D_CC2stat, D_PTR2op, D_CC2dreg, D_REGMV, D_BRCC };
  static const unsigned char pure32[] = { D_LDIMMhalf, D_dsp32alu, D_dsp32mac, D_mult32, D_dsp32mult, D_addc,
					  D_dsp32shiftimm, D_MNOP_OR_MAC, D_SHIFT_OR_ILL };
  if (x->len == 2)
    {
      for (size_t i = 0; i < sizeof pure16; i++) if (x->d0 == pure16[i]) return 1;
      return 0;
    }
  if (x->len == 4 || (x->len == 8 && !x->w[2] && !x->w[3]))
    {
      if (x->d0 == D_ILL)
	return 0;
      for (size_t i = 0; i < sizeof pure32; i++) if (x->d0 == pure32[i]) return 1;
    }
  return 0;
}

/* what an instruction is to a region: translated (JK_MID, JK_BRCC, JK_TERM), run through its own handler from the
   region (JK_CALL: any instruction a block may hold in its middle, fb_ends false: the threaded engine runs it with
   TH_MID's steps), or not in a region (JK_NO: one that can jump or wait, which only ends a block) */
static int
jt_kind (const struct dce_x *x, bu32 pc)
{
  int k = jt_native (x, pc);
  if (k != JK_NO)
    return k;
  if (x->len == 8 && x->d0 == D_ILL)
    {
      /* the 8-byte forms that go on in a block (fb_build's go_on) */
      bu16 w[4];
      jt_words8 (pc, w);
      int go_on = ((w[0] & 0xff00) == 0xda00 && w[3] == 0 && ((w[0] >> 3) & 0x1f) <= 5) || (w[0] == 0xd800 && (w[3] & ~0x0e47) == 0);
      return go_on ? JK_CALL : JK_NO;
    }
  int last = fb_ends (x->d0, x->w[0])
    || (x->len == 8 && ((x->w[2] && (fb_ends (x->d1, x->w[2]) || x->d1 == D_BRCC))
			|| (x->w[3] && (fb_ends (x->d2, x->w[3]) || x->d2 == D_BRCC))));
  /* a write of LB0 or LB1 (a register move or a pop into it) never in a region: a region's loop ends are fixed when
     it is compiled and checked at its entry only. (fb_ends already ends a block there; this keeps it so if that
     changes.) A write of LT does not end a block: the loops' turns then read LT (jt_compile_at) */
  bu16 w0 = x->w[0];
  if (x->len == 2 && x->d0 == D_REGMV && ((w0 >> RegMv_gd_bits) & RegMv_gd_mask) == 6)
    {
      int dst = (w0 >> RegMv_dst_bits) & RegMv_dst_mask;
      if (dst == 2 || dst == 5)
	return JK_NO;
    }
  if (x->len == 2 && x->d0 == D_PushPopReg && !((w0 >> PushPopReg_W_bits) & PushPopReg_W_mask)
      && ((w0 >> PushPopReg_grp_bits) & PushPopReg_grp_mask) == 6)
    {
      int reg = (w0 >> PushPopReg_reg_bits) & PushPopReg_reg_mask;
      if (reg == 2 || reg == 5)
	return JK_NO;
    }
  return last ? JK_NO : JK_CALL;
}

/* the cycles an instruction adds when it goes on (GDB's: core/bfin-sim.c bfin_dly; a branch here: not taken) */
static bu32
jt_cost (const struct dce_x *x)
{
  bu16 iw0 = x->w[0];
  if (x->len == 2 && x->d0 == D_BRCC)
    return ((iw0 >> BRCC_B_bits) & BRCC_B_mask) ? bfin_dly[DLY_BR_BN] : bfin_dly[DLY_BR_NN];
  if (x->len == 2 && x->d0 == D_UJUMP)
    return bfin_dly[DLY_UJUMP];
  if (x->len == 2 && x->d0 == D_ProgCtrl && x->w[0] == 0x0010)
    return bfin_dly[DLY_RET];
  if (x->len == 2 && x->d0 == D_ALU2op && ((iw0 >> ALU2op_opc_bits) & ALU2op_opc_mask) == 3)
    return bfin_dly[DLY_MUL];
  if (x->len == 4 && x->d0 == D_CALLa)
    return bfin_dly[DLY_CALLA];
  if (x->len == 4 && x->d0 == D_linkage)
    return (iw0 & 1) ? 2 : 3;
  if (x->len == 2 && x->d0 == D_PushPopMultiple)
    return ((iw0 >> PushPopMultiple_W_bits) & PushPopMultiple_W_mask) ? bfin_dly[DLY_PUSHM] : bfin_dly[DLY_POPM];
  return 1;
}

/* add32 (a, b, carry 1, sat 0)'s flags from the host's NZCV after ADDS/SUBS of the same operands: an, vs (when V),
   v, v_internal |= V, az, ac0; sub32 (parallel 0) the same with ac0 = b <= a, which is SUBS's C */
static void
jflags_addsub (jctx *J)
{
  stflag (J, A64_MI, SOFF (an));
  /* vs |= V; v = V; v_internal |= V */
  a64_cset (E, S10, A64_VS);
  ldw (J, S11, SOFF (vs));
  a64_orrr (E, 0, S11, S11, S10);
  stw (J, S11, SOFF (vs));
  stw (J, S10, SOFF (v));
  stw (J, S10, SOFF (v_copy));
  ldw (J, S11, SOFF (v_internal));
  a64_orrr (E, 0, S11, S11, S10);
  stw (J, S11, SOFF (v_internal));
  stflag (J, A64_EQ, SOFF (az));
  stflag2 (J, A64_HS, SOFF (ac0), SOFF (ac0_copy));
}
/* setflags_logical (val in register r): az, an from val; ac0 = 0, v = 0 (and their copies) */
static void
jflags_logical (jctx *J, int r)
{
  a64_subsi (E, 0, A64_ZR, r, 0);
  stflag (J, A64_EQ, SOFF (az));
  a64_lsri (E, 0, S9, r, 31);
  stw (J, S9, SOFF (an));
  stzero (J, SOFF (ac0)); stzero (J, SOFF (ac0_copy));
  stzero (J, SOFF (v)); stzero (J, SOFF (v_copy));
}


/* dagadd / dagsub (I_i +- M, the circular buffer I, L, B) into register rd, from M in register rm: when L is 0 the
   sum (dagadd_val's arithmetic gives I + M then); else a call of dagadd_val / dagsub_val, the decoder's own */
static void
jdag (jctx *J, int sub, int i, int rd, int rm, uint32_t live)
{
  int L_circ = jlabel (J), L_back = jlabel (J);
  ldw (J, S9, SOFF (lregs) + 4 * i);
  ldw (J, rd, SOFF (iregs) + 4 * i);
  jcbnz (J, S9, L_circ);
  if (sub) a64_subr (E, 0, rd, rd, rm, 0);
  else a64_addr (E, 0, rd, rd, rm, 0);
  jbind (J, L_back);
  jcold (J);
  jbind (J, L_circ);
  /* (x0 i, x1 l, x2 b, w3 M; the W moves clear the high words: bu64 of a bu32) */
  int regs[16], n = 0;
  for (int r = 4; r <= 15; r++)
    if ((live | (1u << rm)) & (1u << r))
      regs[n++] = r;
  if (n & 1) regs[n++] = A64_ZR;
  int frame = (16 + 8 * n + 15) & ~15;
  a64_stpx_pre (E, 29, 30, A64_SP, -frame);
  for (int k = 0; k < n; k += 2) a64_stpx (E, regs[k], regs[k + 1], A64_SP, 16 + 8 * k);
  a64_addi (E, 1, 29, A64_SP, 0, 0);
  a64_mov (E, 0, 3, rm);
  a64_mov (E, 0, 1, S9);
  ldw (J, 2, SOFF (bregs) + 4 * i);
  a64_mov (E, 0, 0, rd);                  /* (rd holds I) */
  jaddr (J, S16, sub ? (const void *) dagsub_val : (const void *) dagadd_val);
  a64_blr (E, S16);
  a64_mov (E, 0, S11, 0);
  for (int k = 0; k < n; k += 2) a64_ldpx (E, regs[k], regs[k + 1], A64_SP, 16 + 8 * k);
  a64_ldpx_post (E, 29, 30, A64_SP, frame);
  a64_mov (E, 0, rd, S11);
  a64_movx (E, R_CPU, (uintptr_t) cpu);
  jb (J, L_back);
  jhot (J);
}

/* the 16-bit memory forms, alone or as a slot of a multi-issue instruction (then their register writes queued: jset;
   the queue's registers live across their accesses). Only TA, TB, TC as temporaries. */
static void
jt_mem16 (jctx *J, bu16 iw0, int d)
{
  uint32_t live = jlive (J);
  switch (d)
    {
    case D_LDST:
      {
	int Z = (iw0 >> LDST_Z_bits) & LDST_Z_mask, W = (iw0 >> LDST_W_bits) & LDST_W_mask;
	int sz = (iw0 >> LDST_sz_bits) & LDST_sz_mask, aop = (iw0 >> LDST_aop_bits) & LDST_aop_mask;
	int reg = (iw0 >> LDST_reg_bits) & LDST_reg_mask, ptr = (iw0 >> LDST_ptr_bits) & LDST_ptr_mask;
	int size = 4 >> sz;
	ldw (J, TA, POFF (ptr));
	if (W == 0)
	  {
	    jload (J, size, Z && sz, TB, TA, live | (1u << TA));
	    jset (J, TB, (sz == 0 && Z) ? POFF (reg) : DOFF (reg));
	  }
	else
	  {
	    ldw (J, TB, Z ? POFF (reg) : DOFF (reg));
	    jstore (J, size, TA, TB, live | (1u << TA));
	  }
	if (aop < 2)
	  {
	    /* SET_PREG (ptr, PREG (ptr) +- (1 << (2 - sz))): PREG (ptr) as before the instruction (a load into a P
	       register cannot be ptr: refused) */
	    if (aop == 0) a64_addi (E, 0, TC, TA, size, 0);
	    else a64_subi (E, 0, TC, TA, size, 0);
	    jset (J, TC, POFF (ptr));
	  }
	return;
      }
    case D_LDSTii:
      {
	int reg = (iw0 >> LDSTii_reg_bit) & LDSTii_reg_mask, ptr = (iw0 >> LDSTii_ptr_bit) & LDSTii_ptr_mask;
	int offset = (iw0 >> LDSTii_offset_bit) & LDSTii_offset_mask, op = (iw0 >> LDSTii_op_bit) & LDSTii_op_mask;
	int W = (iw0 >> LDSTii_W_bit) & LDSTii_W_mask;
	bu32 imm = (op == 0 || op == 3) ? uimm4s4 (offset) : uimm4s2 (offset);
	ldw (J, TA, POFF (ptr));
	if (imm) a64_addi (E, 0, TA, TA, imm, 0);
	int size = (op == 0 || op == 3) ? 4 : 2;
	if (W == 0)
	  {
	    jload (J, size, op == 2, TB, TA, live);
	    jset (J, TB, op == 3 ? POFF (reg) : DOFF (reg));
	  }
	else
	  {
	    ldw (J, TB, op == 3 ? POFF (reg) : DOFF (reg));
	    jstore (J, size, TA, TB, live);
	  }
	return;
      }
    case D_LDSTiiFP:
      {
	int grp = (iw0 >> 3) & 0x1, reg = (iw0 >> LDSTiiFP_reg_bits) & 0x7;
	int offset = (iw0 >> LDSTiiFP_offset_bits) & LDSTiiFP_offset_mask, W = (iw0 >> LDSTiiFP_W_bits) & LDSTiiFP_W_mask;
	bu32 imm = negimm5s4 (offset);
	ldw (J, TA, SOFF (dpregs) + 4 * 15);           /* FP */
	a64_movw (E, TB, imm);
	a64_addr (E, 0, TA, TA, TB, 0);
	if (W == 0)
	  {
	    jload (J, 4, 0, TB, TA, live);
	    jset (J, TB, jreg_off (grp, reg));
	  }
	else
	  {
	    ldw (J, TB, jreg_off (grp, reg));
	    jstore (J, 4, TA, TB, live);
	  }
	return;
      }
    case D_dspLDST:
      {
	/* addr = I; the new I (dagadd / dagsub, or none) queued (STORE), then the access, then the D register queued;
	   DIS_ALGN_EXPT is 0 here (dce_exec clears it; no translated slot 0 sets it) */
	int i = (iw0 >> DspLDST_i_bits) & DspLDST_i_mask, m = (iw0 >> DspLDST_m_bits) & DspLDST_m_mask;
	int W = (iw0 >> DspLDST_W_bits) & DspLDST_W_mask, aop = (iw0 >> DspLDST_aop_bits) & DspLDST_aop_mask;
	int reg = (iw0 >> DspLDST_reg_bits) & DspLDST_reg_mask;
	int size = (aop == 3 || m == 0) ? 4 : 2;
	int half = aop == 3 ? 0 : m;                    /* aop 3: m names M (a 32-bit access); else 1 .L, 2 .H */
	ldw (J, TA, SOFF (iregs) + 4 * i);              /* addr */
	if (aop != 2)
	  {
	    if (aop == 3) ldw (J, TB, SOFF (mregs) + 4 * m);
	    else a64_movw (E, TB, size);
	    jdag (J, aop == 1, i, TC, TB, live | (1u << TA));
	  }
	int both = J->mi;
	if (aop != 2)
	  {
	    /* the new I: queued (alone, dspLDST's own STOREs are flushed at its end: the same as written after) */
	    if (!both)
	      {
		J->mi = 1;
		J->nq = 0;
	      }
	    jset (J, TC, SOFF (iregs) + 4 * i);
	    live = jlive (J);
	  }
	if (W == 0)
	  {
	    jload (J, size, 0, TB, TA, live);
	    if (half == 1 || half == 2)
	      {
		ldw (J, TC, DOFF (reg));
		a64_bfi (E, 0, TC, TB, half == 1 ? 0 : 16, 16);
		jset (J, TC, DOFF (reg));
	      }
	    else
	      jset (J, TB, DOFF (reg));
	  }
	else
	  {
	    ldw (J, TB, DOFF (reg));
	    if (half == 2) a64_lsri (E, 0, TB, TB, 16);
	    jstore (J, size, TA, TB, live);
	  }
	if (!both && J->mi)
	  {
	    for (int k = 0; k < J->nq; k++)
	      stw (J, J->q[k].reg, J->q[k].off);
	    J->mi = 0;
	    J->nq = 0;
	  }
	return;
      }
    }
  J->fail = 1;
}

/* the translated DSP forms (jt_dsp_ok), alone or as slot 0: flags at once, the result through jset */
static void
jt_dsp_emit (jctx *J, int d, bu16 iw0, bu16 iw1)
{
  if (d == D_dsp32alu)
    {
      int s = (iw1 >> DSP32Alu_s_bits) & DSP32Alu_s_mask, aop = (iw1 >> DSP32Alu_aop_bits) & DSP32Alu_aop_mask;
      int aopcde = (iw0 >> (DSP32Alu_aopcde_bits - 16)) & DSP32Alu_aopcde_mask;
      int src0 = (iw1 >> DSP32Alu_src0_bits) & DSP32Alu_src0_mask, src1 = (iw1 >> DSP32Alu_src1_bits) & DSP32Alu_src1_mask;
      int dst0 = (iw1 >> DSP32Alu_dst0_bits) & DSP32Alu_dst0_mask;
      ldw (J, TA, DOFF (src0));
      ldw (J, TB, DOFF (src1));
      if (aopcde == 4)
	{
	  /* SET_DREG (dst0, add32 / sub32 (src0, src1, carry 1, s)): the flags of the unsaturated sum (V, C), then
	     the saturated value's (AN, AZ) */
	  if (aop == 0) a64_addsr (E, 0, TC, TA, TB);
	  else a64_subsr (E, 0, TC, TA, TB);
	  a64_cset (E, S10, A64_VS);
	  a64_cset (E, S11, A64_HS);
	  if (s)
	    {
	      /* overflow: 1 << 31, less 1 when the sum's sign is set */
	      a64_movw (E, S9, 0x7fffffffu);
	      a64_csinc (E, 0, S9, S9, S9, A64_MI);
	      a64_csel (E, 0, TC, S9, TC, A64_VS);
	    }
	  a64_lsri (E, 0, S9, TC, 31);
	  stw (J, S9, SOFF (an));
	  ldw (J, S9, SOFF (vs));
	  a64_orrr (E, 0, S9, S9, S10);
	  stw (J, S9, SOFF (vs));
	  stw (J, S10, SOFF (v));
	  stw (J, S10, SOFF (v_copy));
	  ldw (J, S9, SOFF (v_internal));
	  a64_orrr (E, 0, S9, S9, S10);
	  stw (J, S9, SOFF (v_internal));
	  a64_subsi (E, 0, A64_ZR, TC, 0);
	  stflag (J, A64_EQ, SOFF (az));
	  stw (J, S11, SOFF (ac0));
	  stw (J, S11, SOFF (ac0_copy));
	  jset (J, TC, DOFF (dst0));
	  return;
	}
      /* aopcde 7: max32 (aop 0), min32 (aop 1): the value, setflags_nz, v = 0 */
      a64_subsr (E, 0, A64_ZR, TA, TB);
      a64_csel (E, 0, TC, TB, TA, aop == 0 ? A64_LT : A64_GT);
      a64_subsi (E, 0, A64_ZR, TC, 0);
      stflag (J, A64_EQ, SOFF (az));
      a64_lsri (E, 0, S9, TC, 31);
      stw (J, S9, SOFF (an));
      stzero (J, SOFF (v));
      stzero (J, SOFF (v_copy));
      jset (J, TC, DOFF (dst0));
      return;
    }
  if (d == D_dsp32shiftimm)
    {
      int src1 = (iw1 >> DSP32ShiftImm_src1_bits) & DSP32ShiftImm_src1_mask;
      int sop = (iw1 >> DSP32ShiftImm_sop_bits) & DSP32ShiftImm_sop_mask;
      int immag = (iw1 >> DSP32ShiftImm_immag_bits) & DSP32ShiftImm_immag_mask;
      int newimmag = (-(iw1 >> DSP32ShiftImm_immag_bits) & DSP32ShiftImm_immag_mask);
      int dst0 = (iw1 >> DSP32ShiftImm_dst0_bits) & DSP32ShiftImm_dst0_mask;
      uint32_t live = jlive (J);
      ldw (J, TA, DOFF (src1));
      if (sop == 0)
	{
	  int count = imm6 (newimmag);
	  if (count < 0) jhelper (J, (const void *) jh_lshift, TA, 3, -count, 0, 1, live);
	  else jhelper (J, (const void *) jh_ashiftrt, TA, 1, count, 0, 0, live);
	}
      else if (sop == 1)
	{
	  int count = imm6 (immag);
	  if (count < 0) jhelper (J, (const void *) jh_ashiftrt, TA, 1, -count, 0, 0, live);
	  else jhelper (J, (const void *) jh_lshift, TA, 3, count, 1, 1, live);
	}
      else if (sop == 2)
	{
	  int count = imm6 (newimmag);
	  if (count < 0) jhelper (J, (const void *) jh_lshift, TA, 3, -count, 0, 1, live);
	  else jhelper (J, (const void *) jh_lshiftrt, TA, 1, count, 0, 0, live);
	}
      else
	jhelper (J, (const void *) jh_rot32, TA, 1, imm6 (immag), 0, 0, live);
      a64_mov (E, 0, TC, S11);
      jset (J, TC, DOFF (dst0));
      return;
    }
  if (d == D_mult32)
    {
      int mmod = (iw0 >> 5) & 0xf, dst = (iw1 >> 6) & 7, src0 = (iw1 >> 3) & 7, src1 = iw1 & 7;
      ldw (J, TA, DOFF (src0));
      ldw (J, TB, DOFF (src1));
      if (mmod == 3)
	a64_mul (E, 0, TC, TA, TB);                    /* (bu32) prod */
      else
	{
	  /* mode 1 (T): prod << 1 >> 32 = prod >> 31 (|prod| < 2^62 but for 0x80000000 squared, whose 2^63 - 1 the
	     decoder takes: 0x7fffffff, the same as the clamp below gives) */
	  a64_smull (E, TC, TA, TB);
	  a64_asri (E, 1, TC, TC, 31);
	  a64_movw (E, S9, 0x7fffffffu);
	  a64_subsr (E, 1, A64_ZR, TC, S9);
	  a64_csel (E, 1, TC, S9, TC, A64_GT);
	}
      jset (J, TC, DOFF (dst));
      return;
    }
  J->fail = 1;
}

/* a multi-issue instruction (jt_mi_ok): slot 0, slot 1, slot 2, then the queue written, as dce_exec runs them */
static void
jt_mi_emit (jctx *J, const struct dce_x *x)
{
  J->mi = 1;
  J->nq = 0;
  if (x->d0 != D_MNOP_OR_MAC)
    jt_dsp_emit (J, x->d0, x->w[0], x->w[1]);
  if (x->w[2])
    jt_mem16 (J, x->w[2], x->d1);
  if (x->w[3])
    jt_mem16 (J, x->w[3], x->d2);
  for (int k = 0; k < J->nq; k++)
    stw (J, J->q[k].reg, J->q[k].off);
  J->mi = 0;
  J->nq = 0;
}

static void
jt_emit (jctx *J, const struct dce_x *x)
{
  bu16 iw0 = x->w[0], iw1 = x->w[1];
  bu32 pc = J->pc;
  if (x->len == 8 && x->d0 == D_ILL)
    {
      bu16 w[4];
      jt_words8 (pc, w);
      bu32 imm = ((bu32) w[1] << 16) | w[2];
      if ((w[0] & 0xff00) == 0xda00)
	{
	  /* reg_write (grp, reg, imm) for grp 0..3: a plain register */
	  int grp = (w[0] >> 3) & 0x1f, reg = w[0] & 7;
	  a64_movw (E, TA, imm);
	  stw (J, TA, jreg_off (grp, reg));
	  return;
	}
      int reg = w[3] & 7, bit6 = (w[3] >> 6) & 1, store = (w[3] >> 9) & 1, width = (w[3] >> 10) & 3;
      a64_movw (E, TA, imm);
      if (store)
	{
	  switch (width)
	    {
	    case 0: ldw (J, TB, bit6 ? POFF (reg) : DOFF (reg)); jstore (J, 4, TA, TB, 0); break;
	    case 1: ldw (J, TB, DOFF (reg)); jstore (J, 2, TA, TB, 0); break;
	    case 2: ldw (J, TB, DOFF (reg)); jstore (J, 1, TA, TB, 0); break;
	    case 3: ldw (J, TB, DOFF (reg)); if (bit6) a64_lsri (E, 0, TB, TB, 16); jstore (J, 2, TA, TB, 0); break;
	    }
	  return;
	}
      switch (width)
	{
	case 0: jload (J, 4, 0, TB, TA, 0); stw (J, TB, bit6 ? POFF (reg) : DOFF (reg)); break;
	case 1: jload (J, 2, bit6, TB, TA, 0); stw (J, TB, DOFF (reg)); break;
	case 2: jload (J, 1, bit6, TB, TA, 0); stw (J, TB, DOFF (reg)); break;
	case 3:
	  /* SET_DREG_H (reg, v << 16) / SET_DREG_L (reg, v): one half of the register */
	  jload (J, 2, 0, TB, TA, 0);
	  ldw (J, TC, DOFF (reg));
	  a64_bfi (E, 0, TC, TB, bit6 ? 16 : 0, 16);
	  stw (J, TC, DOFF (reg));
	  break;
	}
      return;
    }
  if (x->len == 2)
    switch (x->d0)
      {
      case D_CCflag:
	{
	  int xr = (iw0 >> CCflag_x_bits) & CCflag_x_mask, y = (iw0 >> CCflag_y_bits) & CCflag_y_mask;
	  int I = (iw0 >> CCflag_I_bits) & CCflag_I_mask, G = (iw0 >> CCflag_G_bits) & CCflag_G_mask;
	  int opc = (iw0 >> CCflag_opc_bits) & CCflag_opc_mask;
	  int issigned = opc < 3;
	  ldw (J, TA, G ? POFF (xr) : DOFF (xr));
	  if (I)
	    a64_movw (E, TB, issigned ? imm3 (y) : uimm3 (y));
	  else
	    ldw (J, TB, G ? POFF (y) : DOFF (y));
	  a64_subsr (E, 0, A64_ZR, TA, TB);              /* srcop - dstop */
	  static const int ccc[5] = { A64_EQ, A64_LT, A64_LE, A64_LO, A64_LS };
	  stflag (J, ccc[opc], SOFF (cc));
	  if (!G)
	    {
	      stflag (J, A64_EQ, SOFF (az));
	      stflag (J, issigned ? A64_LT : A64_LO, SOFF (an));
	      stflag2 (J, A64_HS, SOFF (ac0), SOFF (ac0_copy));
	    }
	  return;
	}
      case D_REGMV:
	{
	  int gs = (iw0 >> RegMv_gs_bits) & RegMv_gs_mask, gd = (iw0 >> RegMv_gd_bits) & RegMv_gd_mask;
	  int src = (iw0 >> RegMv_src_bits) & RegMv_src_mask, dst = (iw0 >> RegMv_dst_bits) & RegMv_dst_mask;
	  ldw (J, TA, jreg_off (gs, src));
	  stw (J, TA, jreg_off (gd, dst));
	  return;
	}
      case D_COMP3op:
	{
	  int opc = (iw0 >> COMP3op_opc_bits) & COMP3op_opc_mask, dst = (iw0 >> COMP3op_dst_bits) & COMP3op_dst_mask;
	  int src0 = (iw0 >> COMP3op_src0_bits) & COMP3op_src0_mask, src1 = (iw0 >> COMP3op_src1_bits) & COMP3op_src1_mask;
	  if (opc >= 5)
	    {
	      ldw (J, TA, POFF (src0));
	      ldw (J, TB, POFF (src1));
	      a64_addr (E, 0, TA, TA, TB, opc - 5);
	      stw (J, TA, POFF (dst));
	      return;
	    }
	  ldw (J, TA, DOFF (src0));
	  ldw (J, TB, DOFF (src1));
	  if (opc == 0 || opc == 1)
	    {
	      if (opc == 0) a64_addsr (E, 0, TA, TA, TB);
	      else a64_subsr (E, 0, TA, TA, TB);
	      jflags_addsub (J);
	      stw (J, TA, DOFF (dst));
	      return;
	    }
	  if (opc == 2) a64_andr (E, 0, TA, TA, TB);
	  else if (opc == 3) a64_orrr (E, 0, TA, TA, TB);
	  else a64_eorr (E, 0, TA, TA, TB);
	  stw (J, TA, DOFF (dst));
	  jflags_logical (J, TA);
	  return;
	}
      case D_COMPI2opD:
	{
	  int op = (iw0 >> COMPI2opD_op_bits) & COMPI2opD_op_mask, dst = (iw0 >> COMPI2opD_dst_bits) & COMPI2opD_dst_mask;
	  int src = (iw0 >> COMPI2opD_src_bits) & COMPI2opD_src_mask;
	  int imm = imm7 (src);
	  a64_movw (E, TB, imm);
	  if (op == 0)
	    {
	      stw (J, TB, DOFF (dst));
	      return;
	    }
	  ldw (J, TA, DOFF (dst));
	  a64_addsr (E, 0, TA, TA, TB);
	  jflags_addsub (J);
	  stw (J, TA, DOFF (dst));
	  return;
	}
      case D_COMPI2opP:
	{
	  int op = (iw0 >> COMPI2opP_op_bits) & COMPI2opP_op_mask, dst = (iw0 >> COMPI2opP_dst_bits) & COMPI2opP_dst_mask;
	  int src = (iw0 >> COMPI2opP_src_bits) & COMPI2opP_src_mask;
	  int imm = imm7 (src);
	  a64_movw (E, TB, imm);
	  if (op == 0)
	    {
	      stw (J, TB, POFF (dst));
	      return;
	    }
	  ldw (J, TA, POFF (dst));
	  a64_addr (E, 0, TA, TA, TB, 0);
	  stw (J, TA, POFF (dst));
	  return;
	}
      case D_LOGI2op:
	{
	  int src = (iw0 >> LOGI2op_src_bits) & LOGI2op_src_mask, opc = (iw0 >> LOGI2op_opc_bits) & LOGI2op_opc_mask;
	  int dst = (iw0 >> LOGI2op_dst_bits) & LOGI2op_dst_mask;
	  int uimm = uimm5 (src);
	  ldw (J, TA, DOFF (dst));
	  if (opc >= 5)
	    {
	      /* SET_DREG (dst, ashiftrt / lshiftrt / lshift (DREG (dst), uimm, 32)) */
	      if (opc == 5) jhelper (J, (const void *) jh_ashiftrt, TA, 1, uimm, 0, 0, 0);
	      else if (opc == 6) jhelper (J, (const void *) jh_lshiftrt, TA, 1, uimm, 0, 0, 0);
	      else jhelper (J, (const void *) jh_lshift, TA, 3, uimm, 0, 0, 0);
	      stw (J, S11, DOFF (dst));
	      return;
	    }
	  if (opc <= 1)
	    {
	      a64_ubfx (E, 0, TB, TA, uimm, 1);              /* (DREG >> uimm) & 1 */
	      if (opc == 0)
		jlogi (J, 2, 0, TB, TB, 1);               /* (~DREG >> uimm) & 1 */
	      stw (J, TB, SOFF (cc));
	      return;
	    }
	  a64_movw (E, TB, 1u << uimm);
	  if (opc == 2) a64_orrr (E, 0, TA, TA, TB);
	  else if (opc == 3) a64_eorr (E, 0, TA, TA, TB);
	  else a64_bicr (E, 0, TA, TA, TB);
	  stw (J, TA, DOFF (dst));
	  jflags_logical (J, TA);
	  return;
	}
      case D_ALU2op:
	{
	  int src = (iw0 >> ALU2op_src_bits) & ALU2op_src_mask, opc = (iw0 >> ALU2op_opc_bits) & ALU2op_opc_mask;
	  int dst = (iw0 >> ALU2op_dst_bits) & ALU2op_dst_mask;
	  if (opc == 3)
	    {
	      ldw (J, TA, DOFF (dst));
	      ldw (J, TB, DOFF (src));
	      a64_mul (E, 0, TA, TA, TB);
	      stw (J, TA, DOFF (dst));
	      return;
	    }
	  ldw (J, TB, DOFF (src));
	  switch (opc)
	    {
	    case 10: a64_sxth (E, TA, TB); break;
	    case 11: a64_uxth (E, TA, TB); break;
	    case 12: a64_sxtb (E, TA, TB); break;
	    case 13: a64_uxtb (E, TA, TB); break;
	    case 15: a64_ornr (E, 0, TA, A64_ZR, TB); break;
	    case 14:
	      {
		/* DREG (dst) = -val; setflags_nz; v = val == 0x80000000 (and vs when set); ac0 = val == 0 */
		a64_subr (E, 0, TA, A64_ZR, TB, 0);
		stw (J, TA, DOFF (dst));
		a64_subsi (E, 0, A64_ZR, TA, 0);
		stflag (J, A64_EQ, SOFF (az));
		a64_lsri (E, 0, S9, TA, 31);
		stw (J, S9, SOFF (an));
		a64_movw (E, S10, 0x80000000u);
		a64_subsr (E, 0, A64_ZR, TB, S10);
		a64_cset (E, S10, A64_EQ);
		stw (J, S10, SOFF (v));
		stw (J, S10, SOFF (v_copy));
		ldw (J, S11, SOFF (vs));
		a64_orrr (E, 0, S11, S11, S10);
		stw (J, S11, SOFF (vs));
		a64_subsi (E, 0, A64_ZR, TB, 0);
		stflag2 (J, A64_EQ, SOFF (ac0), SOFF (ac0_copy));
		return;
	      }
	    }
	  stw (J, TA, DOFF (dst));
	  jflags_logical (J, TA);
	  return;
	}
      case D_PTR2op:
	{
	  int src = (iw0 >> PTR2op_src_bits) & PTR2op_dst_mask, opc = (iw0 >> PTR2op_opc_bits) & PTR2op_opc_mask;
	  int dst = (iw0 >> PTR2op_dst_bits) & PTR2op_dst_mask;
	  ldw (J, TB, POFF (src));
	  switch (opc)
	    {
	    case 0: ldw (J, TA, POFF (dst)); a64_subr (E, 0, TA, TA, TB, 0); break;
	    case 1: a64_lsli (E, 0, TA, TB, 2); break;
	    case 3: a64_lsri (E, 0, TA, TB, 2); break;
	    case 4: a64_lsri (E, 0, TA, TB, 1); break;
	    case 6: ldw (J, TA, POFF (dst)); a64_addr (E, 0, TA, TA, TB, 0); a64_lsli (E, 0, TA, TA, 1); break;
	    case 7: ldw (J, TA, POFF (dst)); a64_addr (E, 0, TA, TA, TB, 0); a64_lsli (E, 0, TA, TA, 2); break;
	    }
	  stw (J, TA, POFF (dst));
	  return;
	}
      case D_LDST: case D_LDSTii: case D_LDSTiiFP: case D_dspLDST:
	jt_mem16 (J, iw0, x->d0);
	return;
      case D_CC2dreg:
	{
	  int op = (iw0 >> CC2dreg_op_bits) & CC2dreg_op_mask, reg = (iw0 >> CC2dreg_reg_bits) & CC2dreg_reg_mask;
	  if (op == 0)
	    {
	      ldw (J, TA, SOFF (cc));
	      stw (J, TA, DOFF (reg));
	    }
	  else if (op == 1)
	    {
	      ldw (J, TA, DOFF (reg));
	      a64_subsi (E, 0, A64_ZR, TA, 0);
	      stflag (J, A64_NE, SOFF (cc));
	    }
	  else if (op == 2)
	    {
	      ldw (J, TA, SOFF (cc));
	      a64_subsi (E, 0, A64_ZR, TA, 0);
	      a64_cset (E, TA, A64_EQ);
	      stw (J, TA, DOFF (reg));
	    }
	  else
	    {
	      ldw (J, TA, SOFF (cc));
	      a64_subsi (E, 0, A64_ZR, TA, 0);
	      stflag (J, A64_EQ, SOFF (cc));
	    }
	  return;
	}
      case D_ccMV:
	{
	  int s = (iw0 >> CCmv_s_bits) & CCmv_s_mask, d = (iw0 >> CCmv_d_bits) & CCmv_d_mask;
	  int T = (iw0 >> CCmv_T_bits) & CCmv_T_mask, src = (iw0 >> CCmv_src_bits) & CCmv_src_mask;
	  int dst = (iw0 >> CCmv_dst_bits) & CCmv_dst_mask;
	  ldw (J, TA, SOFF (cc));
	  ldw (J, TB, jreg_off (s, src));
	  ldw (J, TC, jreg_off (d, dst));
	  a64_subsi (E, 0, A64_ZR, TA, 0);
	  a64_csel (E, 0, TC, TB, TC, T ? A64_NE : A64_EQ);
	  stw (J, TC, jreg_off (d, dst));
	  return;
	}
      case D_PushPopReg:
	{
	  int W = (iw0 >> PushPopReg_W_bits) & PushPopReg_W_mask, grp = (iw0 >> PushPopReg_grp_bits) & PushPopReg_grp_mask;
	  int reg = (iw0 >> PushPopReg_reg_bits) & PushPopReg_reg_mask;
	  int off = (grp == 4 && reg == 7) ? (int) SOFF (rets) : jreg_off (grp, reg);
	  ldw (J, TA, SOFF (dpregs) + 4 * 14);           /* sp = SPREG */
	  if (W == 0)
	    {
	      /* value = GET_LONG (sp); reg_write; sp += 4; SET_SPREG (sp) */
	      jload (J, 4, 0, TB, TA, 1u << TA);
	      stw (J, TB, off);
	      a64_addi (E, 0, TA, TA, 4, 0);
	    }
	  else
	    {
	      /* sp -= 4; value = reg_read; PUT_LONG (sp, value); SET_SPREG (sp) */
	      a64_subi (E, 0, TA, TA, 4, 0);
	      ldw (J, TB, off);
	      jstore (J, 4, TA, TB, 1u << TA);
	    }
	  stw (J, TA, SOFF (dpregs) + 4 * 14);
	  return;
	}
      case D_BRCC:
	{
	  /* not taken: on in the region; taken: PCREG = pc + pcrel10, then TH_LAST's steps (or the loop back) */
	  int B = (iw0 >> BRCC_B_bits) & BRCC_B_mask, T = (iw0 >> BRCC_T_bits) & BRCC_T_mask;
	  int offset = (iw0 >> BRCC_offset_bits) & BRCC_offset_mask;
	  bu32 target = pc + pcrel10 (offset);
	  int L_taken = jlabel (J);
	  ldw (J, TA, SOFF (cc));
	  if (T) jcbnz (J, TA, L_taken);
	  else jcbz (J, TA, L_taken);
	  jcold (J);
	  jbind (J, L_taken);
	  jexit_taken (J, B ? bfin_dly[DLY_BR_BT] : bfin_dly[DLY_BR_NT], target == J->pcs[0], target);
	  jhot (J);
	  return;
	}
      case D_ProgCtrl:
	{
	  if (iw0 == 0x0000)
	    return;                                      /* NOP */
	  /* RTS: PCREG = RETS (did_jump), DLY_RET; the target known when it runs: a dynamic link slot */
	  ldw (J, 14, SOFF (rets));
	  jexit_regs (J, bfin_dly[DLY_RET]);
	  jexit_to (J, J->k0 + J->j, J->pc, JT_DYN);
	  return;
	}
      case D_UJUMP:
	{
	  int offset = (iw0 >> UJump_offset_bits) & UJump_offset_mask;
	  bu32 target = pc + pcrel12 (offset);
	  jexit_taken (J, bfin_dly[DLY_UJUMP], target == J->pcs[0], target);
	  return;
	}
      }
  if (x->len == 8)
    {
      jt_mi_emit (J, x);
      return;
    }
  if (x->len == 4)
    switch (x->d0)
      {
      case D_dsp32alu: case D_mult32: case D_dsp32shiftimm:
	jt_dsp_emit (J, x->d0, iw0, iw1);
	return;
      case D_LDIMMhalf:
	{
	  int H = (iw0 >> (LDIMMhalf_H_bits - 16)) & LDIMMhalf_H_mask, Z = (iw0 >> (LDIMMhalf_Z_bits - 16)) & LDIMMhalf_Z_mask;
	  int S = (iw0 >> (LDIMMhalf_S_bits - 16)) & LDIMMhalf_S_mask, reg = (iw0 >> (LDIMMhalf_reg_bits - 16)) & LDIMMhalf_reg_mask;
	  int grp = (iw0 >> (LDIMMhalf_grp_bits - 16)) & LDIMMhalf_grp_mask, hword = (iw1 >> LDIMMhalf_hword_bits) & LDIMMhalf_hword_mask;
	  bu32 val = S == 1 ? imm16 (hword) : luimm16 (hword);
	  int off = jreg_off (grp, reg);
	  if ((H == 0 && S == 1 && Z == 0) || (H == 0 && S == 0 && Z == 1))
	    {
	      a64_movw (E, TA, val);
	      stw (J, TA, off);
	    }
	  else if (H == 0)
	    {
	      /* REG_H_L (reg, val): the low half */
	      ldw (J, TA, off);
	      a64_movw (E, TB, val & 0xffff);
	      a64_bfi (E, 0, TA, TB, 0, 16);
	      stw (J, TA, off);
	    }
	  else
	    {
	      /* REG_H_L (val << 16, reg): the high half */
	      ldw (J, TA, off);
	      a64_movw (E, TB, val & 0xffff);
	      a64_bfi (E, 0, TA, TB, 16, 16);
	      stw (J, TA, off);
	    }
	  return;
	}
      case D_LDSTidxI:
	{
	  int Z = (iw0 >> (LDSTidxI_Z_bits - 16)) & LDSTidxI_Z_mask, W = (iw0 >> (LDSTidxI_W_bits - 16)) & LDSTidxI_W_mask;
	  int sz = (iw0 >> (LDSTidxI_sz_bits - 16)) & LDSTidxI_sz_mask, reg = (iw0 >> (LDSTidxI_reg_bits - 16)) & LDSTidxI_reg_mask;
	  int ptr = (iw0 >> (LDSTidxI_ptr_bits - 16)) & LDSTidxI_ptr_mask, offset = (iw1 >> LDSTidxI_offset_bits) & LDSTidxI_offset_mask;
	  bu32 imm = sz == 0 ? imm16s4 (offset) : sz == 1 ? imm16s2 (offset) : imm16 (offset);
	  int size = 4 >> sz;
	  ldw (J, TA, POFF (ptr));
	  a64_movw (E, TB, imm);
	  a64_addr (E, 0, TA, TA, TB, 0);
	  if (W == 0)
	    {
	      jload (J, size, Z && sz, TB, TA, 0);
	      stw (J, TB, (sz == 0 && Z) ? POFF (reg) : DOFF (reg));
	    }
	  else
	    {
	      ldw (J, TB, (sz == 0 && Z) ? POFF (reg) : DOFF (reg));
	      jstore (J, size, TA, TB, 0);
	    }
	  return;
	}
      case D_linkage:
	{
	  int R = (iw0 >> (Linkage_R_bits - 16)) & Linkage_R_mask, framesize = (iw1 >> Linkage_framesize_bits) & Linkage_framesize_mask;
	  if (R == 0)
	    {
	      /* LINK: sp -= 4; [sp] = RETS; sp -= 4; [sp] = FP; FP = sp; sp -= size; SP = sp */
	      int size = uimm16s4 (framesize);
	      ldw (J, TA, SOFF (dpregs) + 4 * 14);
	      a64_subi (E, 0, TA, TA, 4, 0);
	      ldw (J, TB, SOFF (rets));
	      jstore (J, 4, TA, TB, 1u << TA);
	      a64_subi (E, 0, TA, TA, 4, 0);
	      ldw (J, TB, SOFF (dpregs) + 4 * 15);
	      jstore (J, 4, TA, TB, 1u << TA);
	      stw (J, TA, SOFF (dpregs) + 4 * 15);
	      a64_movw (E, TB, size);
	      a64_subr (E, 0, TA, TA, TB, 0);
	      stw (J, TA, SOFF (dpregs) + 4 * 14);
	    }
	  else
	    {
	      /* UNLINK: sp = FP; FP = [sp]; sp += 4; RETS = [sp]; sp += 4; SP = sp */
	      ldw (J, TA, SOFF (dpregs) + 4 * 15);
	      jload (J, 4, 0, TB, TA, 1u << TA);
	      stw (J, TB, SOFF (dpregs) + 4 * 15);
	      a64_addi (E, 0, TA, TA, 4, 0);
	      jload (J, 4, 0, TB, TA, 1u << TA);
	      stw (J, TB, SOFF (rets));
	      a64_addi (E, 0, TA, TA, 4, 0);
	      stw (J, TA, SOFF (dpregs) + 4 * 14);
	    }
	  return;
	}
      case D_CALLa:
	{
	  int S = (iw0 >> (CALLa_S_bits - 16)) & CALLa_S_mask, lsw = iw1, msw = iw0 & 0xff;
	  bu32 target = pc + pcrel24 ((msw << 16) | lsw);
	  if (S == 1)
	    {
	      /* RETS = hwloop_get_next_pc (pc, 4): pc + 4, as the region requires neither LB at its instructions */
	      a64_movw (E, TA, pc + 4);
	      stw (J, TA, SOFF (rets));
	    }
	  jexit_taken (J, bfin_dly[DLY_CALLA], target == J->pcs[0], target);
	  return;
	}
      }
  J->fail = 1;
}

/* JK_CALL: the instruction through its own plain handler (fh_pick: dce_exec's steps for its form, as the threaded
   handler runs it; an 8-byte Blackfin+ form through interp_insn_bfin, as th_uncached_mid), with the state exact
   first (PCREG, the clock: it may raise an exception, reach a device, read the clock). After it: its cycles as
   expected (else it leaves with its own count, through th_slow's steps), and for a decoder that touches memory or
   a device, the checks of a slow path */
static void
jt_fallback (jctx *J, const struct fins *fx)
{
  int uncached = fx->x.len == 8 && fx->x.d0 == D_ILL, pure = !uncached && jt_pure (&fx->x);
  int L_odd = jlabel (J);
  if (pure && !jit_nodirect)
    {
      /* a decoder that touches neither memory nor a device: its handler called from here, the state made exact
         inline first (it may still raise an exception); it cannot change the bus's tables or what the region
         assumed (but by an exception's longjmp) */
      jprof (J, &jit_prof_calls, 1);
      jring (J, J->ringw, J->j);
      J->ringw = J->j + 1;
      a64_movw (E, S9, J->pc);
      stw (J, S9, SOFF (pc));
      a64_addi (E, 1, S9, R_T0, J->cum, 0);
      jglob (J, A64_STRX, S9, &emu_time);
      a64_addi (E, 1, S9, R_N0, J->j, 0);
      jglob (J, A64_STRX, S9, &emu_insns);
      jlit (J, 1, (uintptr_t) fx);
      a64_movw (E, 2, J->pc);
      jaddr (J, S16, (const void *) fh_pick (&fx->x));
      a64_blr (E, S16);
      jlit (J, R_CPU, (uintptr_t) cpu);
      ldw (J, S9, SOFF (cycle_delay));
      a64_subsi (E, 0, A64_ZR, S9, J->cost[J->j]);
      jbc (J, A64_NE, L_odd);
    }
  else
    {
      int di = jdesc (J, uncached ? 1 : pure ? 2 : 0, uncached ? 0 : (const void *) fh_pick (&fx->x), fx);
      J->ringw = J->j + 1;
      jslow (J, (const void *) jit_slow_call, -1, -1, di, 0);
      jcbnz (J, S11, L_odd);
      if (!pure)
	J->slow = 1;
    }
  /* another count of cycles than expected: TH_MID's steps in C (jit_mid: the loop's end too, when it is at LB) */
  jcold (J);
  jbind (J, L_odd);
  jprof (J, &jit_prof_insns, J->j + 1);
  jlit (J, 1, (uintptr_t) fx);
  a64_movw (E, 2, J->pc);
  jaddr (J, S16, (const void *) jit_mid);
  jrestore (J);
  a64_br (E, S16);
  jhot (J);
}

/* a hardware loop's end at instruction j (loop l: LB_l == pc, the other loop's LB elsewhere), after its own work:
   th_mid_lb's steps. LC_l > 1: PCREG = LT_l, LC_l - 1, then the loop back (LT_l the region's start) or TH_LAST's
   steps; else PCREG = pc + len, LC_l - 1 when not 0, and on. Returns with the hot path going on. */
static void
jloop_end (jctx *J, int l, bu32 len)
{
  int L_turn = jlabel (J);
  uint32_t lc = SOFF (lc) + 4 * l, lt = SOFF (lt) + 4 * l;
  ldw (J, S9, lc);
  a64_subsi (E, 0, A64_ZR, S9, 1);
  jbc (J, A64_HI, L_turn);
  /* LC <= 1: on; LC - 1 when not 0 */
  a64_subsi (E, 0, S10, S9, 1);
  a64_csel (E, 0, S9, S10, S9, A64_HS);          /* LC >= 1 (unsigned): LC - 1; 0 stays 0 */
  stw (J, S9, lc);
  jcold (J);
  jbind (J, L_turn);
  a64_subi (E, 0, S9, S9, 1, 0);
  stw (J, S9, lc);
  if (J->ltat[l])
    {
      /* LT the region's start (the entry requires it; nothing inside a region writes it): no PCREG unless leaving */
      if (J->slow)
	{
	  int L_on = jlabel (J);
	  jcbz (J, R_XF, L_on);
	  a64_movw (E, S11, J->pcs[0]);
	  stw (J, S11, SOFF (pc));
	  jexit_clock (J, J->cost[J->j]);
	  jexit_last (J);
	  jbind (J, L_on);
	}
      jexit_taken (J, J->cost[J->j], 2, J->pcs[0]);
      jhot (J);
      return;
    }
  ldw (J, S11, lt);
  stw (J, S11, SOFF (pc));
  if (J->slow)
    {
      /* a slow path changed something: TH_LAST's steps (th_slow's, then th_again) */
      int L_on = jlabel (J);
      jcbz (J, R_XF, L_on);
      jexit_clock (J, J->cost[J->j]);
      jexit_last (J);
      jbind (J, L_on);
    }
  /* the loop back when LT is the region's start */
  int L_other = jlabel (J);
  a64_movw (E, S10, J->pcs[0]);
  a64_subsr (E, 0, A64_ZR, S11, S10);
  jbc (J, A64_NE, L_other);
  jexit_taken (J, J->cost[J->j], 1, 0);
  jbind (J, L_other);
  jexit_clock (J, J->cost[J->j]);
  jexit_last (J);
  jhot (J);
}


/* the flags a translated instruction writes for sure (*w: never more than it writes: a store left out is wrong
   if the next writer is claimed and does not write) and reads (*r: never less), and whether it can be seen from
   outside the region's straight line (1: a memory access, whose slow path or exception sees the state; a branch
   that may leave; a call of a handler; the end): then every flag is live before it and its own writes are kept */
static int
jt_fl (const struct dce_x *x, bu32 pc, uint32_t *w, uint32_t *r)
{
  bu16 iw0 = x->w[0], iw1 = x->w[1];
  /* (VS and v_internal: written as themselves or'd with the overflow: written and read) */
  const uint32_t ADD = F_AN | F_V | F_VC | F_AZ | F_AC0 | F_AC0C | F_VS | F_VI, LOGIC = F_AZ | F_AN | F_AC0 | F_AC0C | F_V | F_VC;
  *w = *r = 0;
  int kind = jt_native (x, pc);
  if (kind == JK_NO)
    return 1;
  if (x->len == 2)
    switch (x->d0)
      {
      case D_CCflag:
	*w = F_CC | (((iw0 >> CCflag_G_bits) & CCflag_G_mask) ? 0 : F_AZ | F_AN | F_AC0 | F_AC0C);
	return 0;
      case D_BRCC: *r = F_CC; return 1;
      case D_UJUMP: case D_ProgCtrl: return iw0 != 0x0000;     /* (NOP: nothing) */
      case D_REGMV: case D_PTR2op: case D_COMPI2opP: return 0;
      case D_COMP3op:
	{
	  int opc = (iw0 >> COMP3op_opc_bits) & COMP3op_opc_mask;
	  if (opc <= 1) { *w = ADD; *r = F_VS | F_VI; }
	  else if (opc <= 4) *w = LOGIC;
	  return 0;
	}
      case D_COMPI2opD:
	if ((iw0 >> COMPI2opD_op_bits) & COMPI2opD_op_mask) { *w = ADD; *r = F_VS | F_VI; }
	return 0;
      case D_LOGI2op:
	{
	  int opc = (iw0 >> LOGI2op_opc_bits) & LOGI2op_opc_mask;
	  *w = opc <= 1 ? F_CC : opc <= 4 ? LOGIC : F_AN | F_AZ | F_V | F_VC;
	  return 0;
	}
      case D_ALU2op:
	{
	  int opc = (iw0 >> ALU2op_opc_bits) & ALU2op_opc_mask;
	  if (opc == 14) { *w = F_AZ | F_AN | F_V | F_VC | F_AC0 | F_AC0C | F_VS; *r = F_VS; }
	  else if (opc != 3) *w = LOGIC;
	  return 0;
	}
      case D_CC2dreg:
	{
	  int op = (iw0 >> CC2dreg_op_bits) & CC2dreg_op_mask;
	  if (op == 1) *w = F_CC;
	  else if (op == 3) *w = *r = F_CC;
	  else *r = F_CC;
	  return 0;
	}
      case D_ccMV: *r = F_CC; return 0;
      default: return 1;              /* the memory forms */
      }
  if (x->len == 4)
    switch (x->d0)
      {
      case D_LDIMMhalf: return 0;
      case D_dsp32alu:
	{
	  int aopcde = (iw0 >> (DSP32Alu_aopcde_bits - 16)) & DSP32Alu_aopcde_mask;
	  if (aopcde == 4) { *w = ADD; *r = F_VS | F_VI; }
	  else *w = F_AZ | F_AN | F_V | F_VC;
	  return 0;
	}
      case D_mult32: return 0;
      case D_dsp32shiftimm:
	{
	  int sop = (iw1 >> DSP32ShiftImm_sop_bits) & DSP32ShiftImm_sop_mask;
	  int immag = (iw1 >> DSP32ShiftImm_immag_bits) & DSP32ShiftImm_immag_mask;
	  if (sop == 3) { *r = F_CC; *w = imm6 (immag) ? F_CC : 0; }
	  else *w = F_AN | F_AZ | F_V | F_VC;     /* (lshift may also set VS: not claimed) */
	  return 0;
	}
      default: return 1;
      }
  return 1;                           /* multi-issue, the 8-byte forms: memory */
}

/* a 16-bit word (decoder d) that writes LT0 or LT1: a register move or a pop into group 6's registers 1 and 4 (they
   do not end a block; LSETUP does) */
static int
jt_writes_lt (bu16 w, int d)
{
  if (d == D_REGMV && ((w >> RegMv_gd_bits) & RegMv_gd_mask) == 6
      && (((w >> RegMv_dst_bits) & RegMv_dst_mask) == 1 || ((w >> RegMv_dst_bits) & RegMv_dst_mask) == 4))
    return 1;
  if (d == D_PushPopReg && !((w >> PushPopReg_W_bits) & PushPopReg_W_mask)
      && ((w >> PushPopReg_grp_bits) & PushPopReg_grp_mask) == 6
      && (((w >> PushPopReg_reg_bits) & PushPopReg_reg_mask) == 1 || ((w >> PushPopReg_reg_bits) & PushPopReg_reg_mask) == 4))
    return 1;
  return 0;
}

/* the flag stores each instruction of the region needs: a backward pass from the region's end (everything live)
   over the straight line; an instruction that can be seen from outside (jt_fl's 1), a call of a handler, a loop's
   end, one with a slow path keeps all its writes and makes every flag live before it */
static void
jt_need (jctx *J)
{
  uint32_t live = F_ALL;
  for (int j = J->n - 1; j >= 0; j--)
    {
      const struct dce_x *x = &J->f[J->k0 + j].x;
      uint32_t w, r;
      int obs = jt_fl (x, J->pcs[j], &w, &r);
      if (jt_kind (x, J->pcs[j]) == JK_CALL || J->lbat[0] == j || J->lbat[1] == j)
	obs = 1;
      if (obs)
	{
	  J->need[j] = F_ALL;
	  live = F_ALL;
	  continue;
	}
      J->need[j] = w & live;
      live = (live & ~w) | r;
    }
}

/* the region's entry and its checks; then each instruction; then the end */
static void
jt_region (jctx *J)
{
  int L_bail = jlabel (J);
  J->L_entry = jlabel (J);
  a64_stpx_pre (E, 19, 20, A64_SP, -80);
  a64_stpx (E, 21, 22, A64_SP, 16);
  a64_stpx (E, 23, 24, A64_SP, 32);
  a64_stpx (E, 25, 26, A64_SP, 48);
  a64_stpx (E, 29, 30, A64_SP, 64);
  jtables (J);
  jbind (J, J->L_entry);
  /* the clock and the count of instructions (a link or a loop back enters past this, with x19, x20 its own) */
  jglob (J, A64_LDRX, R_T0, &emu_time);
  jglob (J, A64_LDRX, R_N0, &emu_insns);
  /* an interrupt latched: the block engine's own steps (a handler entered with one latched runs its instruction
     and, when that is a pure one, does not look at it: TH_MID_PURE; the threaded handler does exactly that). Only
     here: a link or a loop back comes from region code, where no C call left one latched (stop_flag is 0 at any
     handler's entry) */
  jglob (J, A64_LDRW, S9, (const void *) &cec_pending);
  jcbnz (J, S9, L_bail);
  J->L_link = jlabel (J);
  jbind (J, J->L_link);
  if (J->lab[J->L_link].at * 4 != JIT_LINK_OFF)
    J->fail = 1;
  if (J->C < 4096) a64_addi (E, 1, S10, R_T0, J->C, 0);
  else { J->fail = 1; return; }
  a64_subsr (E, 1, A64_ZR, S10, R_EV);
  jbc (J, A64_HS, L_bail);
  jlogi (J, 0, 0, S10, R_N0, 4095);
  a64_subsi (E, 0, A64_ZR, S10, 4095 - J->n);
  jbc (J, A64_HI, L_bail);
  /* (cec_pending was tested at the C entry; stop_flag is 0 at any handler's entry: the run loop's while and every
     epilogue test it) */
  /* LB0 and LB1 as at compile time (one 64-bit compare); when not, the full test, cold. A link enters here */
  if ((E->p - E->start) * 4 != JIT_LINK_LB)
    J->fail = 1;
  int L_lbslow = jlabel (J), L_lbok = jlabel (J);
  a64_ldpw (E, S9, S11, R_CPU, SOFF (lb[0]));      /* (LB0's offset is not a multiple of 8: two words) */
  a64_orrr_lsl (E, 1, S9, S9, S11, 32);
  jlit (J, S10, (uint64_t) J->lb[0] | ((uint64_t) J->lb[1] << 32));
  a64_subsr (E, 1, A64_ZR, S9, S10);
  jbc (J, A64_NE, L_lbslow);
  jbind (J, L_lbok);
  jcold (J);
  jbind (J, L_lbslow);
  ldw (J, S9, SOFF (lb[0]));
  ldw (J, S11, SOFF (lb[1]));
  for (int l = 0; l < 2; l++)
    {
      int r = l ? S11 : S9;
      if (J->lbat[l] >= 0)
	{
	  a64_movw (E, S10, J->pcs[J->lbat[l]]);
	  a64_subsr (E, 0, A64_ZR, r, S10);
	  jbc (J, A64_NE, L_bail);
	}
      else
	{
	  a64_movw (E, S10, J->pcs[0]);
	  a64_subr (E, 0, S10, r, S10, 0);
	  a64_subsi (E, 0, A64_ZR, S10, J->pcs[J->n - 1] - J->pcs[0]);
	  jbc (J, A64_LS, L_bail);
	}
    }
  jb (J, L_lbok);
  jhot (J);
  /* a loop whose LT was the region's start: still so (else the bail) */
  for (int l = 0; l < 2; l++)
    if (J->ltat[l])
      {
	ldw (J, S9, SOFF (lt) + 4 * l);
	a64_movw (E, S10, J->pcs[0]);
	a64_subsr (E, 0, A64_ZR, S9, S10);
	jbc (J, A64_NE, L_bail);
      }
  /* an 8-byte Blackfin+ form translated: the core may fetch from the page now (th_uncached_mid's IFETCH would fault,
     interp_insn_bfin fetching its words each time; the region does not fetch) */
  if (J->has8)
    {
      jglob (J, A64_LDRX, S9, &emu_page_x);
      a64_movw (E, S10, J->page);
      a64_ldstrs (E, A64_LDRX, S9, S9, S10);
      jcbzx (J, S9, L_bail);
    }
  /* the ring's place (a loop back enters here) */
  J->L_rp = jlabel (J);
  jbind (J, J->L_rp);
  jaddr (J, R_RING, ring);
  jlogi (J, 0, 0, S10, R_N0, 4095);
  a64_addr (E, 1, R_RING, R_RING, S10, 2);
  a64_movz (E, 0, R_XF, 0, 0);
  J->L_body = jlabel (J);
  jbind (J, J->L_body);
  jprof (J, &jit_prof_entries, 1);
  /* the instructions; the first one's ring entry the caller wrote (as for any handler) */
  J->cum = 0;
  J->ringw = 1;
  J->L_pool = jlabel (J);
  jt_need (J);
  int ended = 0;
  for (int j = 0; j < J->n && !J->fail; j++)
    {
      const struct dce_x *x = &J->f[J->k0 + j].x;
      J->j = j;
      J->pc = J->pcs[j];
      J->slow = 0;
      int kind = jt_kind (x, J->pc);
      J->needc = jit_nodse ? F_ALL : J->need[j];
      if (kind == JK_CALL)
	jt_fallback (J, &J->f[J->k0 + j]);
      else
	jt_emit (J, x);
      J->needc = F_ALL;
      if (kind == JK_TERM)
	{
	  if (J->slow)
	    J->fail = 1;                 /* (none has: a linked exit must not follow a slow path untested) */
	  ended = 1;
	  break;
	}
      int loop = J->lbat[0] == j ? 0 : J->lbat[1] == j ? 1 : -1;
      if (loop >= 0)
	jloop_end (J, loop, x->len);
      if (J->slow)
	{
	  int L_side = jlabel (J);
	  jcbnz (J, R_XF, L_side);
	  jcold (J);
	  jbind (J, L_side);
	  jexit_side (J, J->pcs[j + 1], 0);
	  jhot (J);
	}
      J->cum += J->cost[j];
    }
  if (!ended)
    {
      J->j = J->n;
      jexit_handover (J);
    }
  /* the bail: the first instruction's threaded handler */
  jcold (J);
  jbind (J, L_bail);
  jprof (J, &jit_prof_bails, 1);
  /* (entered by a link or a loop back the globals may be behind x19, x20, and PCREG anything) */
  jglob (J, A64_STRX, R_T0, &emu_time);
  jglob (J, A64_STRX, R_N0, &emu_insns);
  a64_movw (E, S9, J->pcs[0]);
  stw (J, S9, SOFF (pc));
  jlit (J, 1, (uintptr_t) &J->f[J->k0]);
  a64_movw (E, 2, J->pcs[0]);
  jlit (J, R_CPU, (uintptr_t) cpu);
  jaddr (J, S16, (const void *) jit_bail);
  jrestore (J);
  a64_br (E, S16);
  /* the pool of pcs and the literals (8-byte aligned in the final layout: the cold code starts 64-byte aligned
     and its length is padded here) */
  jbind (J, J->L_pool);
  for (int j = 0; j <= J->n; j++)
    a64_w (E, J->pcs[j]);
  if ((J->hot.p - J->hot.start + J->cold.p - J->cold.start) & 1)
    a64_w (E, 0);
  for (int i = 0; i < J->nlit; i++)
    {
      jbind (J, J->L_lit[i]);
      a64_w (E, (uint32_t) J->lit[i]);
      a64_w (E, (uint32_t) (J->lit[i] >> 32));
    }
  for (int i = 0; i < J->ndesc; i++)
    {
      const uint32_t *w = (const uint32_t *) &J->desc[i];
      jbind (J, J->L_desc[i]);
      for (int k = 0; k < 12; k++)
	a64_w (E, w[k]);
      jfixup (J, FX_ABS64, J->L_pool, 0, 0, 0);
      a64_w (E, 0);
      a64_w (E, 0);
      for (int k = 14; k < 18; k++)
	a64_w (E, w[k]);
    }
  for (int i = 0; i < J->nslot; i++)
    {
      jbind (J, J->L_slot[i]);
      a64_w (E, 0);
      a64_w (E, 0);
      a64_w (E, J->slot_target[i] == JT_DYN ? 0 : J->slot_target[i]);
      a64_w (E, 0);
      a64_w (E, J->slot_target[i] == JT_DYN);
      a64_w (E, 0);
      a64_w (E, 0);
      a64_w (E, 0);
    }
  jhot (J);
}

/* lay out hot then cold code at the buffer's write pointer, resolve the fixups, write it (W^X), make the
   instruction cache see it. Returns the entry, or 0. */
static th_fn
jt_place (jctx *J)
{
  size_t nh = J->hot.p - J->hot.start, nc = J->cold.p - J->cold.start;
  if (J->fail || J->hot.overflow || J->cold.overflow)
    return 0;
  if (jit_wp + nh + nc + 4 > jit_end)
    {
      jit_fail_room++;
      return 0;
    }
  uint32_t *dst = jit_wp;
  /* resolve into the temporary buffers (positions computed for dst) */
  for (int i = 0; i < J->nfix; i++)
    {
      jfix *x = &J->fix[i];
      uint32_t at = x->at + (x->cold ? nh : 0);
      uint32_t *w = x->cold ? &J->coldw[x->at] : &J->hotw[x->at];
      if (x->kind <= FX_LDRLIT)
	{
	  if (x->label < 0 || J->lab[x->label].at < 0)
	    return 0;
	  int32_t tgt = J->lab[x->label].at + (J->lab[x->label].cold ? nh : 0);
	  int32_t off = tgt - (int32_t) at;
	  switch (x->kind)
	    {
	    case FX_B: *w = a64_b_enc (off); break;
	    case FX_BCOND: *w = a64_bcond_enc (x->a, off); break;
	    case FX_CBZ: *w = a64_cbz_enc (0, 0, x->a, off); break;
	    case FX_CBNZ: *w = a64_cbz_enc (0, 1, x->a, off); break;
	    case FX_CBZX: *w = a64_cbz_enc (1, 0, x->a, off); break;
	    case FX_TBZ: *w = a64_tbz_enc (0, x->a, x->b, off); break;
	    case FX_TBNZ: *w = a64_tbz_enc (1, x->a, x->b, off); break;
	    case FX_ADR: *w = a64_adr_enc (x->a, 4 * off + (int32_t) x->target); break;
	    case FX_LDRLIT: *w = a64_ldrlit_enc (x->a, 4 * off); break;
	    }
	  if (off >= (1 << 18) || off < -(1 << 18))
	    return 0;
	  continue;
	}
      if (x->kind == FX_ABS64)
	{
	  if (x->label < 0 || J->lab[x->label].at < 0)
	    return 0;
	  uintptr_t a = (uintptr_t) (dst + J->lab[x->label].at + (J->lab[x->label].cold ? nh : 0)) + x->target;
	  w[0] = (uint32_t) a;
	  w[1] = (uint32_t) ((uint64_t) a >> 32);
	  continue;
	}
      /* adrp: the page of the target from the page of the instruction */
      uintptr_t here = (uintptr_t) (dst + at);
      int64_t pages = (int64_t) (x->target >> 12) - (int64_t) (here >> 12);
      if (pages >= (1 << 20) || pages < -(1 << 20))
	{
	  jit_fail_reach++;
	  return 0;
	}
      uint32_t lo = x->target & 0xfff;
      int rd = x->kind == FX_ADRP_ADD ? x->a : S16;
      w[0] = 0x90000000u | ((uint32_t) (pages & 3) << 29) | ((uint32_t) ((pages >> 2) & 0x7ffff) << 5) | rd;
      if (x->kind == FX_ADRP_ADD)
	w[1] = 0x91000000u | (lo << 10) | (rd << 5) | rd;
      else
	{
	  int op = x->a, sz = a64_ls_size[op];
	  if (lo % sz)
	    return 0;
	  w[1] = a64_ls_base[op] | ((lo / sz) << 10) | (S16 << 5) | x->b;
	}
    }
  pthread_jit_write_protect_np (0);
  memcpy (dst, J->hotw, nh * 4);
  memcpy (dst + nh, J->coldw, nc * 4);
  pthread_jit_write_protect_np (1);
  sys_icache_invalidate (dst, (nh + nc) * 4);
  jit_wp = dst + nh + nc;
  jit_wp = (uint32_t *) (((uintptr_t) jit_wp + 63) & ~(uintptr_t) 63);
  jit_code_bytes += (nh + nc) * 4;
  return (th_fn) (void *) dst;
}

static jctx jctx_buf;
static bu32 jit_block_pc;          /* the pc of the block being compiled (th_count's) */

/* compile region f[k0 .. k0 + n - 1] of a block starting at pc0 */
static th_fn
jt_compile_at (struct fins *f, bu32 pc0, int k0, int n)
{
  jctx *J = &jctx_buf;
  J->hot = (a64buf) { J->hotw, J->hotw, J->hotw + JHOT, 0 };
  J->cold = (a64buf) { J->coldw, J->coldw, J->coldw + JCOLD, 0 };
  J->cur = &J->hot;
  J->nlab = J->nfix = J->fail = 0;
  J->f = f;
  J->k0 = k0;
  J->n = n;
  for (int j = 0; j <= n; j++)
    J->pcs[j] = pc0 + f[k0 + j].off;
  J->C = 0;
  for (int j = 0; j < n; j++)
    {
      J->cost[j] = jt_cost (&f[k0 + j].x);
      if (!(j == n - 1 && jt_kind (&f[k0 + j].x, pc0 + f[k0 + j].off) == JK_TERM))
	J->C += J->cost[j];
    }
  J->gen = f[k0].gen;
  J->epoch = f[k0].epoch;
  J->page = pc0 >> 12;
  /* the hardware loops' ends as they are now */
  for (int l = 0; l < 2; l++)
    {
      J->lbat[l] = -1;
      J->lb[l] = LBREG (l);
      for (int j = 0; j < n; j++)
	if (LBREG (l) == J->pcs[j])
	  J->lbat[l] = j;
      J->ltat[l] = J->lbat[l] >= 0 && LTREG (l) == J->pcs[0] && !jit_noloopfast;
    }
  /* an instruction that may write LT0 or LT1 (a register move or a pop into it: they do not end a block) keeps
     the loops' turns reading LT */
  /* (j11, Fable's review: also a multi-issue instruction's slots, which the JIT runs through its handler when they
     hold such a move: `MNOP || LT0 = R7 || NOP` writes LT0 at the instruction's end) */
  for (int j = 0; j < n; j++)
    {
      const struct dce_x *x = &f[k0 + j].x;
      if ((x->len == 2 && jt_writes_lt (x->w[0], x->d0))
	  || (x->len == 8 && x->d0 != D_ILL && ((x->w[2] && jt_writes_lt (x->w[2], x->d1)) || (x->w[3] && jt_writes_lt (x->w[3], x->d2)))))
	J->ltat[0] = J->ltat[1] = 0;
    }
  J->has8 = 0;
  for (int j = 0; j < n; j++)
    if (f[k0 + j].x.len == 8 && f[k0 + j].x.d0 == D_ILL && jt_kind (&f[k0 + j].x, J->pcs[j]) != JK_CALL)
      J->has8 = 1;
  J->nlit = 0;
  J->ndesc = 0;
  J->nslot = 0;
  J->needc = F_ALL;
  jt_region (J);
  return jt_place (J);
}

/* the regions of a hot block: every run of at least jit_minrun translatable instructions (a JK_TERM ends one, as
   its last); an instruction at both LB0 and LB1, or a branch at either, ends one before it */
static void
jit_compile_block (struct fins *f)
{
  size_t i0 = f - fb_arena;
  th_fn orig0 = jit_orig[i0];
  f[0].h = orig0;
  jit_compiles++;
  if (!jit_buf)
    return;
  int n = 0;
  while (n < FB_MAXN && f[n].x.len)
    n++;
  /* the block's pc: the dispatcher's lookup keeps it in fb_tab; here from the entry's own record */
  bu32 pc0 = jit_block_pc;
  for (int k = 0; k < n; )
    {
      int kind = jt_kind (&f[k].x, pc0 + f[k].off);
      if (kind == JK_NO)
	{
	  k++;
	  continue;
	}
      int e = k, nat = 0;
      while (e < n)
	{
	  int kd = jt_kind (&f[e].x, pc0 + f[e].off);
	  bu32 p = pc0 + f[e].off;
	  int atlb = (LBREG (0) == p) + (LBREG (1) == p);
	  if (kd == JK_NO || atlb == 2 || (atlb && kd != JK_MID))
	    break;
	  nat += kd != JK_CALL;
	  e++;
	  if (kd == JK_TERM)
	    break;
	}
      if (e - k >= (int) jit_minrun && nat >= (int) jit_minnat)
	{
	  th_fn h = jt_compile_at (f, pc0, k, e - k);
	  if (h)
	    {
	      if (k == 0)
		jit_orig[i0] = orig0;
	      else
		jit_orig[&f[k] - fb_arena] = f[k].h;
	      f[k].h = h;
	      jit_meta_c[&f[k] - fb_arena] = jctx_buf.C;
	      jit_dump_hot += jctx_buf.hot.p - jctx_buf.hot.start;
	      jit_meta_n[&f[k] - fb_arena] = e - k;
	      jit_regions++;
	      jit_region_insns += e - k;
	    }
	}
      k = e > k ? e : k + 1;
    }
}

/* a block's first instruction while the block is counted */
static int
th_count (SIM_CPU *cpu, const struct fins *x, bu32 pc)
{
  size_t i = x - fb_arena;
  if (++jit_cnt[i] >= jit_thresh)
    {
      jit_block_pc = pc;
      jit_compile_block ((struct fins *) x);
      TH_TAIL return x->h (cpu, x, pc);
    }
  TH_TAIL return jit_orig[i] (cpu, x, pc);
}

/* installs the counting handler on a new block's first instruction (fb_build) */
static void
jit_count_block (struct fins *f)
{
  jit_init ();
  if (!jit_buf)
    return;
  size_t i = f - fb_arena;
  jit_orig[i] = f[0].h;
  jit_cnt[i] = 0;
  f[0].h = th_count;
}

void
bfin_jit_stats (void)
{
  if (!getenv ("OP1EMU_FAST_STATS"))
    return;
  fprintf (stderr, "jit: %llu blocks compiled, %llu regions (%llu instructions), %llu KiB of code, %llu out of room, %llu out of reach, %llu links\n",
	   jit_compiles, jit_regions, jit_region_insns, jit_code_bytes >> 10, jit_fail_room, jit_fail_reach, jit_links);
  if (jit_prof)
    fprintf (stderr, "jit: ran %llu instructions in %llu region entries (%.2f an entry), %llu bails; %.1f%% of all %llu instructions\n",
	     jit_prof_insns, jit_prof_entries, jit_prof_entries ? (double) jit_prof_insns / jit_prof_entries : 0.0, jit_prof_bails,
	     emu_insns ? 100.0 * jit_prof_insns / emu_insns : 0.0, (unsigned long long) emu_insns);
  if (jit_prof)
    fprintf (stderr, "jit: %llu slow accesses, %llu calls of a handler, exits through jit_last %llu, jit_last_link %llu (%llu not linked again), jit_resume %llu\n",
	     jit_prof_slow, jit_prof_calls, jit_prof_last, jit_prof_lastlink, jit_prof_relink_miss, jit_prof_resume);
}

/* ------------------------------------------------------------------ --self-test jit [CASES]

   Programs run twice from one state through the whole engine (th_dispatch, the blocks, the threaded handlers and,
   the second time, the regions: every block compiled at its first entry), until IDLE stops the emulator (every
   word of the code pages but the program's is IDLE, and so are the event vectors) or the 65536th instruction
   returns to the run loop; exceptions are taken as the run loop takes them. Then everything is compared: the whole
   bfin_cpu_state up to its per-instruction scratch, the CEC, emu_time, emu_insns, the lazy CYCLES' base, the ring
   of PCs, the sandbox's memory and the code pages, the MMR store, the stop. Part 1: every 16-bit word the JIT
   translates and random words of each 32-bit form it translates, alone. Part 2: random programs of translated and
   untranslated instructions, branches, hardware loops, loads and stores through pointers into the sandbox, across
   pages, into the code (self-modifying), into pages the CPLBs refuse (exceptions), and an interrupt at a random
   instruction. */
struct jst_cec { bu32 evt[16]; bu32 evt_override, imask, ipend, ilat, iprio; bu32 sid; };   /* src/emu.h's struct cec_state */
void *emu_cec_ptr (void);
#define JCEC (*(struct jst_cec *) emu_cec_ptr ())
void emu_mmr_snapshot (int restore);
uint64_t emu_mmr_hash (void);
void mmr_write (bu32 addr, int size, bu32 value);
void cplb_mode_sync (void);
extern uint64_t bfin_cyc_t;
typedef void (*jst_event_fn) (void *);
int event_at (uint64_t when, jst_event_fn fn, void *arg);
void event_cancel (int id);
#define JST_CODE 0x80100000u            /* 4 pages of IDLE, the program in the second */
#define JST_PROG 0x80101000u
#define JST_VEC 0x80103800u
#define JST_MEM 0x80200000u             /* the sandbox */
#define JST_MSZ 0x40000u
#define JST_BAD 0x84000000u             /* no CPLB covers it: a miss */
static uint64_t jst_seed = 0x243f6a8885a308d3ull;
static bu32 jst_rand (void) { jst_seed ^= jst_seed << 13; jst_seed ^= jst_seed >> 7; jst_seed ^= jst_seed << 17; return (bu32) (jst_seed >> 16); }
static int jst_ret;
static void jst_go (void *a) { jst_ret = bfin_fast_run (cpu); }
static void jst_irq (void *a) { cec_latch (cpu, 14); }
/* the run loop's handling of what bfin_fast_run gives back, for one program */
static int
jst_run (void)
{
  for (int guard = 0; guard < 200; guard++)
    {
      int r = emu_guard (jst_go, 0);
      if (r == 1)
	{
	  emu_insns++; emu_time++; bfin_cycles_skew (cpu, 1, 0); INSN_LEN = 0;
	  continue;
	}
      if (r == 2)
	return 2;
      if (jst_ret == 1)
	return 3;
      return jst_ret;
    }
  return 4;
}

struct jst_snap
{
  struct bfin_cpu_state st;
  struct jst_cec cec;
  uint64_t time, insns, cyc_t, event_next;
  int cec_pending;
  bu32 ring[4096];
  unsigned char mem[JST_MSZ], code[0x4000];
  uint64_t mmr;
  int ret;
};
static struct jst_snap jst_s0, jst_sa, jst_sb;
static unsigned char *jst_mem, *jst_code;

static void
jst_take (struct jst_snap *s)
{
  s->st = cpu->state; s->cec = JCEC; s->time = emu_time; s->insns = emu_insns; s->cyc_t = bfin_cyc_t;
  s->event_next = event_next; s->cec_pending = cec_pending;
  memcpy (s->ring, ring, sizeof ring);
  memcpy (s->mem, jst_mem, JST_MSZ);
  memcpy (s->code, jst_code, 0x4000);
  s->mmr = emu_mmr_hash ();
}
static void
jst_put (const struct jst_snap *s)
{
  cpu->state = s->st; JCEC = s->cec; emu_time = s->time; emu_insns = s->insns; bfin_cyc_t = s->cyc_t;
  event_next = s->event_next; cec_pending = s->cec_pending;
  memcpy (ring, s->ring, sizeof ring);
  memcpy (jst_mem, s->mem, JST_MSZ);
  memcpy (jst_code, s->code, 0x4000);
  stop_flag = 0;
}
/* the differences of two runs' ends; 0 when the same */
static int
jst_diff (const struct jst_snap *a, const struct jst_snap *b, char *why, size_t n)
{
  why[0] = 0;
  if (a->ret != b->ret) { snprintf (why, n, "returned %d / %d", a->ret, b->ret); return 1; }
  if (memcmp (&a->st, &b->st, offsetof (struct bfin_cpu_state, did_jump)))
    {
      const bu32 *x = (const bu32 *) &a->st, *y = (const bu32 *) &b->st;
      for (size_t i = 0; i < offsetof (struct bfin_cpu_state, did_jump) / 4; i++)
	if (x[i] != y[i]) { snprintf (why, n, "state word %zu (offset %zu): %08x / %08x", i, 4 * i, x[i], y[i]); break; }
      return 1;
    }
  if (memcmp (&a->cec, &b->cec, sizeof a->cec)) { snprintf (why, n, "cec"); return 1; }
  if (a->time != b->time || a->insns != b->insns || a->cyc_t != b->cyc_t)
    { snprintf (why, n, "time %llu / %llu insns %llu / %llu", (unsigned long long) a->time, (unsigned long long) b->time,
		(unsigned long long) a->insns, (unsigned long long) b->insns); return 1; }
  if (a->event_next != b->event_next || a->cec_pending != b->cec_pending) { snprintf (why, n, "events / cec_pending"); return 1; }
  if (memcmp (a->ring, b->ring, sizeof a->ring))
    {
      int i = 0, c = 0;
      for (int k = 0; k < 4096; k++)
	if (a->ring[k] != b->ring[k]) { if (!c++) i = k; }
      snprintf (why, n, "ring: %d entries, the first [%d] %08x / %08x (insns %llu: at [%llu]; started at [%llu]; at the start"
		" LC0 %x LT0 %08x LB0 %08x P2 %08x FP %08x; pc at the end %08x / %08x)", c, i,
		a->ring[i], b->ring[i], (unsigned long long) a->insns, (unsigned long long) (a->insns & 4095),
		(unsigned long long) (jst_s0.insns & 4095), jst_s0.st.lc[0], jst_s0.st.lt[0], jst_s0.st.lb[0],
		jst_s0.st.dpregs[8 + 2], jst_s0.st.dpregs[8 + 7], a->st.pc, b->st.pc);
      return 1;
    }
  if (memcmp (a->mem, b->mem, JST_MSZ)) { snprintf (why, n, "memory"); return 1; }
  if (memcmp (a->code, b->code, 0x4000)) { snprintf (why, n, "code pages"); return 1; }
  if (a->mmr != b->mmr) { snprintf (why, n, "MMR store"); return 1; }
  return 0;
}

/* a random state: registers random, the pointers into the sandbox (or, sometimes, at a page's end, into the code,
   into a page no CPLB covers) */
static int jst_x_mmr, jst_x_rti, jst_x_lb, jst_x_slotmv;
static void
jst_state (int prog_n)
{
  struct bfin_cpu_state *st = &cpu->state;
  bu32 *w = (bu32 *) st;
  for (size_t i = 0; i < offsetof (struct bfin_cpu_state, did_jump) / 4; i++) w[i] = jst_rand ();
  for (int i = 0; i < 8; i++) if (jst_rand () & 1) DREG (i) = JST_MEM + 0x10000 + (jst_rand () & 0x1fffc);
  for (int i = 0; i < 4; i++)
    {
      bu32 r = jst_rand () % 16;
      bu32 p = JST_MEM + 0x10000 + (jst_rand () & 0x1fffc) + (jst_rand () % 4 == 0 ? jst_rand () & 3 : 0);
      if (r == 0) p = JST_MEM + 0x10000 + ((jst_rand () & 0x1f) << 12) + 0xffc + (jst_rand () & 3);   /* a page's end */
      else if (r == 1) p = JST_PROG + (jst_rand () & 0x1ffc);                                        /* the code */
      else if (r == 2) p = JST_BAD + (jst_rand () & 0xfffc);                                         /* no CPLB */
      else if (r == 3 && jst_x_mmr)
	{
	  bu32 q = jst_rand () % 8;
	  p = q < 3 ? 0x1fc03000 + 4 * (jst_rand () & 3) : q < 6 ? 0x1fc02100 + 4 * (jst_rand () & 3) : 0x1fc03000 + (jst_rand () & 0xf);
	}
      PREG (i) = p;
    }
  PREG (4) = jst_rand (); PREG (5) = jst_rand ();
  for (int i = 4; i < 6; i++)
    if (PREG (i) >= 0x1fc00000 && PREG (i) < 0x30000000)
      PREG (i) ^= 0x40000000;                     /* (j13: out of the MMR space, whose device state no snapshot keeps) */
  RETSREG = JST_VEC + 2 * (jst_rand () & 0x3f);          /* an RTS lands on IDLE (part 2 puts some in the program) */
  SPREG = JST_MEM + 0x30000 + (jst_rand () & 0x7ffc);
  FPREG = SPREG + (jst_rand () & 0xffc);
  for (int i = 0; i < 4; i++)
    {
      IREG (i) = JST_MEM + 0x10000 + (jst_rand () & 0x1fffc);
      BREG (i) = IREG (i) - (jst_rand () & 0xfc);
      LREG (i) = jst_rand () & 1 ? 0 : 0x100 + (jst_rand () & 0x3fc);
      MREG (i) = (bu32) (bs32) (bs16) jst_rand () & ~3u;
    }
  ASTATREG (ac0) &= 1; ASTATREG (ac0_copy) &= 1; ASTATREG (ac1) &= 1; ASTATREG (an) &= 1; ASTATREG (aq) &= 1;
  ASTATREG (av0) &= 1; ASTATREG (av1) &= 1; ASTATREG (av0s) &= 1; ASTATREG (av1s) &= 1; ASTATREG (az) &= 1;
  ASTATREG (cc) &= 1; ASTATREG (v) &= 1; ASTATREG (v_copy) &= 1; ASTATREG (vs) &= 1; ASTATREG (rnd_mod) &= 1;
  ASTATREG (v_internal) &= 1; ASTATREG (astat_reserved) = 0;
  AXREG (0) &= 0xff; AXREG (1) &= 0xff;
  /* hardware loops: elsewhere, or at one of the program's instructions with the loop's top at another */
  for (int l = 0; l < 2; l++)
    {
      LCREG (l) = jst_rand () % 6;
      LBREG (l) = 0x80000000;
      LTREG (l) = JST_PROG;
    }
  SYSCFGREG = 0x30 | (jst_rand () & 0x40);
  CYCLESREG = jst_rand (); CYCLES2REG = jst_rand (); CYCLES2SHDREG = jst_rand ();
  st->did_jump = false; st->insn_len = 0; st->cycle_delay = 1; st->n_stores = 0; st->group = BFIN_PARALLEL_NONE;
  st->dis_algn_expt = 0; st->multi_pc = 0;
  PCREG = JST_PROG;
  /* the CEC: supervisor (IVG15), IVG14 enabled for the test's interrupt; every vector IDLE */
  for (int i = 0; i < 16; i++) JCEC.evt[i] = JST_VEC;
  JCEC.ipend = 1 << 15; JCEC.imask = 0x1f | (1 << 14); JCEC.ilat = 0; JCEC.evt_override = 0; JCEC.iprio = 0; JCEC.sid = 0;
  if (jst_x_rti) { JCEC.evt[14] = JST_VEC + 0x200; JCEC.evt[6] = JST_VEC + 0x200; }
  cec_pending = 0;
  /* the count of instructions some way before a 65536th, and before the ring's end sometimes */
  emu_insns = ((bu64) (1 + jst_rand () % 1000) << 16) - 1 - (jst_rand () % (jst_rand () & 1 ? 40 : 3000));
  emu_time = emu_insns * 3 + (jst_rand () & 0xffff);
  bfin_cyc_t = emu_time - (jst_rand () & 0xff);
  event_next = ~0ull;
  (void) prog_n;
}

/* 16-bit and 32-bit words into the program at jst_base (JST_PROG, or later in its page so that it crosses into the
   next); the rest of the code pages IDLE */
static bu32 jst_base = JST_PROG;
static void
jst_load (const bu16 *words, int nw)
{
  for (int i = 0; i < 0x4000 / 2; i++) ((bu16 *) jst_code)[i] = 0x0020;
  memcpy (jst_code + (jst_base - JST_CODE), words, 2 * nw);
  if (jst_x_rti) ((bu16 *) jst_code)[(JST_VEC + 0x200 - JST_CODE) / 2] = 0x0011;
}

/* one program from the current state: both runs, compared; 1 when they differ */
static int jst_irq_at;                 /* the test interrupt's delay, 0 for none */
static long jst_runs, jst_excepts, jst_irqs, jst_bound;
static int
jst_case (const bu16 *words, int nw, char *why, size_t n)
{
  jst_load (words, nw);
  /* the code pages and the sandbox: not yet holding decoded code */
  for (bu32 p = JST_CODE >> 12; p < (JST_CODE >> 12) + 4; p++) emu_code_page[p] = 0, emu_code_gen[p] = 7;
  for (bu32 p = JST_MEM >> 12; p < (JST_MEM + JST_MSZ) >> 12; p++) emu_code_page[p] = 0, emu_code_gen[p] = 7;
  jst_take (&jst_s0);
  emu_mmr_snapshot (0);
  for (int pass = 0; pass < 2; pass++)
    {
      jst_put (&jst_s0);
      emu_mmr_snapshot (1);
      /* (j14, Fable's second read) what the CPLB registers make (their tables, the mode's) as the store now holds
	 them, and the core timer stopped (its state and event are in no snapshot): a pass that wrote either through
	 a pointer into the MMR space leaves nothing for the next */
      { extern void cplb_changed (void); cplb_changed (); cplb_mode_sync (); }
      mmr_write (0x1fc03000, 4, 0); mmr_write (0x1fc03004, 4, 0); mmr_write (0x1fc03008, 4, 0);
      for (bu32 p = JST_CODE >> 12; p < (JST_CODE >> 12) + 4; p++) emu_code_page[p] = 0, emu_code_gen[p] = 7;
      for (bu32 p = JST_MEM >> 12; p < (JST_MEM + JST_MSZ) >> 12; p++) emu_code_page[p] = 0, emu_code_gen[p] = 7;
      emu_jit = pass;
      bfin_fast_flush ();
      int ev = -1;
      if (jst_irq_at)
	ev = event_at (emu_time + jst_irq_at, jst_irq, 0);
      int r = jst_run ();
      if (ev >= 0)
	event_cancel (ev);
      struct jst_snap *s = pass ? &jst_sb : &jst_sa;
      jst_take (s);
      s->ret = r;
    }
  jst_runs++;
  jst_excepts += (jst_sa.st.seqstat & 0x3f) >= 0x20 && jst_sa.cec.ipend & (1 << 3);
  jst_irqs += !!(jst_sa.cec.ipend & (1 << 14));
  jst_bound += jst_sa.ret == 0;
  return jst_diff (&jst_sa, &jst_sb, why, n);
}

static void
jst_show (const char *what, const bu16 *words, int nw, const char *why)
{
  printf ("DIFFERS (%s): %s; program", what, why);
  for (int i = 0; i < nw && i < 40; i++) printf (" %04x", words[i]);
  printf ("\n");
  fflush (stdout);
}

/* a random word of a 16-bit decoder the JIT translates (or, with any, of one it does not) */
static bu16
jst_word16 (int want)
{
  /* (any 16-bit word, 0 to 0xbfff: an earlier "& 0xbfff" cleared bit 14, so the decoders of 0x4000-0x7fff (ALU2op,
     PTR2op, LOGI2op, COMP3op, COMPI2opD/P) were never drawn and part 2 spun at its first such pick) */
  for (long tries = 0; tries < 100000000; tries++)
    {
      bu16 w = jst_rand () % 0xc000;
      if (dis16[w] != want)
	continue;
      return w;
    }
  printf ("jit: the self-test's generator found no 16-bit word of decoder %d\n", want);
  exit (3);
}


/* a random slot for a multi-issue instruction: NOP, a memory form through P0-P3, FP or I0-I3 (a load into P4/P5
   only), now and then any 16-bit word a slot may hold */
static bu16
jst_slotword (void)
{
  for (;;)
    {
      int c = jst_rand () % 10;
      if (c <= 1) return 0;
      bu16 w;
      if (c == 2 || c == 3)
	{
	  w = jst_word16 (D_LDST);
	  int ptr = (w >> 3) & 7, Z = (w >> 6) & 1, W = (w >> 9) & 1, sz = (w >> 10) & 3, reg = w & 7;
	  if (ptr >= 4) continue;
	  if (!W && sz == 0 && Z && reg != 4 && reg != 5) continue;
	  return w;
	}
      if (c == 4 || c == 5)
	{
	  w = jst_word16 (D_LDSTii);
	  int ptr = (w >> 3) & 7, op = (w >> 10) & 3, W = (w >> 12) & 1, reg = w & 7;
	  if (ptr >= 4 && ptr != 7) continue;
	  if (!W && op == 3 && reg != 4 && reg != 5) continue;
	  return w;
	}
      if (c == 6)
	{
	  w = jst_word16 (D_LDSTiiFP);
	  if (!((w >> 9) & 1) && ((w >> 3) & 1) && (w & 7) != 4 && (w & 7) != 5) continue;
	  return w;
	}
      if (c == 7 || c == 8)
	return jst_word16 (D_dspLDST);
      /* any word a slot may hold (dagMODik, dagMODim, LDSTpmod ... and, rarely, one the decoders refuse there) */
      static const int any[] = { D_dagMODik, D_dagMODim, D_LDSTpmod, D_dspLDST, D_LDST };
      w = jst_word16 (any[jst_rand () % 5]);
      if (dis16[w] == D_LDSTpmod && (((w >> 3) & 7) >= 4)) continue;
      if (dis16[w] == D_LDST && (((w >> 3) & 7) >= 4)) continue;
      return w;
    }
}

/* a random 32-bit DSP instruction's two words (M: the multi-issue bit): the translated forms often, any of the DSP
   decoders' now and then */
static void
jst_dsp32 (bu16 *w0, bu16 *w1, int M)
{
  int c = jst_rand () % 8;
  bu16 a, b = jst_rand ();
  if (c <= 2)
    {
      /* dsp32alu aopcde 4 aop 0/1, 7 aop 0/1 (x 0, HL 0) */
      int aopcde = (jst_rand () & 1) ? 4 : 7, aop = jst_rand () & 1;
      a = 0xc400 | aopcde;
      b = (b & 0x2fff) | (aop << 14);           /* s (bit 13) random, x (bit 12) 0 (before: "& 0x1fff" left s always 0) */
      if (aopcde == 7) b &= ~0x2000;
    }
  else if (c <= 4)
    {
      /* the 32-bit multiply, MM set, P clear, mode 1 or 3, or any fields */
      int mmod = (jst_rand () & 1) ? 1 : 3;
      a = 0xc201 | (mmod << 5) | (1 << 4);
      if (c == 4 && (jst_rand () & 1)) a = 0xc201 | (jst_rand () & 0x1f8);
    }
  else if (c == 5)
    a = 0xc682;                       /* dsp32shiftimm sopcde 2: the 32-bit shifts and rotate, any sop and count */
  else
    {
      static const int any[] = { D_dsp32alu, D_dsp32mac, D_dsp32mult, D_mult32, D_dsp32shiftimm };
      int want = any[jst_rand () % 5];
      long tries = 0;
      do a = 0xc000 | (jst_rand () & 0x37ff); while (dis32[a & 0x3fff] != want && ++tries < 100000000);
      if (tries >= 100000000) { printf ("jit: the self-test's generator found no 32-bit word of decoder %d\n", want); exit (3); }
    }
  if (M) a |= 0x0800;
  else a &= ~0x0800;
  *w0 = a;
  *w1 = b;
}

/* a random instruction for a program: words into out, its length in words; the registers kept so pointers stay
   pointers: P0-P3, SP and FP are written only by the forms that keep them pointers (post-modify, small adds);
   P4/P5 take anything */
static int
jst_insn (bu16 *out)
{
  for (;;)
    {
      int k = jst_rand () % 33;
      bu16 w;
      switch (k)
	{
	case 0: case 1: w = jst_word16 (D_CCflag); break;
	case 2: case 3: w = jst_word16 (D_COMP3op); if (((w >> 9) & 7) >= 5 && ((w >> 6) & 7) < 4) continue; break;
	case 4: w = jst_word16 (D_COMPI2opD); break;
	case 5: w = jst_word16 (D_COMPI2opP); if ((w & 7) < 4 && !((w >> 10) & 1)) continue; if ((w & 7) >= 6) continue; break;
	case 6: w = jst_word16 (D_LOGI2op); break;
	case 7: w = jst_word16 (D_ALU2op); break;
	case 8: w = jst_word16 (D_PTR2op); if ((w & 7) < 6 && (w & 7) < 4) continue; if ((w & 7) >= 6) continue; break;
	case 9: case 10: w = jst_word16 (D_LDST);
	  {
	    int ptr = (w >> 3) & 7, Z = (w >> 6) & 1, W = (w >> 9) & 1, sz = (w >> 10) & 3, reg = w & 7;
	    if (ptr >= 4 && ptr != 6) continue;
	    if (!W && sz == 0 && Z && reg < 6 && reg != 4 && reg != 5) continue;   /* a load into a pointer */
	    if (!W && sz == 0 && Z && reg >= 6) continue;
	  }
	  break;
	case 11: case 12: w = jst_word16 (D_LDSTii);
	  {
	    int ptr = (w >> 3) & 7, op = (w >> 10) & 3, W = (w >> 12) & 1, reg = w & 7;
	    if (ptr >= 4 && ptr != 6 && ptr != 7) continue;
	    if (!W && op == 3 && reg != 4 && reg != 5) continue;
	  }
	  break;
	case 13: w = jst_word16 (D_LDSTiiFP); if (!((w >> 9) & 1) && ((w >> 3) & 1) && (w & 7) != 4 && (w & 7) != 5) continue; break;
	case 14: w = jst_word16 (D_REGMV);
	  {
	    int gd = (w >> 9) & 7, dst = (w >> 3) & 7;
	    if (gd == 1 && dst != 4 && dst != 5) continue;
	    if (gd >= 2) continue;
	  }
	  break;
	case 15: w = jst_word16 (D_CC2dreg); break;
	case 16: w = jst_word16 (D_ccMV); if (((w >> 7) & 1) && ((w >> 3) & 7) != 4 && ((w >> 3) & 7) != 5) continue; break;
	case 17: w = jst_word16 (D_PushPopReg);
	  {
	    int W = (w >> 6) & 1, grp = (w >> 3) & 7, reg = w & 7;
	    if (!(grp == 4 && reg == 7) && !(W && grp < 2)) continue;
	  }
	  break;
	case 18: case 19:
	  {
	    /* a conditional branch a few instructions on or back (the generator fixes the offset) */
	    out[0] = 0x1000 | (jst_rand () & 0x0c00);
	    return -1;
	  }
	case 20: out[0] = 0x2000; return -2;      /* JUMP.S, offset fixed later */
	case 21:
	  {
	    /* LDIMMhalf into D, I/M, B/L or P4/P5 */
	    bu16 w0 = 0xe100 | (jst_rand () & 0xff);
	    int grp = (w0 >> 3) & 3, reg = w0 & 7;
	    if (grp == 1 && reg != 4 && reg != 5) continue;
	    out[0] = w0; out[1] = jst_rand ();
	    return 2;
	  }
	case 22:
	  {
	    /* LDSTidxI through P0-P3 */
	    bu16 w0 = 0xe400 | (jst_rand () & 0x3ff);
	    int ptr = (w0 >> 3) & 7, W = (w0 >> 9) & 1, Z = (w0 >> 8) & 1, sz = (w0 >> 6) & 3, reg = w0 & 7;
	    if (ptr >= 4) continue;
	    if (!W && sz == 0 && Z && reg != 4 && reg != 5) continue;
	    out[0] = w0; out[1] = jst_rand () & 0x0fff;
	    if (jst_rand () & 1) out[1] |= 0xf000;
	    return 2;
	  }
	case 23: case 24:
	  {
	    /* an instruction the JIT does not translate, to cut regions: the DSP ALU on D registers, CC2stat, shifts */
	    int c = jst_rand () % 3;
	    if (c == 0) w = jst_word16 (D_CC2stat);
	    else if (c == 1) { w = jst_word16 (D_LOGI2op); if (((w >> 8) & 7) < 5) continue; }
	    else { w = jst_word16 (D_ALU2op); int opc = (w >> 6) & 15; if (opc == 3 || opc >= 10) continue; }
	    break;
	  }
	case 25:
	  {
	    /* the 8-byte forms: register = imm32 (not P0-P3, SP, FP), an absolute load or store in the sandbox */
	    if (jst_rand () & 1)
	      {
		int grp = jst_rand () % 4, reg = jst_rand () % 8;
		if (grp == 1 && reg != 4 && reg != 5) continue;
		bu32 imm = jst_rand ();
		out[0] = 0xda00 | (grp << 3) | reg; out[1] = imm >> 16; out[2] = imm; out[3] = 0;
	      }
	    else
	      {
		bu16 w3 = jst_rand () & 0x0e47;
		int bit6 = (w3 >> 6) & 1, store = (w3 >> 9) & 1, width = (w3 >> 10) & 3, reg = w3 & 7;
		if (!store && bit6 && width == 0 && reg != 4 && reg != 5) continue;   /* a load into a pointer */
		bu32 imm = JST_MEM + (jst_rand () & (JST_MSZ - 1));
		out[0] = 0xd800; out[1] = imm >> 16; out[2] = imm; out[3] = w3;
	      }
	    return 4;
	  }
	case 26: jst_dsp32 (&out[0], &out[1], 0); return 2;
	case 27: case 28:
	  {
	    /* a multi-issue instruction: slot 0 MNOP or a DSP form, two slots */
	    if (jst_rand () % 3 == 0) { out[0] = 0xc803; out[1] = 0x1800 | (jst_rand () & 0x1ff); }
	    else jst_dsp32 (&out[0], &out[1], 1);
	    out[2] = jst_slotword ();
	    out[3] = jst_slotword ();
	    if (dis32[out[0] & 0x3fff] == D_MNOP_OR_MAC && (out[1] & 0xfe00) != 0x1800) continue;
	    return 4;
	  }
	case 29: w = jst_word16 (D_dspLDST); break;
	case 30: if (jst_rand () & 1) continue; w = 0x0010; break;      /* RTS (to RETS: IDLE, or in the program) */
	case 31:
	  {
	    /* now and then LT0, LT1, LB0 or LB1 = R7, R7 an instruction of the program (fixed up later): a write of a
	       loop's register in a block's middle (a register move into it does not end a block) */
	    if (jst_rand () % 3) continue;
	    static const bu16 mv[4] = { 0x3c0f, 0x3c27, 0x3c17, 0x3c2f };     /* LT0, LT1, LB0, LB1 = R7 */
	    out[0] = 0xe107; out[1] = 0; out[2] = 0xe147; out[3] = 0; out[4] = mv[jst_rand () % 4];
	    if (jst_x_slotmv && (jst_rand () & 1))
	      {
	        /* (review) the same move in a slot of a multi-issue instruction: MNOP || LT0 = R7 || NOP */
	        out[6] = out[4]; out[4] = 0xc803; out[5] = 0x1800; out[7] = 0;
	        if (jst_rand () & 1) { out[7] = out[6]; out[6] = 0; }
	        return -8;
	      }
	    return -5;
	  }
	default: w = 0x0000; break;           /* NOP */
	}
      out[0] = w;
      return 1;
    }
}

/* OP1EMU_JST_DUMP=DIR: a differing program of part 2 written to DIR/case-N.bin with all it started from (the case's
   start snapshot: registers, CEC, clock, ring, the sandbox and the code pages, which earlier cases changed), so that
   OP1EMU_JST_REPLAY=FILE runs exactly it again; OP1EMU_JST_MIN=1 then makes it smaller (each instruction in turn
   made NOPs of its length, kept so when the runs still differ) */
struct jst_hdr { uint32_t magic, nw, base, irq, minrun, thresh, knobs; };   /* knobs: 1 MMR, 2 RTI */
static void
jst_dump (int c, const bu16 *prog, int nw)
{
  const char *dir = getenv ("OP1EMU_JST_DUMP");
  if (!dir) return;
  char fn[512];
  snprintf (fn, sizeof fn, "%s/case-%d.bin", dir, c);
  FILE *f = fopen (fn, "wb");
  if (!f) return;
  struct jst_hdr h = { 0x4a535432, (uint32_t) nw, jst_base, (uint32_t) jst_irq_at, jit_minrun, jit_thresh, (uint32_t) (jst_x_mmr | jst_x_rti << 1) };
  fwrite (&h, sizeof h, 1, f);
  fwrite (prog, 2, nw, f);
  fwrite (&jst_s0, sizeof jst_s0, 1, f);
  fclose (f);
  printf ("jit: case %d written to %s\n", c, fn);
}
static int
jst_ilen (bu16 w)
{
  if ((w & 0xc000) != 0xc000) return 1;
  if ((w & 0xf800) >= 0xc800 && (w & 0xf800) <= 0xc800) return 4;   /* multi-issue (M set): 8 bytes */
  if ((w & 0xf800) == 0xd800) return 4;                              /* the 8-byte Blackfin+ forms */
  return 2;
}
static struct jst_snap jst_rp;
static int
jst_replay_one (const bu16 *prog, int nw, const struct jst_hdr *h, char *why, size_t n)
{
  jst_base = h->base;
  jit_minrun = h->minrun;
  jit_thresh = h->thresh;
  jst_x_mmr = h->knobs & 1;
  jst_x_rti = (h->knobs >> 1) & 1;
  jst_irq_at = h->irq;
  jst_put (&jst_rp);
  bfin_cyc_t = jst_rp.cyc_t;
  return jst_case (prog, nw, why, n);
}
static void
jst_show_all (void)
{
  const bu32 *x0 = (const bu32 *) &jst_s0.st, *xa = (const bu32 *) &jst_sa.st, *xb = (const bu32 *) &jst_sb.st;
  for (size_t i = 0; i < offsetof (struct bfin_cpu_state, did_jump) / 4; i++)
    if (xa[i] != xb[i]) printf ("  state word %zu (offset %zu): start %08x, interpreter %08x, jit %08x\n", i, 4 * i, x0[i], xa[i], xb[i]);
  printf ("  returned %d / %d, insns +%llu / +%llu, time +%llu / +%llu, pc %08x / %08x\n", jst_sa.ret, jst_sb.ret,
	  (unsigned long long) (jst_sa.insns - jst_s0.insns), (unsigned long long) (jst_sb.insns - jst_s0.insns),
	  (unsigned long long) (jst_sa.time - jst_s0.time), (unsigned long long) (jst_sb.time - jst_s0.time), jst_sa.st.pc, jst_sb.st.pc);
  printf ("  at the start: base %08x, LC0 %u LT0 %08x LB0 %08x, LC1 %u LT1 %08x LB1 %08x, RETS %08x, emu_insns & 4095 = %llu, ASTAT v %u vs %u cc %u\n",
	  jst_base, jst_s0.st.lc[0], jst_s0.st.lt[0], jst_s0.st.lb[0], jst_s0.st.lc[1], jst_s0.st.lt[1], jst_s0.st.lb[1], jst_s0.st.rets,
	  (unsigned long long) (jst_s0.insns & 4095), jst_s0.st.v, jst_s0.st.vs, jst_s0.st.cc);
  printf ("  registers at the start:");
  for (int k = 0; k < 16; k++) printf (" %s%d=%08x", k < 8 ? "R" : "P", k & 7, x0[k]);
  printf ("\n  I M B L:");
  for (int k = 0; k < 4; k++) printf (" I%d=%08x M%d=%08x B%d=%08x L%d=%08x", k, jst_s0.st.iregs[k], k, jst_s0.st.mregs[k], k, jst_s0.st.bregs[k], k, jst_s0.st.lregs[k]);
  printf ("\n");
}
static int
jst_replay (const char *file)
{
  FILE *f = fopen (file, "rb");
  if (!f) { printf ("jit: cannot open %s\n", file); return 2; }
  struct jst_hdr h;
  bu16 prog[512];
  if (fread (&h, sizeof h, 1, f) != 1 || h.magic != 0x4a535432 || h.nw > 500 || fread (prog, 2, h.nw, f) != h.nw
      || fread (&jst_rp, sizeof jst_rp, 1, f) != 1)
    { printf ("jit: %s is not a dumped case\n", file); fclose (f); return 2; }
  fclose (f);
  char why[256];
  int d = jst_replay_one (prog, h.nw, &h, why, sizeof why);
  printf ("replay %s: %s%s\n", file, d ? "DIFFERS: " : "the same", d ? why : "");
  if (d) jst_show_all ();
  if (!d || !getenv ("OP1EMU_JST_MIN"))
    return d;
  /* smaller: each instruction made NOPs of its length while the runs still differ, until nothing more goes */
  int changed = 1, passes = 0;
  while (changed && passes++ < 8)
    {
      changed = 0;
      for (int i = 0; i < (int) h.nw; )
	{
	  int l = jst_ilen (prog[i]);
	  if (i + l > (int) h.nw) break;
	  int nop = 1;
	  for (int k = 0; k < l; k++) nop &= prog[i + k] == 0;
	  if (!nop)
	    {
	      bu16 keep[4];
	      for (int k = 0; k < l; k++) keep[k] = prog[i + k], prog[i + k] = 0;
	      if (jst_replay_one (prog, h.nw, &h, why, sizeof why))
		changed = 1;
	      else
		for (int k = 0; k < l; k++) prog[i + k] = keep[k];
	    }
	  i += l;
	}
    }
  /* the program's end: trailing NOPs left out */
  int n = h.nw;
  while (n > 1 && prog[n - 1] == 0) n--;
  d = jst_replay_one (prog, n, &h, why, sizeof why);
  if (!d) { n = h.nw; d = jst_replay_one (prog, n, &h, why, sizeof why); }
  printf ("minimised (%d words, base %08x; NOPs 0000 keep the addresses): %s\n  words:", n, h.base, d ? why : "(no longer differs)");
  for (int i = 0; i < n; i++) printf (" %04x", prog[i]);
  printf ("\n  instructions (pc: words):");
  for (int i = 0; i < n; )
    {
      int l = jst_ilen (prog[i]);
      if (!(l == 1 && prog[i] == 0))
	{
	  printf ("\n    %08x:", h.base + 2 * i);
	  for (int k = 0; k < l && i + k < n; k++) printf (" %04x", prog[i + k]);
	}
      i += l;
    }
  printf ("\n");
  if (d) jst_show_all ();
  return d;
}

/* --self-test jitdump W0 W1 ...: compile the words as one block at JST_PROG (nothing is run) and write the region's
   code (hot, then cold and data) to jitdump.bin, its hot length to stdout: to read what the JIT emits */
int
bfin_jit_dump (int argc, char **argv)
{
  extern unsigned char *mem_ptr (bu32);
  jst_code = mem_ptr (JST_CODE);
  jit_init ();
  if (!jit_buf || !jst_code) return 2;
  bu16 w[64];
  int nw = 0;
  for (int i = 0; i < argc && nw < 60; i++) w[nw++] = strtoul (argv[i], 0, 16);
  w[nw++] = 0x0020;
  jst_base = JST_PROG;
  jst_load (w, nw);
  PCREG = JST_PROG;
  LBREG (0) = LBREG (1) = 0x80000000;
  if (getenv ("OP1EMU_DUMP_LB")) LBREG (0) = strtoul (getenv ("OP1EMU_DUMP_LB"), 0, 16), LTREG (0) = JST_PROG;
  jit_thresh = 1;
  jit_minnat = 0;
  /* the block, as the dispatcher builds it */
  bfin_fast_flush ();
  struct fblock *b = &fb_tab[(JST_PROG >> 1) & ((1 << FB_TAB_BITS) - 1)];
  if (!fb_build (b, JST_PROG)) { printf ("no block\n"); return 2; }
  struct fins *f = &fb_arena[b->first];
  uint32_t *before = jit_wp;
  jit_block_pc = JST_PROG;
  jit_compile_block (f);
  FILE *o = fopen ("jitdump.bin", "wb");
  fwrite (before, 4, jit_wp - before, o);
  fclose (o);
  printf ("block of %d instructions, %llu regions (%llu instructions), %ld words of code; hot words %llu\n", b->n, jit_regions,
	  jit_region_insns, (long) (jit_wp - before), jit_dump_hot);
  return 0;
}

int
bfin_jit_selftest (int ncases)
{
  emu_stop_on_undef = 0;
  extern unsigned char *mem_ptr (bu32);
  jst_mem = mem_ptr (JST_MEM);
  jst_code = mem_ptr (JST_CODE);
  if (!jst_mem || !jst_code || mem_ptr (JST_MEM + JST_MSZ - 1) != jst_mem + JST_MSZ - 1 || mem_ptr (JST_CODE + 0x3fff) != jst_code + 0x3fff)
    { printf ("jit: no sandbox\n"); return 2; }
  jit_init ();
  if (!jit_buf) { printf ("jit: no code buffer\n"); return 2; }
  jit_thresh = 1;
  jit_minnat = 0;
  if (getenv ("OP1EMU_JST_SEED")) { jst_seed ^= strtoull (getenv ("OP1EMU_JST_SEED"), 0, 0) * 0x9e3779b97f4a7c15ull; if (!jst_seed) jst_seed = 1; }
  if (getenv ("OP1EMU_JST_THRESH")) jit_thresh = atoi (getenv ("OP1EMU_JST_THRESH"));
  jst_x_mmr = getenv ("OP1EMU_JST_MMR") != 0; jst_x_rti = getenv ("OP1EMU_JST_RTI") != 0; jst_x_lb = getenv ("OP1EMU_JST_LB") != 0; jst_x_slotmv = getenv ("OP1EMU_JST_SLOTMV") != 0;
  /* the CPLBs: D0 the code pages (16 KiB at JST_CODE), D1 the sandbox (256 KiB at JST_MEM), all access; no default
     (L1 and the rest of memory miss): every data access a program makes is to memory a case's snapshot keeps, or an
     exception. (j13: before, D0 covered 64 MiB of DDR and L1 was open by default, so a pointer walked out of the
     sandbox (I += M in a loop, SP below it) wrote memory neither pass put back: the JIT's pass then started from
     what the interpreter's had written, and part 2 reported differences that were the test's) Instructions unchecked */
  mmr_write (0x1fc00100, 4, JST_CODE); mmr_write (0x1fc00200, 4, 0x0002109d);
  mmr_write (0x1fc00104, 4, JST_MEM); mmr_write (0x1fc00204, 4, 0x0004109d);
  mmr_write (0x1fc00010, 4, 0x000);
  mmr_write (0x1fc00004, 4, 0x207);
  cplb_mode_sync ();
  for (bu32 i = 0; i < JST_MSZ; i += 4) { bu32 v = jst_rand (); memcpy (jst_mem + i, &v, 4); }
  char why[256];
  long fails = 0, forms = 0;
  if (getenv ("OP1EMU_JST_REPLAY"))
    return jst_replay (getenv ("OP1EMU_JST_REPLAY"));
  if (getenv ("OP1EMU_JST_PROG"))
    {
      /* (review) one given program: words in hex; state overrides by halfword index */
      bu16 pw[128]; int pn = 0; char *e = strdup (getenv ("OP1EMU_JST_PROG")), *t;
      for (t = strtok (e, " ,"); t && pn < 120; t = strtok (0, " ,")) pw[pn++] = strtoul (t, 0, 16);
      jst_state (pn);
      jst_base = JST_PROG; PCREG = jst_base;
      if (getenv ("OP1EMU_JST_BASE")) { jst_base = JST_PROG + (strtoul (getenv ("OP1EMU_JST_BASE"), 0, 16) & 0xffe); PCREG = jst_base; }
      for (int i = 0; i < 4; i++) { PREG (i) = JST_MEM + 0x10000 + 0x100 * i; }
      const char *v;
      for (int l = 0; l < 2; l++)
	{
	  char nm[32];
	  snprintf (nm, sizeof nm, "OP1EMU_JST_LB%d", l); if ((v = getenv (nm))) LBREG (l) = jst_base + 2 * atoi (v);
	  snprintf (nm, sizeof nm, "OP1EMU_JST_LT%d", l); if ((v = getenv (nm))) LTREG (l) = jst_base + 2 * atoi (v);
	  snprintf (nm, sizeof nm, "OP1EMU_JST_LC%d", l); if ((v = getenv (nm))) LCREG (l) = atoi (v);
	}
      if ((v = getenv ("OP1EMU_JST_R7"))) DREG (7) = jst_base + 2 * atoi (v);
      if ((v = getenv ("OP1EMU_JST_P0"))) PREG (0) = strtoul (v, 0, 16);
      if ((v = getenv ("OP1EMU_JST_RETS"))) RETSREG = jst_base + 2 * atoi (v);
      if ((v = getenv ("OP1EMU_JST_INSNS"))) { emu_insns = strtoull (v, 0, 0); emu_time = emu_insns * 3; bfin_cyc_t = emu_time; }
      jit_minrun = 2;
      jst_irq_at = (v = getenv ("OP1EMU_JST_IRQ")) ? atoi (v) : 0;
      int d = jst_case (pw, pn, why, sizeof why);
      printf ("custom: %s%s\n", d ? "DIFFERS: " : "the same", d ? why : "");
      for (int k = 0; k < 2; k++)
	{
	  const struct jst_snap *q = k ? &jst_sb : &jst_sa;
	  printf ("  %s: ret %d pc %08x insns +%llu time +%llu R0-3 %08x %08x %08x %08x LC0 %x LT0 %08x LC1 %x CC %x\n", k ? "jit   " : "interp", q->ret, q->st.pc,
		  (unsigned long long) (q->insns - jst_s0.insns), (unsigned long long) (q->time - jst_s0.time), q->st.dpregs[0] - jst_s0.st.dpregs[0],
		  q->st.dpregs[1] - jst_s0.st.dpregs[1], q->st.dpregs[2] - jst_s0.st.dpregs[2], q->st.dpregs[3] - jst_s0.st.dpregs[3], q->st.lc[0], q->st.lt[0], q->st.lc[1], q->st.cc);
	}
      printf ("jit: %llu regions compiled (%llu instructions)\n", jit_regions, jit_region_insns);
      return d;
    }
  /* part 1: alone (OP1EMU_JST_ALONE=0: left out; =N: N random states a 16-bit word, default 8) */
  const char *ea = getenv ("OP1EMU_JST_ALONE"), *eo = getenv ("OP1EMU_JST_ONLY");
  int alone_rounds = ea ? atoi (ea) : 8;
  long only = eo ? strtol (eo, 0, 16) : -1;      /* OP1EMU_JST_ONLY=W: part 1 for that 16-bit word alone, nothing else */
  if (only >= 0)
    ncases = 0;
  int skip16 = getenv ("OP1EMU_JST_SKIP16") != 0;   /* (part 1's 16-bit words left out) */
  /* OP1EMU_JST_WORDS="W0 W1 ...": those words alone (one instruction, then IDLE) from 64 random states, each
     difference shown with the differing state word's value at the start; nothing else */
  const char *ew = getenv ("OP1EMU_JST_WORDS");
  if (ew)
    {
      bu16 wd[10];
      int nw = 0;
      for (char *q = (char *) ew; *q && nw < 6; )
	{
	  char *e;
	  long v = strtol (q, &e, 16);
	  if (e == q) break;
	  wd[nw++] = v;
	  q = e;
	}
      wd[nw] = wd[nw + 1] = 0x0020;
      long nf = 0;
      for (int r = 0; r < 64; r++)
	{
	  jst_base = JST_PROG;
	  jst_state (nw);
	  jit_minrun = 1;
	  jst_irq_at = 0;
	  if (jst_case (wd, nw + 2, why, sizeof why))
	    {
	      nf++;
	      const bu32 *x0 = (const bu32 *) &jst_s0.st, *xa = (const bu32 *) &jst_sa.st, *xb = (const bu32 *) &jst_sb.st;
	      int i = 0;
	      while (i < (int) (offsetof (struct bfin_cpu_state, did_jump) / 4) && xa[i] == xb[i]) i++;
	      printf ("round %d: %s; word %d at the start %08x; returned %d / %d; seqstat %08x / %08x; pc %08x / %08x; R0-R7 at the start",
		      r, why, i, x0[i], jst_sa.ret, jst_sb.ret, jst_sa.st.seqstat, jst_sb.st.seqstat, jst_sa.st.pc, jst_sb.st.pc);
	      for (int k = 0; k < 8; k++) printf (" %08x", x0[k]);
	      printf ("; ASTAT v %u vs %u\n", jst_s0.st.v, jst_s0.st.vs);
	    }
	}
      printf ("jit: words %s: 64 runs, %ld differ\n", ew, nf);
      return nf != 0;
    }
  for (int pass = skip16; pass < (alone_rounds ? (only >= 0 ? 1 : 2) : 0); pass++)
    for (bu32 k = 0; k < (pass ? 200000u : 0xc000u); k++)
      {
	if (only >= 0 && k != (bu32) only)
	  continue;
	bu16 wd[8] = { 0, 0, 0x0020, 0x0020, 0x0020, 0x0020, 0x0020, 0x0020 };
	int nw;
	struct dce_x x;
	memset (&x, 0, sizeof x);
	if (!pass)
	  {
	    if (dis16[k] == D_ILL) continue;
	    x.w[0] = k; x.len = 2; x.d0 = dis16[k];
	    if (jt_kind (&x, JST_PROG) == JK_NO) continue;
	    wd[0] = k; nw = 1;
	  }
	else if (k % 8 >= 6)
	  {
	    /* a 32-bit DSP form (k % 8 == 6) or a multi-issue instruction (7) */
	    if (k % 8 == 6) { jst_dsp32 (&wd[0], &wd[1], 0); nw = 2; x.len = 4; }
	    else
	      {
		if (jst_rand () % 3 == 0) { wd[0] = 0xc803; wd[1] = 0x1800 | (jst_rand () & 0x1ff); }
		else jst_dsp32 (&wd[0], &wd[1], 1);
		wd[2] = jst_slotword (); wd[3] = jst_slotword ();
		if ((wd[2] & 0xc000) == 0xc000 || (wd[3] & 0xc000) == 0xc000) continue;
		x.len = 8; x.w[2] = wd[2]; x.w[3] = wd[3]; x.d1 = dis16[wd[2]]; x.d2 = dis16[wd[3]];
		if ((wd[2] && x.d1 == D_ILL) || (wd[3] && x.d2 == D_ILL)) continue;
		nw = 4;
	      }
	    x.w[0] = wd[0]; x.w[1] = wd[1]; x.d0 = dis32[wd[0] & 0x3fff];
	    if (x.d0 == D_ILL) continue;
	    if (jt_kind (&x, JST_PROG) == JK_NO) continue;
	    wd[nw] = 0x0020; wd[nw + 1] = 0x0020;
	  }
	else if (k % 8 >= 4)
	  {
	    /* the 8-byte forms: register = imm32; an absolute load or store into the sandbox (or anywhere) */
	    bu32 imm = jst_rand () & 1 ? JST_MEM + (jst_rand () & (JST_MSZ - 1)) : jst_rand ();
	    if (k % 8 == 4) { wd[0] = 0xda00 | (jst_rand () & 0x1f); wd[3] = 0; }
	    else { wd[0] = 0xd800; wd[3] = jst_rand () & 0x0e47; }
	    wd[1] = imm >> 16; wd[2] = imm;
	    x.w[0] = wd[0]; x.len = 8; x.d0 = D_ILL;
	    jst_load (wd, 4);
	    if (jt_kind (&x, JST_PROG) == JK_NO) continue;
	    wd[4] = wd[5] = 0x0020;
	    nw = 4;
	  }
	else
	  {
	    static const int cls[4] = { D_LDIMMhalf, D_LDSTidxI, D_linkage, D_CALLa };
	    int want = cls[k % 8];
	    bu16 w0;
	    long tries = 0;
	    if (want == D_linkage)
	      w0 = 0xe800 | (jst_rand () & 1);       /* LINK / UNLINK (bit 11: outside the search's mask, so not searched) */
	    else
	      {
		do w0 = 0xc000 | (jst_rand () & 0x37ff);
		while (dis32[w0 & 0x3fff] != want && ++tries < 1000000);
		if (tries >= 1000000)
		  {
		    static int said[64];
		    if (!said[want & 63]++) { printf ("jit: no 32-bit word of decoder %d found\n", want); fflush (stdout); }
		    continue;
		  }
	      }
	    bu16 w1 = jst_rand ();
	    if (want == D_CALLa) { w0 &= 0xff00; w0 |= (jst_rand () & 1) ? 0x00 : 0xff; w1 = (w0 & 0xff) ? 0xff00 | (jst_rand () & 0xff) : jst_rand () & 0x7ff; }
	    x.w[0] = w0; x.w[1] = w1; x.len = 4; x.d0 = want;
	    if (jt_kind (&x, JST_PROG) == JK_NO) continue;
	    wd[0] = w0; wd[1] = w1; nw = 2;
	  }
	forms++;
	jst_base = JST_PROG;
	for (int r = 0; r < (pass ? 1 : alone_rounds); r++)
	  {
	    jst_state (nw);
	    jit_minrun = 1;
	    jst_irq_at = 0;
	    if (jst_rand () % 4 == 0) { LBREG (0) = JST_PROG; LTREG (0) = JST_PROG; }
	    if (jst_rand () % 8 == 0) event_next = emu_time + (jst_rand () % 3);
	    if (jst_case (wd, nw + 2, why, sizeof why))
	      {
		if (fails++ < 30) jst_show ("alone", wd, nw, why);
	      }
	  }
	if (!pass && (k & 0x3fff) == 0x3fff) { printf ("jit: alone, to %04x: %ld forms, %ld runs, %ld differ\n", k, forms, jst_runs, fails); fflush (stdout); }
      }
  printf ("jit: alone: %ld forms, %ld runs (%ld exceptions, %ld at the 65536th), %ld differ\n", forms, jst_runs, jst_excepts, jst_bound, fails);
  fflush (stdout);
  /* part 2: programs */
  long runs0 = jst_runs;
  for (int c = 0; c < ncases; c++)
    {
      bu16 prog[400];
      int at[120], kind[120], ni = 0, nw = 0;
      int want = 4 + jst_rand () % 60;
      while (ni < want && nw < 380)
	{
	  bu16 o5[8];
	  int r = jst_insn (o5);
	  at[ni] = nw;
	  kind[ni] = r;
	  if (r == -8) { for (int i = 0; i < 8; i++) prog[nw++] = o5[i]; kind[ni] = -5; }
	  else if (r == -5) for (int i = 0; i < 5; i++) prog[nw++] = o5[i];
	  else if (r < 0) prog[nw++] = o5[0];
	  else for (int i = 0; i < r; i++) prog[nw++] = o5[i];
	  ni++;
	}
      at[ni] = nw;
      /* the branches' offsets: to an instruction of the program, a few on or back (JUMP.S: on only, or out) */
      for (int i = 0; i < ni; i++)
	if (kind[i] == -1 || kind[i] == -2)
	  {
	    int t = kind[i] == -1 ? i - 6 + (int) (jst_rand () % 14) : i + 1 + (int) (jst_rand () % 8);
	    if (t < 0) t = 0;
	    if (t > ni) t = ni;
	    int off = at[t] - at[i];             /* in halfwords: pcrel10 / pcrel12 count halfwords */
	    if (kind[i] == -1) prog[at[i]] = (prog[at[i]] & 0xfc00) | (off & 0x3ff);
	    else prog[at[i]] = 0x2000 | (off & 0xfff);
	  }
      jst_state (nw);
      jst_base = jst_rand () % 3 ? JST_PROG : JST_PROG + 0x1000 - 2 * (jst_rand () % (nw + 1)) - 2 * (jst_rand () & 7);
      jst_base &= ~1u;
      PCREG = jst_base;
      for (int i = 0; i < ni; i++)
	if (kind[i] == -5)
	  {
	    bu32 t = jst_base + 2 * at[jst_rand () % ni];
	    prog[at[i] + 1] = t & 0xffff;
	    prog[at[i] + 3] = t >> 16;
	  }
      jit_minrun = 1 + (jst_rand () & 1);
      /* a hardware loop over some of the program, sometimes two */
      for (int l = 0; l < 2; l++)
	if (jst_rand () % 3 == 0)
	  {
	    int a = jst_rand () % ni, b = a + jst_rand () % 8;
	    if (b >= ni) b = ni - 1;
	    LTREG (l) = jst_base + 2 * at[a];
	    LBREG (l) = jst_base + 2 * at[b];
	    LCREG (l) = jst_rand () % 7;
	  }
      if (jst_x_lb && jst_rand () % 4 == 0) { LBREG (1) = LBREG (0); LTREG (1) = jst_base + 2 * at[jst_rand () % ni]; LCREG (1) = jst_rand () % 5; LCREG (0) = jst_rand () % 5; }
      if (jst_x_lb && jst_rand () % 4 == 0) { int l = jst_rand () & 1; LCREG (l) = 20 + jst_rand () % 3000; }
      if (jst_rand () & 1)
	RETSREG = jst_base + 2 * at[jst_rand () % ni];
      jst_irq_at = jst_rand () % 4 == 0 ? 1 + jst_rand () % 2000 : 0;
      if (jst_case (prog, nw, why, sizeof why))
	{
	  if (fails++ < 30) jst_show ("program", prog, nw, why);
	  jst_dump (c, prog, nw);
	}
      if ((c & 0xffff) == 0xffff) { printf ("jit: programs: %d, %ld differ\n", c + 1, fails); fflush (stdout); }
    }
  printf ("jit: programs: %d (%ld runs, %ld exceptions, %ld interrupts, %ld at the 65536th), %ld differ in all\n", ncases, jst_runs - runs0,
	  jst_excepts, jst_irqs, jst_bound, fails);
  printf ("jit: %llu regions compiled (%llu instructions)\n", jit_regions, jit_region_insns);
  if (jit_dead || (jst_runs && !jit_regions))
    {
      printf ("jit: FAILED: no region was compiled (jit_dead %d): the second pass was not the JIT's\n", jit_dead);
      return 1;
    }
  return fails != 0;
}
